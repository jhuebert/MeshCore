// BleOtaOpsEsp32.cpp: BLE GATT adapter for OtaUpdate on ESP32 repeaters and
// observers using the framework's Bluedroid BLE stack. See BleOtaOps.h and
// BleOtaOpsPolicy.h for the shared transport framing. Request callbacks only
// assemble bytes; every CLI/op batch/query is processed in loop().

#include "BleOtaOps.h"

#if defined(ESP32) && !defined(DISABLE_BLE_OTA_OPS)

#include <Arduino.h>
#include <BLEDevice.h>
#include <BLE2902.h>
#include <stdio.h>
#include <string.h>

#include "BleOtaOpsPolicy.h"
#include "CliUtil.h"
#include "OtaOpsCore.h"
#include "OtaUpdate.h"

namespace {

using namespace BleOtaOpsPolicy;

enum RxState : uint8_t {
  kRxIdle = 0,
  kRxReceiving = 1,
  kRxReady = 2,
  kRxProcessing = 3,
};

OtaUpdate* s_ota = nullptr;

BLEServer* s_server = nullptr;
BLEService* s_service = nullptr;
BLECharacteristic* s_request = nullptr;
BLECharacteristic* s_response = nullptr;

bool s_ble_ready = false;
bool s_active = false;
bool s_stopping = false;
bool s_stop_after_reply = false;
volatile bool s_connected = false;
volatile uint16_t s_conn_id = 0;
volatile uint8_t s_rx_state = kRxIdle;
uint8_t s_rx_cmd = 0;
uint8_t s_rx_seq = 0;
volatile uint16_t s_rx_len = 0;
uint8_t s_rx_buf[kMaxRequestBody];

uint8_t s_tx_seq = 0;
uint16_t s_tx_len = 0;
uint16_t s_tx_off = 0;
uint8_t s_tx_buf[kMaxResponseBody];
uint32_t s_last_tx = 0;
uint32_t s_last_activity = 0;
uint32_t s_disconnect_at = 0;
uint32_t s_adv_restart_at = 0;

void fillMacReply(char* reply) {
  BLEAddress addr = BLEDevice::getAddress();
  const uint8_t* b = (const uint8_t*)addr.getNative();
  snprintf(reply, 64, "OK - mac: %02X:%02X:%02X:%02X:%02X:%02X",
           b[0], b[1], b[2], b[3], b[4], b[5]);
}

void stopAdvertising() {
  if (s_server != nullptr && s_server->getAdvertising() != nullptr) {
    s_server->getAdvertising()->stop();
  }
}

void finishStop() {
  s_active = false;
  s_stopping = false;
  s_stop_after_reply = false;
  s_disconnect_at = 0;
  s_adv_restart_at = 0;
  s_rx_state = kRxIdle;
  s_tx_len = 0;
  s_tx_off = 0;
}

void handleConnect(uint16_t conn_id) {
  if (s_connected && s_conn_id != conn_id) return;   // single client only
  s_conn_id = conn_id;
  s_connected = true;
  s_rx_state = kRxIdle;
  s_tx_len = 0;
  s_tx_off = 0;
  s_adv_restart_at = 0;
  s_last_activity = millis();
  stopAdvertising();
}

void handleDisconnect() {
  s_connected = false;
  s_rx_state = kRxIdle;
  s_tx_len = 0;
  s_tx_off = 0;
  if (s_active && !s_stopping && !s_stop_after_reply) {
    s_adv_restart_at = millis() + 200;
  }
}

class OtaServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer* server) override {
    (void)server;
    handleConnect(server != nullptr ? server->getConnId() : 0);
  }
  void onConnect(BLEServer* server, esp_ble_gatts_cb_param_t* param) override {
    (void)server;
    handleConnect(param->connect.conn_id);
  }
  void onDisconnect(BLEServer* server) override {
    (void)server;
    handleDisconnect();
  }
  void onDisconnect(BLEServer* server, esp_ble_gatts_cb_param_t* param) override {
    (void)server;
    (void)param;
    handleDisconnect();
  }
  void onMtuChanged(BLEServer* server, esp_ble_gatts_cb_param_t* param) override {
    (void)server;
    (void)param;
    s_last_activity = millis();
  }
};

