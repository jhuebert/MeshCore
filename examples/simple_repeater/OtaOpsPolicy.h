// OtaOpsPolicy.h: pure, Arduino-free helpers for LoRa OTA ops served over
// another transport (WiFi HTTP or BLE GATT). Fork-owned. The app sends one
// window at a time: a batch of length-prefixed OTA frames, each frame exactly
// as it would ride in one REQ. This file owns the wire shape of that batch so
// the transport adapters stay thin calls into OtaUpdate and the shape is
// covered by the host suite.

#ifndef _OTA_OPS_POLICY_H
#define _OTA_OPS_POLICY_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace OtaOpsPolicy {

// Bounds keep one window small enough for an adapter task without heap churn.
// A frame over the wire is under 200 bytes, so a full window stays well under
// these caps.
constexpr size_t kMaxOpsHex = 4096;
constexpr size_t kMaxBatchBytes = 2048;
constexpr size_t kMaxFramesPerBatch = 16;
constexpr size_t kMinFrameLen = 5;  // magic, op and CRC minimum

inline int hexNibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Decode a hex field into bytes. Both inputs must be whole hex pairs and the
// output must fit the cap, so a bad field never leaves a partial batch.
inline bool hexDecode(const char* hex, size_t hex_len, uint8_t* out,
                      size_t cap, size_t* out_len) {
  if (out_len != nullptr) *out_len = 0;
  if (hex == nullptr || out == nullptr || out_len == nullptr) return false;
  if ((hex_len & 1) != 0 || hex_len / 2 > cap) return false;
  for (size_t i = 0; i < hex_len; i += 2) {
    int hi = hexNibble(hex[i]);
    int lo = hexNibble(hex[i + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i / 2] = (uint8_t)((hi << 4) | lo);
  }
  *out_len = hex_len / 2;
  return true;
}

// Encode bytes as lowercase hex plus a NUL terminator. The output buffer must
// hold 2 * len + 1 bytes.
inline bool hexEncode(const uint8_t* bytes, size_t len, char* out,
                      size_t cap) {
  static const char kHex[] = "0123456789abcdef";
  if (bytes == nullptr || out == nullptr) return false;
  if (len > (size_t)(-1) / 2 || cap < len * 2 + 1) return false;
  for (size_t i = 0; i < len; i++) {
    out[i * 2] = kHex[bytes[i] >> 4];
    out[i * 2 + 1] = kHex[bytes[i] & 0x0F];
  }
  out[len * 2] = 0;
  return true;
}

// Read the next length-prefixed frame in a decoded batch. On success it
// reports the frame offset and length and the offset just past it.
inline bool nextFrame(const uint8_t* batch, size_t batch_len, size_t off,
                      size_t* frame_off, size_t* frame_len, size_t* next_off) {
  if (batch == nullptr || frame_off == nullptr || frame_len == nullptr ||
      next_off == nullptr) return false;
  if (off + 2 > batch_len) return false;
  size_t len = (size_t)batch[off] | ((size_t)batch[off + 1] << 8);
  if (len < kMinFrameLen) return false;
  if (off + 2 + len > batch_len) return false;
  *frame_off = off + 2;
  *frame_len = len;
  *next_off = off + 2 + len;
  return true;
}

// Extract next_expected from an OP_REPORT frame. Returns -1 when the frame
// is not a well-formed report, so the caller can answer with state only.
inline int nextExpectedFromReport(const uint8_t* report, size_t len) {
  if (report == nullptr || len != 7) return -1;
  return (int)((size_t)report[3] | ((size_t)report[4] << 8));
}

// Encode one OTA frame into the batch at off. The caller guarantees room
// for the length prefix and the frame, so this never truncates.
inline size_t encodeFrame(uint8_t* batch, size_t off, const uint8_t* frame,
                          size_t frame_len) {
  batch[off] = (uint8_t)(frame_len & 0xFF);
  batch[off + 1] = (uint8_t)((frame_len >> 8) & 0xFF);
  if (frame_len > 0) memcpy(batch + off + 2, frame, frame_len);
  return off + 2 + frame_len;
}

}  // namespace OtaOpsPolicy

#endif  // _OTA_OPS_POLICY_H
