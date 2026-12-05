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
//   0x28000 primary journal page
//   0x29000 Slot A, 98 pages to 0x8B000, running app, linked here
//   0x8B000 Slot B, 96 image pages, then swap scratch at 0xEB000
//   0xEC000 secondary journal page
//   0xED000 InternalFS 28 KB, bootloader above
//   Stage0 swaps Slot A and Slot B page by page (same link address, so
//   OP_COPY stays byte exact), journals each page, then jumps to Slot A.
//
// QSPI single slot (boards with external flash, full builds):
//   App one page after Stage0 at the SoftDevice end (0x27000 or 0x28000),
//   ending at 0xEB000 and linked there
//   0xEB000 secondary journal page, 0xEC000 primary, 0xED000 InternalFS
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
#include <string.h>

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
constexpr uint32_t kDualStatusSpareAddr = kDualBackupAddr + kPageSize;
// QSPI single slot track. The internal app base is the linker ORIGIN
// (0x27000 for S140 v6 or 0x28000 for v7), one page after Stage0,
// exported as __app_base so the running length is the same on both
// SoftDevice versions. kQspiMaxSize is the staged region size
// in external flash; the usable staged size is the internal slot
// (kQspiStatusSpareAddr minus __app_base), which is smaller, so slotSize()
// reports the internal slot and Stage0 never copies past the spare page.
// QSPI needs 2 MB of external flash (staged at 0 plus backup at 1 MB).
// Boards with 1 MB flash (IS25LP080D) use dual slot instead.
constexpr uint32_t kQspiStatusAddr = 0xEC000;
constexpr uint32_t kQspiStatusSpareAddr = kQspiStatusAddr - kPageSize;
static_assert(kDualStatusSpareAddr + kPageSize == kSlotsEnd, "dual journal must fit");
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

// Hardware watchdog (WDT at 0x40010000). Stage0 starts it for a copy job and
// for the trial boot that follows, and the app feeds it from loop(). It pauses
// while the CPU sleeps, so event-driven sleep cannot trip it, and catches a
// spinning hang. A soft reset leaves it running; a power-on, brownout, pin or
// watchdog reset clears it.
constexpr uint32_t kWdtBase = 0x40010000;
constexpr uint32_t kWdtTimeoutS = 60;
inline volatile uint32_t& wdtReg(uint32_t off) { return *(volatile uint32_t*)(kWdtBase + off); }
inline bool wdtRunning() { return (wdtReg(0x400) & 1u) != 0; }
inline void wdtStart() {
  if (wdtRunning()) return;
  wdtReg(0x50C) = 0;                          // CONFIG: pause in sleep and debug halt
  wdtReg(0x504) = kWdtTimeoutS * 32768u - 1;  // CRV, 32.768 kHz ticks
  wdtReg(0x508) = 1;                          // RREN: RR[0]
  wdtReg(0x000) = 1;                          // TASKS_START
}
inline void wdtFeed() {
  if (wdtRunning()) wdtReg(0x600) = 0x6E524635u;
}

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

struct JournalTail {
  bool empty = true;
  uint8_t last_type = 0;
  uint8_t last_full_type = 0;
  uint16_t last_seq = 0;
  uint16_t free_off = 0;
  uint16_t progress = 0;
  uint16_t trial = 0;
  uint8_t dir = 0;
  uint32_t size_new = 0;
  uint32_t size_old = 0;
  uint8_t sha_new[32] = {};
  uint8_t sha_old[32] = {};
};

inline uint16_t nextSeq(uint16_t seq) {
  return seq == UINT16_MAX ? 1 : (uint16_t)(seq + 1);
}

inline bool erased(const uint8_t* bytes, size_t len) {
  for (size_t i = 0; i < len; ++i) {
    if (bytes[i] != 0xFF) return false;
  }
  return true;
}

