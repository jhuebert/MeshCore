// BleOtaOps.cpp: BLE GATT adapter for OtaUpdate on nRF52 OTA repeaters.
// See BleOtaOps.h and BleOtaOpsPolicy.h for the transport framing. Request
// callbacks only assemble bytes; every CLI/op batch is processed in loop().

#include "BleOtaOps.h"

#if (defined(NRF52_OTA) || defined(NRF52_OTA_QSPI)) && \
    !defined(DISABLE_BLE_OTA_OPS)

#include <Arduino.h>
#include <bluefruit.h>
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

BleOtaOps* s_instance = nullptr;
OtaUpdate* s_ota = nullptr;

BLEService s_service(kServiceUuid);
BLECharacteristic s_request(kRequestUuid);
BLECharacteristic s_response(kResponseUuid);

bool s_ble_ready = false;
bool s_active = false;
bool s_stopping = false;
bool s_stop_after_reply = false;
volatile uint8_t s_rx_state = kRxIdle;
uint8_t s_rx_cmd = 0;
uint8_t s_rx_seq = 0;
volatile uint16_t s_rx_len = 0;
uint8_t s_rx_buf[kMaxRequestBody];

uint8_t s_tx_seq = 0;
uint16_t s_tx_len = 0;
uint16_t s_tx_off = 0;
uint8_t s_tx_buf[kMaxResponseBody];

uint16_t s_conn = BLE_CONN_HANDLE_INVALID;
uint32_t s_last_activity = 0;
uint32_t s_disconnect_at = 0;

void fillMacReply(char* reply) {
  uint8_t mac_addr[6];
  memset(mac_addr, 0, sizeof(mac_addr));
  Bluefruit.getAddr(mac_addr);
  snprintf(reply, 64, "OK - mac: %02X:%02X:%02X:%02X:%02X:%02X",
           mac_addr[5], mac_addr[4], mac_addr[3], mac_addr[2], mac_addr[1],
           mac_addr[0]);
}

void stopAdvertising() {
  Bluefruit.Advertising.restartOnDisconnect(false);
  Bluefruit.Advertising.stop();
}

void finishStop() {
  s_active = false;
  s_stopping = false;
  s_stop_after_reply = false;
  s_disconnect_at = 0;
  s_rx_state = kRxIdle;
  s_tx_len = 0;
  s_tx_off = 0;
  s_conn = BLE_CONN_HANDLE_INVALID;
}

// The write callback runs in the SoftDevice event context. Keep it to header
// validation and a bounded memcpy; loop() processes the request.
void onRequestWrite(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data,
                    uint16_t len) {
  (void)conn_hdl;
  (void)chr;
  if (!s_active || s_stopping) return;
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
  const size_t plen = (size_t)len - kRequestHeaderLen;
  const size_t cur = s_rx_len;
  if (plen > kMaxRequestBody - cur) {
    s_rx_state = kRxIdle;
    return;
  }
  if (plen > 0) memcpy(s_rx_buf + cur, data + kRequestHeaderLen, plen);
  s_rx_len = (uint16_t)(cur + plen);
  s_last_activity = millis();
  if (h.flags & kFlagEnd) {
    __DMB();
    s_rx_state = kRxReady;
  }
}

bool beginService() {
  s_request.setProperties(CHR_PROPS_WRITE | CHR_PROPS_WRITE_WO_RESP);
  s_request.setPermission(SECMODE_NO_ACCESS, SECMODE_OPEN);
  s_request.setMaxLen(247);
  s_request.setUserDescriptor("REQ");
  s_request.setWriteCallback(onRequestWrite, false);

  s_response.setProperties(CHR_PROPS_NOTIFY);
  s_response.setPermission(SECMODE_OPEN, SECMODE_NO_ACCESS);
  s_response.setMaxLen(247);
  s_response.setUserDescriptor("RSP");

  if (s_service.begin() != ERROR_NONE) return false;
  if (s_request.begin() != ERROR_NONE) return false;
  if (s_response.begin() != ERROR_NONE) return false;
  return true;
}

