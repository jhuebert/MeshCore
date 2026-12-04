// NrfOtaLayout.h - shared nRF52 OTA flash layout and status page record.
//
// This header is the single home for the fork's nRF52 OTA addresses and the
// append journal record format. It is included by the app (OtaUpdate.cpp via
// NrfSlotIo) and by the Stage0 loader, which boots before Arduino and before
// the SoftDevice, so nothing here may pull in Arduino headers. Keep it to
// stdint, stddef and one CRC helper.
//
// Two nRF52 layouts share this journal format. All nRF52 repeaters are
// nRF52840, 1 MB internal flash:
//
// Dual slot (no external flash boards, stripped builds):
//   0x00000 SoftDevice S140 to 0x26000 (v6) or 0x27000 (v7)
//   Stage0  1 page at SD end, never written by the app
//   0x28000 status page (append journal, this file)
//   0x29000 Slot A, 98 pages to 0x8B000, running app, linked here
//   0x8B000 Slot B, 98 pages to 0xED000, staging, written as an op stream
//   0xED000 InternalFS 28 KB, bootloader above
//   Stage0 swaps Slot A and Slot B page by page (same link address, so
//   OP_COPY stays byte exact), journals each page, then jumps to Slot A.
//
// QSPI single slot (boards with external flash, full builds):
//   App one page after Stage0 at the SoftDevice end (0x27000 or 0x28000) to
//   0xEC000, linked there
//   0xEC000 status page, 0xED000 InternalFS as above
//   QSPI staged image at offset 0, backup of the running image at 1 MB.
//   The app stages into QSPI, appends a copy job, and resets. Stage0 backs
//   up the running internal image to the QSPI backup area, copies the staged
//   image inward, journals each page, then jumps to the app entry.
//
// Both tracks journal the same record types. A fresh image gets 3 trial
// boots without a confirm before Stage0 restores the backup or swaps back.
// The app confirms with the health probe once the radio answers and the
// running SHA matches the job. The app never writes Stage0.

#ifndef _NRF_OTA_LAYOUT_H
#define _NRF_OTA_LAYOUT_H

#include <stddef.h>
#include <stdint.h>

namespace nrf_ota {

constexpr uint32_t kStatusAddr = 0x28000;
constexpr uint32_t kSlotA = 0x29000;
constexpr uint32_t kSlotB = 0x8B000;
constexpr uint32_t kSlotsEnd = 0xED000;
constexpr uint32_t kPageSize = 4096;
constexpr uint32_t kSlotPages = 98;
constexpr uint32_t kSlotSize = kSlotPages * kPageSize;
constexpr uint32_t kAppCapPages = 96;
constexpr uint32_t kAppCapSize = kAppCapPages * kPageSize;
// Dual slot swap uses one spare page beyond the app cap as a crash-safe
// backup for the in-flight page. The app cap is 96 pages inside a 98 page
// slot, so page 96 of Slot B is never image data.
constexpr uint32_t kDualBackupAddr = kSlotB + kAppCapPages * kPageSize;
// QSPI single slot track. The internal app base is the linker ORIGIN
// (0x27000 for S140 v6 or 0x28000 for v7), one page after Stage0,
// exported as __app_base so the running length is the same on both
// SoftDevice versions. kQspiMaxSize is the staged region size
// in external flash; the usable staged size is the internal slot
// (kQspiStatusAddr minus __app_base), which is smaller, so slotSize()
// reports the internal slot and Stage0 never copies past the status page.
// QSPI needs 2 MB of external flash (staged at 0 plus backup at 1 MB).
// Boards with 1 MB flash (IS25LP080D) use dual slot instead.
constexpr uint32_t kQspiStatusAddr = 0xEC000;
constexpr uint32_t kQspiStagedOff = 0;
constexpr uint32_t kQspiBackupOff = 1048576;
constexpr uint32_t kQspiMaxSize = 1048576;

// CRC-16/CCITT-FALSE: poly 0x1021, init 0xFFFF. Same polynomial as the OTA wire
// CRC in PersistUtil.h, duplicated here so Stage0 needs no Arduino header.
inline uint16_t crc16Ccitt(const uint8_t* data, size_t len) {
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < len; i++) {
    crc ^= (uint16_t)data[i] << 8;
    for (uint8_t b = 0; b < 8; b++) {
      crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
    }
  }
  return crc;
}

