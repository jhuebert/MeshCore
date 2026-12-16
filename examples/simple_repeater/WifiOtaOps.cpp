// WifiOtaOps.cpp — HTTP adapter for OtaUpdate on ESP32. See WifiOtaOps.h.
// The handlers are intentionally thin: text endpoints call the same CLI
// commands the LoRa path uses, and the ops endpoint hands each decoded frame
// to onFrame. No image bytes are held past the end of one window.

#if defined(ESP32) && !defined(DISABLE_WIFI_OTA)

#include "WifiOtaOps.h"

#include <ESPAsyncWebServer.h>
#include <Arduino.h>
#include <WiFi.h>
#include <memory.h>
#include <string.h>

#include "CliUtil.h"
#include "OtaUpdate.h"
#include "WifiOtaOpsPolicy.h"

namespace {

using WifiOtaOpsPolicy::kMaxBatchBytes;
using WifiOtaOpsPolicy::kMaxFramesPerBatch;
using WifiOtaOpsPolicy::kMaxOpsHex;

void serviceWatchdogIfDue(uint32_t& last_service) {
  const uint32_t now = millis();
  if ((uint32_t)(now - last_service) < 250u) return;
  otaServiceWatchdog();
  last_service = now;
}

void handleStage(AsyncWebServerRequest* req, OtaUpdate* ota) {
  if (!req->hasParam("size", true) || !req->hasParam("sha", true) ||
      !req->hasParam("ver", true)) {
    req->send(400, "text/plain", "Err - size, sha and ver are required");
    return;
  }
  String size = req->getParam("size", true)->value();
  String sha = req->getParam("sha", true)->value();
  String ver = req->getParam("ver", true)->value();
  char reply[CLI_REPLY_MAX];
  bool ok = ota->stageCommand(size.c_str(), sha.c_str(), ver.c_str(), reply);
  req->send(ok ? 200 : 400, "text/plain", reply);
}

void handleOps(AsyncWebServerRequest* req, OtaUpdate* ota) {
  if (!req->hasParam("ops", true)) {
    req->send(400, "text/plain", "Err - ops field is required");
    return;
  }
  String hex = req->getParam("ops", true)->value();
  if (hex.length() == 0 || hex.length() > kMaxOpsHex) {
    req->send(400, "text/plain", "Err - ops field is empty or too large");
    return;
  }
  // Heap holds one window only. Checking the cap before decoding keeps a
  // bad field from touching flash.
  auto* batch = new (std::nothrow) uint8_t[kMaxBatchBytes];
  if (batch == nullptr) {
    req->send(503, "text/plain", "Err - out of memory");
    return;
  }
  size_t batch_len = 0;
  bool decoded = WifiOtaOpsPolicy::hexDecode(hex.c_str(), hex.length(), batch,
                                             kMaxBatchBytes, &batch_len);
  if (!decoded) {
    delete[] batch;
    req->send(400, "text/plain", "Err - ops field is not hex");
    return;
  }
  size_t off = 0;
  size_t count = 0;
  uint32_t last_service = millis();
  uint8_t report[OTA_REPORT_MAX];
  while (off < batch_len) {
    size_t frame_off = 0;
    size_t frame_len = 0;
    size_t next = 0;
    if (!WifiOtaOpsPolicy::nextFrame(batch, batch_len, off, &frame_off,
                                     &frame_len, &next)) {
      delete[] batch;
      req->send(400, "text/plain", "Err - bad ops framing");
      return;
    }
    if (count >= kMaxFramesPerBatch) {
      delete[] batch;
      req->send(400, "text/plain", "Err - too many frames in one window");
      return;
    }
    // No report is returned for stream ops. The ask after the batch reads
    // the session watermark in one place.
    (void)ota->onFrame(batch + frame_off, frame_len, report, sizeof(report));
    off = next;
    count++;
    // Keep the AsyncTCP task's watchdog fresh between frames and let the
    // idle task run during a large window.
    serviceWatchdogIfDue(last_service);
  }
  delete[] batch;
  if (count == 0) {
    req->send(400, "text/plain", "Err - no frames in window");
    return;
  }
  // One ask after the batch yields next_expected for the app's window
  // repair. An idle or ready node answers nothing, so state stays the
  // authority and next only mirrors the report when one exists.
  int next_expected = -1;
  uint8_t ask[5] = {OTA_MAGIC0, OTA_MAGIC1, OTA_OP_ASK, 0, 0};
  // CRC over magic and op only. This matches buildOp with no body.
  {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < 3; i++) {
      crc ^= (uint16_t)ask[i] << 8;
      for (int b = 0; b < 8; b++) {
        crc = (crc & 0x8000) != 0 ? (uint16_t)((crc << 1) ^ 0x1021)
                                  : (uint16_t)(crc << 1);
      }
    }
    ask[3] = (uint8_t)(crc & 0xFF);
    ask[4] = (uint8_t)((crc >> 8) & 0xFF);
  }
  serviceWatchdogIfDue(last_service);
  size_t rlen = ota->onFrame(ask, 5, report, sizeof(report));
  if (rlen != 0) {
    next_expected = WifiOtaOpsPolicy::nextExpectedFromReport(report, rlen);
  }
  char status[CLI_REPLY_MAX];
  ota->formatStatus(status, sizeof(status));
  // next= line first so a fixed reader finds it without parsing state.
  // The status line follows for callers that already parse ota status.
  String body = "next=" + String(next_expected) + "\n";
  body += status;
  req->send(200, "text/plain", body);
}

void handleStatus(AsyncWebServerRequest* req, OtaUpdate* ota) {
  char reply[CLI_REPLY_MAX];
  otaServiceWatchdog();
  ota->formatStatus(reply, sizeof(reply));
  req->send(200, "text/plain", reply);
}

void handleApply(AsyncWebServerRequest* req, OtaUpdate* ota) {
  char reply[CLI_REPLY_MAX];
  otaServiceWatchdog();
  bool ok = ota->applyCommand(reply);
  otaServiceWatchdog();
  req->send(ok ? 200 : 400, "text/plain", reply);
}

void handleAbort(AsyncWebServerRequest* req, OtaUpdate* ota) {
  char reply[CLI_REPLY_MAX];
  bool ok = ota->abortCommand(reply);
  req->send(ok ? 200 : 400, "text/plain", reply);
}

}  // namespace

void WifiOtaOps::begin(OtaUpdate* ota) { _ota = ota; }

void WifiOtaOps::start() {
  if (_started || _ota == nullptr) return;
  if (WiFi.status() != WL_CONNECTED && WiFi.getMode() == WIFI_OFF) return;
  auto* server = new AsyncWebServer(8080);
  if (server == nullptr) return;
  server->on("/ota/status", HTTP_GET,
             [this](AsyncWebServerRequest* req) { handleStatus(req, _ota); });
  server->on("/ota/stage", HTTP_POST,
             [this](AsyncWebServerRequest* req) { handleStage(req, _ota); });
  server->on("/ota/ops", HTTP_POST,
             [this](AsyncWebServerRequest* req) { handleOps(req, _ota); });
  server->on("/ota/apply", HTTP_POST,
             [this](AsyncWebServerRequest* req) { handleApply(req, _ota); });
  server->on("/ota/abort", HTTP_POST,
             [this](AsyncWebServerRequest* req) { handleAbort(req, _ota); });
  server->begin();
  _server = server;
  _started = true;
}

#endif  // ESP32 && !DISABLE_WIFI_OTA
