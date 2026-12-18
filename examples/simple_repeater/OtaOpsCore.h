// OtaOpsCore.h: shared batch processing for the non-LoRa OTA transports
// (WiFi HTTP and BLE GATT). Fork-owned. Both adapters hand each decoded batch
// of length-prefixed OTA frames to processBatch() so the reply shape and the
// final OP_ASK watermark stay identical across transports.

#ifndef _OTA_OPS_CORE_H
#define _OTA_OPS_CORE_H

#include <stdio.h>

#include "CliUtil.h"
#include "OtaOpsPolicy.h"
#include "OtaUpdate.h"

// The reply is "next=<n>\n<ota status line>"; the status line is bounded by
// CLI_REPLY_MAX and "next=-1\n" is 8 bytes, so this leaves room for the NUL.
#define OTA_OPS_REPLY_MAX (CLI_REPLY_MAX + 16)

namespace OtaOpsCore {

// One OP_ASK frame (magic + op + CRC, no body). The CRC covers magic and op.
inline size_t buildAskFrame(uint8_t out[5]) {
  out[0] = OTA_MAGIC0;
  out[1] = OTA_MAGIC1;
  out[2] = OTA_OP_ASK;
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < 3; i++) {
    crc ^= (uint16_t)out[i] << 8;
    for (int b = 0; b < 8; b++) {
      crc = (crc & 0x8000) != 0 ? (uint16_t)((crc << 1) ^ 0x1021)
                                : (uint16_t)(crc << 1);
    }
  }
  out[3] = (uint8_t)(crc & 0xFF);
  out[4] = (uint8_t)((crc >> 8) & 0xFF);
  return 5;
}

// Process a decoded batch of length-prefixed OTA frames. On success writes
// "next=<n>\n<ota status>" into reply and returns true. On a framing or
// frame-count error writes the user-facing error and returns false so the
// transport adapter can report a 4xx or error reply.
inline bool processBatch(OtaUpdate* ota, const uint8_t* batch, size_t batch_len,
                         char* reply, size_t reply_cap,
                         void (*service)() = nullptr) {
  if (reply == nullptr || reply_cap == 0) return false;
  reply[0] = 0;
  if (ota == nullptr || batch == nullptr || batch_len == 0) {
    snprintf(reply, reply_cap, "Err - no frames in window");
    return false;
  }
  size_t off = 0;
  size_t count = 0;
  uint8_t report[OTA_REPORT_MAX];
  while (off < batch_len) {
    size_t frame_off = 0;
    size_t frame_len = 0;
    size_t next = 0;
    if (!OtaOpsPolicy::nextFrame(batch, batch_len, off, &frame_off,
                                 &frame_len, &next)) {
      snprintf(reply, reply_cap, "Err - bad ops framing");
      return false;
    }
    if (count >= OtaOpsPolicy::kMaxFramesPerBatch) {
      snprintf(reply, reply_cap, "Err - too many frames in one window");
      return false;
    }
    // No report is returned for stream ops. The ask after the batch reads
    // the session watermark in one place.
    (void)ota->onFrame(batch + frame_off, frame_len, report, sizeof(report));
    off = next;
    count++;
    if (service != nullptr) service();
  }
  // One ask after the batch yields next_expected for the app's window
  // repair. An idle or ready node answers nothing, so state stays the
  // authority and next only mirrors the report when one exists.
  int next_expected = -1;
  uint8_t ask[5];
  buildAskFrame(ask);
  if (service != nullptr) service();
  size_t rlen = ota->onFrame(ask, sizeof(ask), report, sizeof(report));
  if (rlen != 0) {
    next_expected = OtaOpsPolicy::nextExpectedFromReport(report, rlen);
  }
  char status[CLI_REPLY_MAX];
  ota->formatStatus(status, sizeof(status));
  // next= line first so a fixed reader finds it without parsing state.
  // The status line follows for callers that already parse ota status.
  snprintf(reply, reply_cap, "next=%d\n%s", next_expected, status);
  return true;
}

// True for the read-only ops a transport may expose through the raw query
// path. Staging ops must keep going through the request/ask batch path.
inline bool isQueryOp(uint8_t op) {
  return op == OTA_OP_INFO || op == OTA_OP_STATUS || op == OTA_OP_PING ||
         op == OTA_OP_BLOCK_HASH || op == OTA_OP_BLOCK_FIND ||
         op == OTA_OP_STAGED_HASH;
}

// Process one raw read-only query frame and return the raw report frame bytes
// in `report`. Returns 0 when the frame is malformed, the op is not a query op
// or the engine has no report for it.
inline size_t processQuery(OtaUpdate* ota, const uint8_t* frame,
                           size_t frame_len, uint8_t* report,
                           size_t report_cap) {
  if (ota == nullptr || frame == nullptr || frame_len < 5 ||
      report == nullptr || report_cap == 0) {
    return 0;
  }
  if (frame[0] != OTA_MAGIC0 || frame[1] != OTA_MAGIC1) return 0;
  if (!isQueryOp(frame[2])) return 0;
  return ota->onFrame(frame, frame_len, report, report_cap);
}

}  // namespace OtaOpsCore

#endif  // _OTA_OPS_CORE_H
