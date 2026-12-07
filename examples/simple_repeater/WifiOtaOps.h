#pragma once

// WifiOtaOps.h — LoRa OTA ops served over WiFi HTTP on ESP32 repeaters.
// Fork-owned. start ota still starts the stock ElegantOTA update page; this
// class adds a second server on port 8080 that feeds the same OtaUpdate
// engine, so the app can run the verified LoRa pipeline (stage, literal
// ops, SHA gate, apply and rollback) without the LoRa radio. Non-ESP32
// builds keep a stub so MyMesh compiles unchanged.

class OtaUpdate;

#if defined(ESP32)

class WifiOtaOps {
public:
  void begin(OtaUpdate* ota);
  void start();

private:
  OtaUpdate* _ota = nullptr;
  void* _server = nullptr;
  bool _started = false;
};

#else  // !ESP32

class WifiOtaOps {
public:
  void begin(OtaUpdate* ota) { (void)ota; }
  void start() {}
};

#endif  // ESP32