class OtaRequestCallbacks : public BLECharacteristicCallbacks {
  // Runs in the Bluedroid callback task. Keep it to header validation and a
  // bounded memcpy; loop() processes the assembled request.
  void onWrite(BLECharacteristic* chr, esp_ble_gatts_cb_param_t* param) override {
    (void)param;
    if (!s_active || s_stopping || chr == nullptr) return;
    const uint8_t* data = chr->getData();
    const size_t len = chr->getLength();
    ChunkHeader h;
    if (!parseRequestChunk(data, len, &h)) return;
    const uint8_t st = s_rx_state;
    if (h.flags & kFlagStart) {
      if (st == kRxReady || st == kRxProcessing) return;
      s_rx_cmd = h.cmd;
      s_rx_seq = h.seq;
      s_rx_len = 0;
      s_rx_state = kRxReceiving;
    } else if (st != kRxReceiving) {
      return;
    }
    if (h.cmd != s_rx_cmd || h.seq != s_rx_seq) {
      s_rx_state = kRxIdle;
      return;
    }
    const size_t plen = len - kRequestHeaderLen;
    const size_t cur = s_rx_len;
    if (plen > kMaxRequestBody - cur) {
      s_rx_state = kRxIdle;
      return;
    }
    if (plen > 0) memcpy(s_rx_buf + cur, data + kRequestHeaderLen, plen);
    s_rx_len = (uint16_t)(cur + plen);
    s_last_activity = millis();
    if (h.flags & kFlagEnd) {
      __sync_synchronize();
      s_rx_state = kRxReady;
    }
  }
};

OtaRequestCallbacks s_request_callbacks;

bool beginService(const char* name) {
  char dev_name[29];
  snprintf(dev_name, sizeof(dev_name), "%s",
           (name != nullptr && name[0] != 0) ? name : "MeshCore-OTA");
  BLEDevice::init(dev_name);
  BLEDevice::setMTU(247);
  s_server = BLEDevice::createServer();
  if (s_server == nullptr) return false;
  s_server->setCallbacks(new OtaServerCallbacks());
  s_service = s_server->createService(kServiceUuid);
  if (s_service == nullptr) return false;
  s_request = s_service->createCharacteristic(
      kRequestUuid, BLECharacteristic::PROPERTY_WRITE |
                        BLECharacteristic::PROPERTY_WRITE_NR);
  if (s_request == nullptr) return false;
  s_request->setCallbacks(&s_request_callbacks);
  s_response = s_service->createCharacteristic(
      kResponseUuid, BLECharacteristic::PROPERTY_NOTIFY);
  if (s_response == nullptr) return false;
  s_response->addDescriptor(new BLE2902());
  s_service->start();
  BLEAdvertising* adv = s_server->getAdvertising();
  if (adv == nullptr) return false;
  adv->addServiceUUID(kServiceUuid);
  return true;
}

void startAdvertising() {
  if (s_server == nullptr) return;
  BLEAdvertising* adv = s_server->getAdvertising();
  if (adv == nullptr) return;
  adv->start();
  s_adv_restart_at = 0;
}

void finishResponse(uint32_t now) {
  s_tx_len = 0;
  s_tx_off = 0;
  if (s_stop_after_reply) {
    s_stop_after_reply = false;
    s_stopping = true;
    s_disconnect_at = now + 200;
  }
  if (s_rx_state == kRxProcessing) s_rx_state = kRxIdle;
}

void sendResponseChunk(uint32_t now) {
  if (s_tx_off >= s_tx_len) {
    finishResponse(now);
    return;
  }
  if (!s_connected || s_server == nullptr || s_response == nullptr) {
    finishResponse(now);
    return;
  }
  uint16_t mtu = s_server->getPeerMTU(s_conn_id);
  if (mtu == 0) mtu = 23;
  const size_t cap = responseChunkCapacity(mtu);
  if (cap == 0) {
    finishResponse(now);
    return;
  }
  const size_t remaining = (size_t)s_tx_len - s_tx_off;
  const size_t take = nextChunkLen(remaining, cap);
  const uint8_t flags = chunkFlags(s_tx_off == 0, s_tx_off + take == s_tx_len);
  uint8_t chunk[247];
  const size_t n = buildResponseChunk(chunk, sizeof(chunk), s_tx_seq, flags,
                                      s_tx_buf + s_tx_off, take);
  if (n == 0) {
    finishResponse(now);
    return;
  }
  s_response->setValue(chunk, n);
  s_response->notify();
  s_last_tx = now;
  s_tx_off = (uint16_t)(s_tx_off + take);
  if (s_tx_off >= s_tx_len) finishResponse(now);
}