inline uint16_t le16(const uint8_t* p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

inline uint32_t le32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

inline void putLe16(uint8_t* p, uint16_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
}

inline void putLe32(uint8_t* p, uint32_t v) {
  for (int k = 0; k < 4; k++) p[k] = (uint8_t)(v >> (8 * k));
}

// Status journal record types. Erased flash reads as 0xFF in the type byte,
// so an erased tail is free space and a torn write fails CRC and is ignored.
constexpr uint8_t kRecJob = 1;      // swap pending, full record
constexpr uint8_t kRecProgress = 2;  // swap resume point, compact record
constexpr uint8_t kRecSwapped = 3;  // swap complete, trial 0, full record
constexpr uint8_t kRecTrial = 4;    // trial incremented, full record
constexpr uint8_t kRecConfirm = 5;  // running image confirmed, full record

constexpr uint8_t kMagic0 = 0x4E;  // 'N'
constexpr uint8_t kMagic1 = 0x4F;  // 'O'
constexpr uint8_t kVersion = 1;

// Full record: 86 bytes on the wire. Field offsets are frozen for Stage0
// compatibility: only a new record type, never a moved field.
constexpr size_t kFullLen = 86;
constexpr size_t kFullMagicOff = 0;
constexpr size_t kFullTypeOff = 2;
constexpr size_t kFullVerOff = 3;
constexpr size_t kFullSeqOff = 4;
constexpr size_t kFullProgressOff = 6;
constexpr size_t kFullTrialOff = 8;
constexpr size_t kFullDirOff = 10;  // 0 = to staged (trial), 1 = to previous (confirm)
constexpr size_t kFullPadOff = 11;
constexpr size_t kFullSizeNewOff = 12;
constexpr size_t kFullSizeOldOff = 16;
constexpr size_t kFullShaNewOff = 20;
constexpr size_t kFullShaOldOff = 52;
constexpr size_t kFullCrcOff = 84;

// Compact progress record: 16 bytes on the wire.
constexpr size_t kProgressLen = 16;
constexpr size_t kProgressMagicOff = 0;
constexpr size_t kProgressTypeOff = 2;
constexpr size_t kProgressVerOff = 3;
constexpr size_t kProgressSeqOff = 4;
constexpr size_t kProgressPagesOff = 6;
constexpr size_t kProgressCrcOff = 14;

constexpr uint32_t kMaxTrialBoots = 3;

inline bool sealFull(uint8_t* rec) {
  uint16_t crc = crc16Ccitt(rec, kFullCrcOff);
  putLe16(rec + kFullCrcOff, crc);
  return true;
}

inline bool verifyFull(const uint8_t* rec) {
  if (rec[kFullMagicOff] != kMagic0 || rec[kFullMagicOff + 1] != kMagic1) return false;
  if (rec[kFullVerOff] != kVersion) return false;
  return crc16Ccitt(rec, kFullCrcOff) == le16(rec + kFullCrcOff);
}

inline bool sealProgress(uint8_t* rec) {
  uint16_t crc = crc16Ccitt(rec, kProgressCrcOff);
  putLe16(rec + kProgressCrcOff, crc);
  return true;
}

inline bool verifyProgress(const uint8_t* rec) {
  if (rec[kProgressMagicOff] != kMagic0 || rec[kProgressMagicOff + 1] != kMagic1) return false;
  if (rec[kProgressVerOff] != kVersion) return false;
  return crc16Ccitt(rec, kProgressCrcOff) == le16(rec + kProgressCrcOff);
}

}  // namespace nrf_ota

#endif  // _NRF_OTA_LAYOUT_H