void configureAdvertisingOnce() {
  Bluefruit.Advertising.addFlags(BLE_GAP_ADV_FLAGS_LE_ONLY_GENERAL_DISC_MODE);
  Bluefruit.Advertising.addTxPower();
  Bluefruit.Advertising.addService(s_service);
  Bluefruit.ScanResponse.addName();
  Bluefruit.Advertising.setInterval(32, 244);
  Bluefruit.Advertising.setFastTimeout(30);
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
  const uint16_t conn = Bluefruit.connHandle();
  if (conn == BLE_CONN_HANDLE_INVALID) {
    finishResponse(now);
    return;
  }
  BLEConnection* c = Bluefruit.Connection(conn);
  if (c == nullptr || !s_response.notifyEnabled(conn)) {
    finishResponse(now);
    return;
  }
  const size_t cap = responseChunkCapacity(c->getMtu());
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
  if (!s_response.notify(conn, chunk, n)) return;   // HVN queue full: retry next loop
  s_tx_off = (uint16_t)(s_tx_off + take);
  if (s_tx_off >= s_tx_len) finishResponse(now);
}

void processRequest(uint32_t now) {
  s_rx_state = kRxProcessing;
  __DMB();
  const uint16_t rlen = s_rx_len;
  const uint8_t cmd = s_rx_cmd;
  const uint8_t seq = s_rx_seq;
  char reply[OTA_OPS_REPLY_MAX];
  reply[0] = 0;

  if (cmd == kCmdQuery) {
    // Raw read-only query frame in, raw report frame out. A failed query
    // answers with ASCII text so the client can fail fast and fall back.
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

void BleOtaOps::begin(OtaUpdate* ota) {
  s_ota = ota;
  s_instance = this;
}

bool BleOtaOps::start(const char* name, char* reply) {
  if (s_ota == nullptr) return false;
  if (s_active && !s_stopping) {
    s_last_activity = millis();
    fillMacReply(reply);
    return true;
  }
  if (!s_ble_ready) {
    Bluefruit.configPrphBandwidth(BANDWIDTH_MAX);
    if (!Bluefruit.begin(1, 0)) return false;
    Bluefruit.setTxPower(4);
    Bluefruit.setName(name);
    if (!beginService()) return false;
    Bluefruit.Periph.setConnInterval(12, 24);
    Bluefruit.Periph.setConnSlaveLatency(0);
    Bluefruit.Periph.setConnSupervisionTimeout(400);
    configureAdvertisingOnce();
    s_ble_ready = true;
  }
  s_stopping = false;
  s_stop_after_reply = false;
  s_disconnect_at = 0;
  s_rx_state = kRxIdle;
  s_tx_len = 0;
  s_tx_off = 0;
  Bluefruit.Advertising.restartOnDisconnect(true);
  Bluefruit.Advertising.start(0);
  s_conn = Bluefruit.connHandle();
  s_active = true;
  s_last_activity = millis();
  fillMacReply(reply);
  return true;
}

void BleOtaOps::stop() {
  if (!s_active) return;
  stopAdvertising();
  const uint16_t conn = Bluefruit.connHandle();
  if (conn != BLE_CONN_HANDLE_INVALID) Bluefruit.disconnect(conn);
  finishStop();
}

bool BleOtaOps::needsAwake() const { return s_active; }

bool BleOtaOps::coexistenceActive() { return false; }

void BleOtaOps::loop() {
  if (!s_active) return;
  const uint32_t now = millis();
  const uint16_t conn = Bluefruit.connHandle();
  if (conn != s_conn) {
    s_conn = conn;
    s_last_activity = now;
    s_rx_state = kRxIdle;
    s_tx_len = 0;
    s_tx_off = 0;
    if ((s_stopping || s_stop_after_reply) &&
        conn == BLE_CONN_HANDLE_INVALID) {
      finishStop();
      return;
    }
  }
  if (s_rx_state == kRxReady) {
    processRequest(now);
  }
  if (s_tx_off < s_tx_len) {
    sendResponseChunk(now);
  }
  if (s_stopping) {
    if (s_disconnect_at != 0 && (int32_t)(now - s_disconnect_at) >= 0) {
      if (s_conn != BLE_CONN_HANDLE_INVALID) Bluefruit.disconnect(s_conn);
      finishStop();
    }
    return;
  }
  if ((uint32_t)(now - s_last_activity) >= kIdleTimeoutMs) {
    stop();
  }
}

bool bleOtaStart(const char* name, char* reply) {
  return s_instance != nullptr && s_instance->start(name, reply);
}

#endif  // NRF52 OTA && !DISABLE_BLE_OTA_OPS