void processRequest(uint32_t now) {
  s_rx_state = kRxProcessing;
  __sync_synchronize();
  const uint16_t rlen = s_rx_len;
  const uint8_t cmd = s_rx_cmd;
  const uint8_t seq = s_rx_seq;
  char reply[OTA_OPS_REPLY_MAX];
  reply[0] = 0;

  if (cmd == kCmdQuery) {
    uint8_t report[OTA_REPORT_MAX];
    size_t report_len = 0;
    if (rlen <= sizeof(s_rx_buf)) {
      report_len = OtaOpsCore::processQuery(s_ota, s_rx_buf, rlen, report,
                                            sizeof(report));
    }
    s_last_activity = now;
    s_tx_seq = seq;
    s_tx_off = 0;
    if (report_len > 0 && report_len <= sizeof(s_tx_buf)) {
      memcpy(s_tx_buf, report, report_len);
      s_tx_len = (uint16_t)report_len;
    } else {
      const char* err = "Err - query failed";
      const size_t n = strlen(err);
      memcpy(s_tx_buf, err, n);
      s_tx_len = (uint16_t)n;
    }
    return;
  }

  if (cmd == kCmdCli) {
    if (rlen > kMaxCliBody || memchr(s_rx_buf, 0, rlen) != nullptr) {
      snprintf(reply, sizeof(reply), "Err - command too long or malformed");
    } else {
      char line[kMaxCliBody + 1];
      memcpy(line, s_rx_buf, rlen);
      line[rlen] = 0;
      char cli_reply[CLI_REPLY_MAX];
      cli_reply[0] = 0;
      otaCLI(*s_ota, line, cli_reply);
      snprintf(reply, sizeof(reply), "%s", cli_reply);
      if (strcmp(cli_reply, "OK - aborted") == 0) {
        s_stop_after_reply = true;
        stopAdvertising();
      }
    }
  } else if (cmd == kCmdOps) {
    (void)OtaOpsCore::processBatch(s_ota, s_rx_buf, rlen, reply, sizeof(reply));
  } else {
    snprintf(reply, sizeof(reply), "Err - unknown BLE OTA request");
  }

  s_last_activity = now;
  s_tx_seq = seq;
  s_tx_off = 0;
  const size_t reply_len = strlen(reply);
  if (reply_len == 0 || reply_len > sizeof(s_tx_buf)) {
    s_tx_len = 0;
    finishResponse(now);
  } else {
    memcpy(s_tx_buf, reply, reply_len);
    s_tx_len = (uint16_t)reply_len;
  }
}

}  // namespace

void BleOtaOps::begin(OtaUpdate* ota) { s_ota = ota; }

bool BleOtaOps::start(const char* name, char* reply) {
  if (s_ota == nullptr) return false;
  if (s_active && !s_stopping) {
    s_last_activity = millis();
    fillMacReply(reply);
    return true;
  }
  if (!s_ble_ready) {
    if (!beginService(name)) return false;
    s_ble_ready = true;
  }
  s_stopping = false;
  s_stop_after_reply = false;
  s_disconnect_at = 0;
  s_adv_restart_at = 0;
  s_rx_state = kRxIdle;
  s_tx_len = 0;
  s_tx_off = 0;
  s_active = true;
  s_last_activity = millis();
  if (!s_connected) startAdvertising();
  fillMacReply(reply);
  return true;
}

void BleOtaOps::stop() {
  if (!s_active) return;
  stopAdvertising();
  if (s_connected && s_server != nullptr) s_server->disconnect(s_conn_id);
  finishStop();
}

bool BleOtaOps::needsAwake() const { return s_active; }

void BleOtaOps::loop() {
  if (!s_active) return;
  const uint32_t now = millis();
  if (s_adv_restart_at != 0 && (int32_t)(now - s_adv_restart_at) >= 0) {
    if (!s_connected && !s_stopping) startAdvertising();
  }
  if (!s_connected && (s_stopping || s_stop_after_reply)) {
    finishStop();
    return;
  }
  if (s_rx_state == kRxReady) processRequest(now);
  if (s_tx_off < s_tx_len &&
      (s_tx_off == 0 || (uint32_t)(now - s_last_tx) >= 5u)) {
    sendResponseChunk(now);
  }
  if (s_stopping) {
    if (s_disconnect_at != 0 && (int32_t)(now - s_disconnect_at) >= 0) {
      if (s_connected && s_server != nullptr) s_server->disconnect(s_conn_id);
      finishStop();
    }
    return;
  }
  if ((uint32_t)(now - s_last_activity) >= kIdleTimeoutMs) {
    stop();
  }
}

#endif  // ESP32 && !DISABLE_BLE_OTA_OPS
