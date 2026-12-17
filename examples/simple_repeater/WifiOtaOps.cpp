// WifiOtaOps.cpp: HTTP adapter for OtaUpdate on ESP32. See WifiOtaOps.h.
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
#include "OtaOpsCore.h"
#include "OtaOpsPolicy.h"
#include "OtaUpdate.h"

namespace {

using OtaOpsPolicy::kMaxBatchBytes;
using OtaOpsPolicy::kMaxOpsHex;

// One raw read-only query frame and its report. The largest query is an
// OP_BLOCK_FIND with 12 blocks (114 bytes); the largest report is 158 bytes.
constexpr size_t kMaxQueryFrame = 256;
constexpr size_t kMaxQueryHex = kMaxQueryFrame * 2;

void serviceWatchdogIfDue() {
  static uint32_t last_service = 0;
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
  bool decoded = OtaOpsPolicy::hexDecode(hex.c_str(), hex.length(), batch,
                                         kMaxBatchBytes, &batch_len);
  if (!decoded) {
    delete[] batch;
    req->send(400, "text/plain", "Err - ops field is not hex");
    return;
  }
  char body[OTA_OPS_REPLY_MAX];
  bool ok = OtaOpsCore::processBatch(ota, batch, batch_len, body, sizeof(body),
                                     serviceWatchdogIfDue);
  delete[] batch;
  req->send(ok ? 200 : 400, "text/plain", body);
}

void handleQuery(AsyncWebServerRequest* req, OtaUpdate* ota) {
  if (!req->hasParam("frame", true)) {
    req->send(400, "text/plain", "Err - frame field is required");
    return;
  }
  String hex = req->getParam("frame", true)->value();
  if (hex.length() == 0 || hex.length() > kMaxQueryHex) {
    req->send(400, "text/plain", "Err - frame field is empty or too large");
    return;
  }
  uint8_t frame[kMaxQueryFrame];
  size_t frame_len = 0;
  if (!OtaOpsPolicy::hexDecode(hex.c_str(), hex.length(), frame,
                               sizeof(frame), &frame_len)) {
    req->send(400, "text/plain", "Err - frame field is not hex");
    return;
  }
  uint8_t report[OTA_REPORT_MAX];
  otaServiceWatchdog();
  const size_t report_len = OtaOpsCore::processQuery(
      ota, frame, frame_len, report, sizeof(report));
  otaServiceWatchdog();
  if (report_len == 0) {
    req->send(400, "text/plain", "Err - query failed");
    return;
  }
  char out[kMaxQueryHex + 1];
  if (!OtaOpsPolicy::hexEncode(report, report_len, out, sizeof(out))) {
    req->send(500, "text/plain", "Err - query report too large");
    return;
  }
  req->send(200, "text/plain", out);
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
  server->on("/ota/query", HTTP_POST,
             [this](AsyncWebServerRequest* req) { handleQuery(req, _ota); });
  server->on("/ota/apply", HTTP_POST,
             [this](AsyncWebServerRequest* req) { handleApply(req, _ota); });
  server->on("/ota/abort", HTTP_POST,
             [this](AsyncWebServerRequest* req) { handleAbort(req, _ota); });
  server->begin();
  _server = server;
  _started = true;
}

#endif  // ESP32 && !DISABLE_WIFI_OTA
