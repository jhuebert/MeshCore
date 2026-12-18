// BleOtaOpsPolicy.h: pure, Arduino-free helpers for serving LoRa OTA ops
// over BLE GATT. Fork-owned. The GATT transport has two characteristics: a
// request characteristic the client writes and a response characteristic the
// repeater notifies. Each ATT write/notification carries a short transport
// header followed by a fragment of one logical request/reply:
//
//   request chunk:  [cmd:u8][seq:u8][flags:u8][payload...]
//   response chunk: [seq:u8][flags:u8][payload...]
//
// flags bit0 starts a message and bit1 ends it. A message fitting one ATT
// payload has both bits set. The logical request body for cmd=kCmdCli is an
// `ota` CLI subcommand (for example "stage ...", "status", "apply",
// "abort"); for cmd=kCmdOps it is one raw batch of length-prefixed OTA frames
// exactly as used by the WiFi ops adapter; for cmd=kCmdQuery it is one raw
// read-only OTA frame (OP_INFO, OP_STATUS, OP_PING, OP_BLOCK_HASH,
// OP_BLOCK_FIND or OP_STAGED_HASH) and the response body is the raw report
// frame bytes. One request-response exchange at a time keeps the reassembly
// buffer bounded.

#ifndef _BLE_OTA_OPS_POLICY_H
#define _BLE_OTA_OPS_POLICY_H

#include <stddef.h>
#include <stdint.h>

#include "OtaOpsPolicy.h"

namespace BleOtaOpsPolicy {

constexpr const char* kServiceUuid =
    "4f544f00-424c-454f-5441-000000000001";
constexpr const char* kRequestUuid =
    "4f544f00-424c-454f-5441-000000000002";
constexpr const char* kResponseUuid =
    "4f544f00-424c-454f-5441-000000000003";

constexpr size_t kRequestHeaderLen = 3;   // cmd, seq, flags
constexpr size_t kResponseHeaderLen = 2;  // seq, flags
constexpr size_t kMaxRequestBody = OtaOpsPolicy::kMaxBatchBytes;
constexpr size_t kMaxResponseBody = 192;
// Matches MAX_PACKET_PAYLOAD (184) without pulling Arduino headers into this
// policy. Longer CLI payloads are rejected by the adapter.
constexpr size_t kMaxCliBody = 184;
// An armed BLE session that has no connection or no request activity for this
// long stops advertising and drops the link.
constexpr uint32_t kIdleTimeoutMs = 120000;

constexpr uint8_t kFlagStart = 0x01;
constexpr uint8_t kFlagEnd = 0x02;
constexpr uint8_t kFlagMask = kFlagStart | kFlagEnd;

constexpr uint8_t kCmdCli = 1;
constexpr uint8_t kCmdOps = 2;
constexpr uint8_t kCmdQuery = 3;

struct ChunkHeader {
  uint8_t cmd;
  uint8_t seq;
  uint8_t flags;
};

inline bool validCmd(uint8_t cmd) {
  return cmd == kCmdCli || cmd == kCmdOps || cmd == kCmdQuery;
}

inline bool validFlags(uint8_t flags) {
  // Middle chunks carry no start/end bit; only unknown bits are invalid.
  return (flags & ~kFlagMask) == 0;
}

// Parse a request chunk header. `len` is the full ATT write payload.
inline bool parseRequestChunk(const uint8_t* chunk, size_t len,
                              ChunkHeader* out) {
  if (chunk == nullptr || out == nullptr || len < kRequestHeaderLen) return false;
  out->cmd = chunk[0];
  out->seq = chunk[1];
  out->flags = chunk[2];
  return validCmd(out->cmd) && validFlags(out->flags);
}

// Parse a response chunk header. `len` is the full notification payload.
inline bool parseResponseChunk(const uint8_t* chunk, size_t len,
                               uint8_t* seq, uint8_t* flags) {
  if (chunk == nullptr || seq == nullptr || flags == nullptr ||
      len < kResponseHeaderLen) {
    return false;
  }
  *seq = chunk[0];
  *flags = chunk[1];
  return validFlags(*flags);
}

// Room for payload bytes in one request ATT write at the negotiated ATT MTU.
inline size_t requestChunkCapacity(uint16_t attMtu) {
  // ATT write payload is mtu - 3 (opcode + handle), minus our 3-byte header.
  if (attMtu <= 3 + kRequestHeaderLen) return 0;
  return (size_t)attMtu - 3 - kRequestHeaderLen;
}

// Room for payload bytes in one notification at the negotiated ATT MTU.
inline size_t responseChunkCapacity(uint16_t attMtu) {
  // ATT notification payload is mtu - 3 (opcode + handle), minus 2-byte header.
  if (attMtu <= 3 + kResponseHeaderLen) return 0;
  return (size_t)attMtu - 3 - kResponseHeaderLen;
}

inline uint8_t chunkFlags(bool first, bool last) {
  return (uint8_t)((first ? kFlagStart : 0) | (last ? kFlagEnd : 0));
}

// Build one request chunk. Returns 0 if the header is invalid or the payload
// does not fit cap.
inline size_t buildRequestChunk(uint8_t* out, size_t cap, uint8_t cmd,
                                uint8_t seq, uint8_t flags,
                                const uint8_t* payload, size_t payload_len) {
  if (out == nullptr || !validCmd(cmd) || !validFlags(flags)) return 0;
  if (payload_len > 0 && payload == nullptr) return 0;
  if (cap < kRequestHeaderLen || payload_len > cap - kRequestHeaderLen) return 0;
  out[0] = cmd;
  out[1] = seq;
  out[2] = flags;
  if (payload_len > 0) {
    for (size_t i = 0; i < payload_len; i++) {
      out[kRequestHeaderLen + i] = payload[i];
    }
  }
  return kRequestHeaderLen + payload_len;
}

// Build one response chunk. Returns 0 if flags are invalid or it does not fit.
inline size_t buildResponseChunk(uint8_t* out, size_t cap, uint8_t seq,
                                 uint8_t flags, const uint8_t* payload,
                                 size_t payload_len) {
  if (out == nullptr || !validFlags(flags)) return 0;
  if (payload_len > 0 && payload == nullptr) return 0;
  if (cap < kResponseHeaderLen || payload_len > cap - kResponseHeaderLen) return 0;
  out[0] = seq;
  out[1] = flags;
  if (payload_len > 0) {
    for (size_t i = 0; i < payload_len; i++) {
      out[kResponseHeaderLen + i] = payload[i];
    }
  }
  return kResponseHeaderLen + payload_len;
}

// Compute the chunk payload size for a split message and range. Both helpers
// keep the split arithmetic in one place for the firmware and the host tests.
inline size_t nextChunkLen(size_t remaining, size_t capacity) {
  return remaining < capacity ? remaining : capacity;
}

}  // namespace BleOtaOpsPolicy

#endif  // _BLE_OTA_OPS_POLICY_H