inline void scanJournalPage(const uint8_t* page, JournalTail& tail) {
  tail = JournalTail();
  size_t off = 0;
  while (off + kProgressLen <= kPageSize) {
    const uint8_t* rec = page + off;
    const uint8_t type = rec[kFullTypeOff];
    const bool progress = type == kRecProgress;
    const size_t len = progress ? kProgressLen : kFullLen;
    if (off + len > kPageSize) break;
    if (progress) {
      if (tail.last_full_type != kRecJob || !verifyProgress(rec)) break;
    } else if ((type != kRecJob && type != kRecSwapped && type != kRecTrial &&
                type != kRecConfirm) || !verifyFull(rec)) {
      break;
    }
    const uint16_t seq = le16(rec + kFullSeqOff);
    if (seq == 0 || (!tail.empty && seq != nextSeq(tail.last_seq))) break;
    tail.empty = false;
    tail.last_type = type;
    tail.last_seq = seq;
    tail.progress = le16(rec + kFullProgressOff);
    if (!progress) {
      tail.last_full_type = type;
      tail.trial = le16(rec + kFullTrialOff);
      tail.dir = rec[kFullDirOff];
      tail.size_new = le32(rec + kFullSizeNewOff);
      tail.size_old = le32(rec + kFullSizeOldOff);
      memcpy(tail.sha_new, rec + kFullShaNewOff, 32);
      memcpy(tail.sha_old, rec + kFullShaOldOff, 32);
    }
    off += len;
  }
  tail.free_off = off;
}

// Flash adapters expose two memory-mapped pages and page-relative erase/write.
// Never erase the page holding the newest valid record. A rollover starts the
// other page with a complete record, so either page alone can recover the job.
template <typename Flash>
class Journal {
 public:
  explicit Journal(Flash flash) : flash(flash) {}

  unsigned scan(JournalTail& tail) const {
    scanJournalPage(flash.page(0), tail);
    JournalTail other;
    scanJournalPage(flash.page(1), other);
    // Live pages are at most one page of records apart, including at wrap.
    const uint16_t distance = (uint16_t)(other.last_seq - tail.last_seq);
    if (!other.empty && (tail.empty || (distance != 0 && distance < 0x8000u))) {
      tail = other;
      return 1;
    }
    return 0;
  }

  bool appendFull(uint8_t type, uint16_t progress, uint16_t trial, uint8_t dir,
                  uint32_t size_new, uint32_t size_old, const uint8_t* sha_new,
                  const uint8_t* sha_old, bool rotate = false) {
    JournalTail tail;
    const unsigned active = scan(tail);
    return writeFull(active, tail, type, progress, trial, dir, size_new, size_old,
                     sha_new, sha_old, rotate);
  }

  bool appendProgress(uint16_t progress) {
    JournalTail tail;
    const unsigned active = scan(tail);
    if (tail.last_full_type != kRecJob) return false;
    if (!space(active, tail.free_off, kProgressLen)) {
      return writeFull(active, tail, kRecJob, progress, tail.trial, tail.dir,
                       tail.size_new, tail.size_old, tail.sha_new, tail.sha_old, true);
    }
    uint8_t rec[kProgressLen] = {kMagic0, kMagic1, kRecProgress, kVersion};
    putLe16(rec + kProgressSeqOff, nextSeq(tail.last_seq));
    putLe16(rec + kProgressPagesOff, progress);
    sealProgress(rec);
    return write(active, tail.free_off, rec, sizeof(rec));
  }

 private:
  Flash flash;

  bool space(unsigned page, size_t off, size_t len) const {
    return off + len <= kPageSize && erased(flash.page(page) + off, len);
  }

  bool write(unsigned page, size_t off, const uint8_t* rec, size_t len) {
    return flash.write(page, off, rec, len) && memcmp(flash.page(page) + off, rec, len) == 0;
  }

  bool writeFull(unsigned page, const JournalTail& tail, uint8_t type, uint16_t progress,
                 uint16_t trial, uint8_t dir, uint32_t size_new, uint32_t size_old,
                 const uint8_t* sha_new, const uint8_t* sha_old, bool rotate) {
    size_t off = tail.free_off;
    if (rotate || !space(page, off, kFullLen)) {
      if (!tail.empty) page ^= 1u;
      // The app flash cache can erase the page it writes. Its full records
      // always take this path, even when there is space on the current page.
      if (!flash.erase(page) || !erased(flash.page(page), kPageSize)) return false;
      off = 0;
    }
    uint8_t rec[kFullLen] = {kMagic0, kMagic1, type, kVersion};
    putLe16(rec + kFullSeqOff, nextSeq(tail.last_seq));
    putLe16(rec + kFullProgressOff, progress);
    putLe16(rec + kFullTrialOff, trial);
    rec[kFullDirOff] = dir;
    putLe32(rec + kFullSizeNewOff, size_new);
    putLe32(rec + kFullSizeOldOff, size_old);
    memcpy(rec + kFullShaNewOff, sha_new, 32);
    memcpy(rec + kFullShaOldOff, sha_old, 32);
    sealFull(rec);
    return write(page, off, rec, sizeof(rec));
  }
};

}  // namespace nrf_ota

#endif  // _NRF_OTA_LAYOUT_H
