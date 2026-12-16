#pragma once

// BleOtaOps.h: LoRa OTA ops served over BLE GATT on nRF52 OTA repeaters.
// Fork-owned. On nRF52 OTA builds this replaces the old BLE DFU service
// (which cannot update a Stage0 seed layout): `start ota` brings up Bluefruit
// and advertises this GATT service instead, so the app can run the verified
// LoRa pipeline (stage, op batches, SHA gate, apply and rollback) over BLE.
// Builds without the feature keep a stub so MyMesh compiles unchanged.

class OtaUpdate;

#if (defined(NRF52_OTA) || defined(NRF52_OTA_QSPI)) && \
    !defined(DISABLE_BLE_OTA_OPS)

class BleOtaOps {
public:
  void begin(OtaUpdate* ota);
  // Called by NRF52Board::startOTAUpdate() for the admin `start ota` command.
  // Fills the existing "OK - mac: ..." reply on success.
  bool start(const char* name, char* reply);
  void loop();
  // Stop advertising and drop the link immediately (external `ota abort`).
  void stop();
  // True while the armed session needs the loop awake.
  bool needsAwake() const;
};

// Bare hook for NRF52Board, which has no MyMesh instance to call through.
bool bleOtaStart(const char* name, char* reply);

#else

class BleOtaOps {
public:
  void begin(OtaUpdate* ota) { (void)ota; }
  void loop() {}
  void stop() {}
  bool needsAwake() const { return false; }
};

#endif
