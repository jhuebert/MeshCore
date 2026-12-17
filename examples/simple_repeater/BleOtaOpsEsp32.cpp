// BleOtaOpsEsp32.cpp: BLE GATT adapter for OtaUpdate on ESP32 repeaters and
// observers using the NimBLE-Arduino BLE stack. See BleOtaOps.h and
// BleOtaOpsPolicy.h for the shared transport framing. Request callbacks only
// assemble bytes; every CLI/op batch/query is processed in loop().

#include "BleOtaOps.h"

#if defined(ESP32) && !defined(DISABLE_BLE_OTA_OPS)

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <esp_wifi.h>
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

NimBLEServer* s_server = nullptr;
NimBLEService* s_service = nullptr;
NimBLECharacteristic* s_request = nullptr;
NimBLECharacteristic* s_response = nullptr;

bool s_ble_ready = false;
volatile bool s_coex_active = false;
bool s_active = false;
bool s_stopping = false;
bool s_stop_after_reply = false;
volatile bool s_connected = false;
volatile uint16_t s_conn_handle = 0;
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

// ESP-IDF's software coexistence aborts when the BT controller is enabled
// while WiFi modem sleep is off (WIFI_PS_NONE). The observer defaults to
// powersave "none"; switch the live WiFi driver to minimum modem sleep before
// NimBLE starts, leaving the stored preference unchanged. The observer worker
// keeps it clamped while coexistenceActive() is true.
void ensureWifiModemSleepForCoexistence() {
  wifi_ps_type_t ps = WIFI_PS_NONE;
  if (esp_wifi_get_ps(&ps) == ESP_OK && ps == WIFI_PS_NONE) {
    (void)esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
  }
}

void fillMacReply(char* reply) {
  NimBLEAddress addr = NimBLEDevice::getAddress();
  const uint8_t* b = addr.getVal();
  snprintf(reply, 64, "OK - mac: %02X:%02X:%02X:%02X:%02X:%02X",
           b[5], b[4], b[3], b[2], b[1], b[0]);
}

void serviceWatchdogIfDue() {
  static uint32_t last_service = 0;
  const uint32_t now = millis();
  if ((uint32_t)(now - last_service) < 250u) return;
  otaServiceWatchdog();
  last_service = now;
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

void handleConnect(NimBLEServer* server, uint16_t conn_handle) {
  // Single client only: refuse a second peer or one that arrives after stop.
  if (!s_active) {
    if (server != nullptr) server->disconnect(conn_handle);
    return;
  }
  if (s_connected) {
    if (s_conn_handle != conn_handle && server != nullptr) {
      server->disconnect(conn_handle);
    }
    return;
  }
  s_conn_handle = conn_handle;
  s_connected = true;
  s_rx_state = kRxIdle;
  s_tx_len = 0;
  s_tx_off = 0;
  s_adv_restart_at = 0;
  s_last_activity = millis();
  stopAdvertising();
}

void handleDisconnect(uint16_t conn_handle) {
  if (!s_connected || s_conn_handle != conn_handle) return;
  s_connected = false;
  s_rx_state = kRxIdle;
  s_tx_len = 0;
  s_tx_off = 0;
  if (s_active && !s_stopping && !s_stop_after_reply) {
    s_adv_restart_at = millis() + 200;
  }
}

class OtaServerCallbacks : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer* server, NimBLEConnInfo& connInfo) override {
    handleConnect(server, connInfo.getConnHandle());
  }
  void onDisconnect(NimBLEServer* server, NimBLEConnInfo& connInfo,
                    int reason) override {
    (void)server;
    (void)reason;
    handleDisconnect(connInfo.getConnHandle());
  }
  void onMTUChange(uint16_t mtu, NimBLEConnInfo& connInfo) override {
    (void)mtu;
    if (connInfo.getConnHandle() == s_conn_handle) {
      s_last_activity = millis();
    }
  }
};

class OtaRequestCallbacks : public NimBLECharacteristicCallbacks {
  // Runs in the NimBLE host callback task. Keep it to header validation and a
  // bounded memcpy; loop() processes the assembled request.
  void onWrite(NimBLECharacteristic* chr, NimBLEConnInfo& connInfo) override {
    if (!s_active || s_stopping || chr == nullptr) return;
    if (!s_connected || connInfo.getConnHandle() != s_conn_handle) return;
    const NimBLEAttValue& value = chr->getValue();
    const uint8_t* data = value.data();
    const size_t len = value.size();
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
  if (!NimBLEDevice::init(dev_name)) return false;
  if (!NimBLEDevice::setMTU(247)) return false;
  s_server = NimBLEDevice::createServer();
  if (s_server == nullptr) return false;
  s_server->setCallbacks(new OtaServerCallbacks());
  s_service = s_server->createService(kServiceUuid);
  if (s_service == nullptr) return false;
  s_request = s_service->createCharacteristic(
      kRequestUuid,
      NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
  if (s_request == nullptr) return false;
  s_request->setCallbacks(&s_request_callbacks);
  s_response = s_service->createCharacteristic(kResponseUuid,
                                               NIMBLE_PROPERTY::NOTIFY);
  if (s_response == nullptr) return false;
  if (!s_server->start()) return false;
  NimBLEAdvertising* adv = s_server->getAdvertising();
  if (adv == nullptr) return false;
  adv->enableScanResponse(true);
  adv->setName(dev_name);
  adv->addServiceUUID(kServiceUuid);
  return true;
}

bool startAdvertising() {
  if (s_server == nullptr) return false;
  NimBLEAdvertising* adv = s_server->getAdvertising();
  if (adv == nullptr) return false;
  if (!adv->start()) {
    s_adv_restart_at = millis() + 200;
    return false;
  }
  s_adv_restart_at = 0;
  return true;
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
  uint16_t mtu = s_server->getPeerMTU(s_conn_handle);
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
  s_last_tx = now;
  if (!s_response->notify(chunk, n, s_conn_handle)) return;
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
    s_last_tx = now - 5u;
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
    (void)OtaOpsCore::processBatch(s_ota, s_rx_buf, rlen, reply, sizeof(reply),
                                   serviceWatchdogIfDue);
  } else {
    snprintf(reply, sizeof(reply), "Err - unknown BLE OTA request");
  }

  s_last_activity = now;
  s_tx_seq = seq;
  s_tx_off = 0;
  s_last_tx = now - 5u;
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
    s_coex_active = true;
    ensureWifiModemSleepForCoexistence();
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
  if (!s_connected && !startAdvertising()) {
    finishStop();
    return false;
  }
  fillMacReply(reply);
  return true;
}

void BleOtaOps::stop() {
  if (!s_active) return;
  stopAdvertising();
  if (s_connected && s_server != nullptr) s_server->disconnect(s_conn_handle);
  finishStop();
}

bool BleOtaOps::needsAwake() const { return s_active; }

bool BleOtaOps::coexistenceActive() { return s_coex_active; }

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
  if (s_tx_off < s_tx_len && (uint32_t)(now - s_last_tx) >= 5u) {
    sendResponseChunk(now);
  }
  if (s_stopping) {
    if (s_disconnect_at != 0 && (int32_t)(now - s_disconnect_at) >= 0) {
      if (s_connected && s_server != nullptr)
        s_server->disconnect(s_conn_handle);
      finishStop();
    }
    return;
  }
  if ((uint32_t)(now - s_last_activity) >= kIdleTimeoutMs) {
    stop();
  }
}

#endif  // ESP32 && !DISABLE_BLE_OTA_OPS
