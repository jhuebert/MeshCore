#pragma once

// BleOtaOps.h: LoRa OTA ops served over BLE GATT on nRF52 OTA repeaters and
// ESP32 repeater/observer builds. Fork-owned. On nRF52 OTA builds this
// replaces the old BLE DFU service (which cannot update a Stage0 seed
// layout): `start ota` brings up Bluefruit and advertises this GATT service
// instead, so the app can run the verified LoRa pipeline (stage, op batches,
// SHA gate, apply and rollback) over BLE. ESP32 builds use NimBLE-Arduino
// and start the service with `start ota ble`. Builds without the feature keep
// a stub so MyMesh compiles unchanged.

#include "OtaUpdate.h"

class OtaUpdate;

#ifdef OTA_HAS_BLE_OTA

class BleOtaOps {
public:
  void begin(OtaUpdate* ota);
  // Called by NRF52Board::startOTAUpdate() for `start ota`, or by MyMesh for
  // the admin `start ota ble` command on ESP32. Fills the existing
  // "OK - mac: ..." reply on success.
  bool start(const char* name, char* reply);
  void loop();
  // Stop advertising and drop the link immediately (external `ota abort`).
  void stop();
  // True while the armed session needs the loop awake.
  bool needsAwake() const;
  // True once this boot has initialized the BLE controller (NimBLE) so WiFi
  // coexistence must keep modem sleep on. Always false off ESP32.
  static bool coexistenceActive();
};

#if defined(NRF52_OTA) || defined(NRF52_OTA_QSPI)
// Bare hook for NRF52Board, which has no MyMesh instance to call through.
bool bleOtaStart(const char* name, char* reply);
#endif

#else

class BleOtaOps {
public:
  void begin(OtaUpdate* ota) { (void)ota; }
  bool start(const char* name, char* reply) {
    (void)name;
    (void)reply;
    return false;
  }
  void loop() {}
  void stop() {}
  bool needsAwake() const { return false; }
  static bool coexistenceActive() { return false; }
};

#endif
