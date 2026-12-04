// stage0.cpp — nRF52 OTA Stage0 loader. Bare metal, no Arduino, no SoftDevice.
// Runs at the SoftDevice end (first reset after the MBR). For dual slot builds
// it swaps Slot A and Slot B page by page. For QSPI builds it backs up the
// running internal image to the QSPI backup area and copies the staged QSPI
// image inward. Both tracks journal through NrfOtaLayout.h records and jump
// to the app entry at __app_base with its stack and vector address. A fresh
// image gets 3 trial boots without a confirm before the loader restores the
// backup or swaps back. Bench validation is pending; keep the copy in
// 4 KB page steps so power loss resumes from the journal.
//
// Build: see Makefile in this directory. Two link addresses (0x26000 and
// 0x27000) cover S140 6.1.1 and 7.3.0. QSPI pin defines come from the
// board variant header at build time.

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "../../examples/simple_repeater/NrfOtaLayout.h"

// Freestanding memset and memcpy. Stage0 links with -nostdlib, so the
// libgcc copies are linked explicitly, but provide fallbacks if the driver
// ever drops them.
extern "C" void* memset(void* s, int c, size_t n) {
  uint8_t* p = (uint8_t*)s;
  for (size_t i = 0; i < n; i++) p[i] = (uint8_t)c;
  return s;
}
extern "C" void* memcpy(void* dst, const void* src, size_t n) {
  uint8_t* d = (uint8_t*)dst;
  const uint8_t* s = (const uint8_t*)src;
  for (size_t i = 0; i < n; i++) d[i] = s[i];
  return dst;
}

extern "C" void Reset_Handler();
extern "C" void DefaultHandler();
extern "C" uint8_t __app_base_stage0[];  // address of the QSPI app vector table

// Cortex-M4 vector table at the flash start. The app's own table takes over
// at jump time, so only the stack and Reset entry matter here.
__attribute__((used, section(".isr_vector"))) const uint32_t g_vectorTable[48] = {
    (uint32_t)0x20040000, (uint32_t)Reset_Handler, (uint32_t)DefaultHandler,
    (uint32_t)DefaultHandler, (uint32_t)DefaultHandler, (uint32_t)DefaultHandler,
    (uint32_t)DefaultHandler, (uint32_t)DefaultHandler, (uint32_t)DefaultHandler,
    (uint32_t)DefaultHandler, (uint32_t)DefaultHandler, (uint32_t)DefaultHandler,
    (uint32_t)DefaultHandler, (uint32_t)DefaultHandler, (uint32_t)DefaultHandler,
    (uint32_t)DefaultHandler, (uint32_t)DefaultHandler, (uint32_t)DefaultHandler,
    (uint32_t)DefaultHandler, (uint32_t)DefaultHandler, (uint32_t)DefaultHandler,
    (uint32_t)DefaultHandler, (uint32_t)DefaultHandler, (uint32_t)DefaultHandler,
    (uint32_t)DefaultHandler, (uint32_t)DefaultHandler, (uint32_t)DefaultHandler,
    (uint32_t)DefaultHandler, (uint32_t)DefaultHandler, (uint32_t)DefaultHandler,
    (uint32_t)DefaultHandler, (uint32_t)DefaultHandler, (uint32_t)DefaultHandler,
    (uint32_t)DefaultHandler, (uint32_t)DefaultHandler, (uint32_t)DefaultHandler,
    (uint32_t)DefaultHandler, (uint32_t)DefaultHandler, (uint32_t)DefaultHandler,
    (uint32_t)DefaultHandler, (uint32_t)DefaultHandler, (uint32_t)DefaultHandler,
    (uint32_t)DefaultHandler, (uint32_t)DefaultHandler, (uint32_t)DefaultHandler,
    (uint32_t)DefaultHandler, (uint32_t)DefaultHandler,
};

extern "C" void DefaultHandler() {
  while (1) { }
}

// NVMC registers for nRF52840. Direct mapped writes, polled READY.
constexpr uint32_t kNvMcBase = 0x4001E000;
volatile uint32_t* const kNvConfig = (volatile uint32_t*)(kNvMcBase + 0x504);
volatile uint32_t* const kNvReady = (volatile uint32_t*)(kNvMcBase + 0x400);
volatile uint32_t* const kNvPageErase = (volatile uint32_t*)(kNvMcBase + 0x514);
inline void nvmcWait() {
  while (*kNvReady == 0) { }
}
inline bool nvmcErasePage(uint32_t page_addr) {
  *kNvConfig = 3;
  *kNvPageErase = page_addr;
  nvmcWait();
  return true;
}
inline bool nvmcWrite(uint32_t dst, const uint8_t* src, size_t len) {
  *kNvConfig = 1;
  const uint32_t* w = (const uint32_t*)src;
  size_t words = len / 4;
  for (size_t i = 0; i < words; i++) {
    *(volatile uint32_t*)(dst + i * 4) = w[i];
  }
  size_t rem = len % 4;
  if (rem) {
    uint32_t tail = 0xFFFFFFFFu;
    memcpy(&tail, src + words * 4, rem);
    *(volatile uint32_t*)(dst + words * 4) = tail;
  }
  nvmcWait();
  *kNvConfig = 0;
  return true;
}

// Status journal scan, shared with the app through NrfOtaLayout.h.
struct Tail {
  bool empty;
  uint8_t last_type;
  uint16_t last_seq;
  uint32_t free_off;
  uint16_t progress;
  uint16_t trial;
  uint8_t dir;
  uint32_t size_new;
  uint32_t size_old;
  uint8_t sha_new[32];
  uint8_t sha_old[32];
};

static bool scanJournal(uint32_t status_addr, Tail& tail) {
  tail.empty = true;
  tail.last_type = 0;
  tail.last_seq = 0;
  tail.free_off = 0;
  tail.progress = 0;
  tail.trial = 0;
  tail.dir = 0;
  tail.size_new = 0;
  tail.size_old = 0;
  memset(tail.sha_new, 0, 32);
  memset(tail.sha_old, 0, 32);
  const uint8_t* page = (const uint8_t*)status_addr;
  uint32_t off = 0;
  while (off + 4 <= nrf_ota::kPageSize) {
    if (page[off] == 0xFF && page[off + 1] == 0xFF && page[off + 2] == 0xFF &&
        page[off + 3] == 0xFF) {
      break;
    }
    if (page[off] != nrf_ota::kMagic0 || page[off + 1] != nrf_ota::kMagic1) break;
    uint8_t type = page[off + 2];
    size_t len = (type == nrf_ota::kRecProgress) ? nrf_ota::kProgressLen : nrf_ota::kFullLen;
    if (off + len > nrf_ota::kPageSize) break;
    bool ok = (type == nrf_ota::kRecProgress) ? nrf_ota::verifyProgress(page + off)
                                              : nrf_ota::verifyFull(page + off);
    if (!ok) break;
    if (type == nrf_ota::kRecProgress) {
      tail.last_seq = nrf_ota::le16(page + off + nrf_ota::kProgressSeqOff);
      tail.progress = nrf_ota::le16(page + off + nrf_ota::kProgressPagesOff);
    } else if (type == nrf_ota::kRecJob || type == nrf_ota::kRecSwapped ||
               type == nrf_ota::kRecTrial || type == nrf_ota::kRecConfirm) {
      tail.last_seq = nrf_ota::le16(page + off + nrf_ota::kFullSeqOff);
      tail.progress = nrf_ota::le16(page + off + nrf_ota::kFullProgressOff);
      tail.trial = nrf_ota::le16(page + off + nrf_ota::kFullTrialOff);
      tail.dir = page[off + nrf_ota::kFullDirOff];
      tail.size_new = nrf_ota::le32(page + off + nrf_ota::kFullSizeNewOff);
      tail.size_old = nrf_ota::le32(page + off + nrf_ota::kFullSizeOldOff);
      memcpy(tail.sha_new, page + off + nrf_ota::kFullShaNewOff, 32);
      memcpy(tail.sha_old, page + off + nrf_ota::kFullShaOldOff, 32);
    } else {
      break;
    }
    tail.empty = false;
    tail.last_type = type;
    off += (uint32_t)len;
  }
  tail.free_off = off;
  return true;
}

static bool appendFull(uint32_t status_addr, uint8_t type, uint16_t progress,
                       uint16_t trial, uint8_t dir, uint32_t size_new,
                       uint32_t size_old, const uint8_t sha_new[32],
                       const uint8_t sha_old[32]) {
  Tail tail;
  if (!scanJournal(status_addr, tail)) return false;
  uint16_t seq = tail.empty ? 1 : (uint16_t)(tail.last_seq + 1);
  if (seq == 0) seq = 1;
  if (tail.free_off + nrf_ota::kFullLen > nrf_ota::kPageSize) {
    if (!nvmcErasePage(status_addr)) return false;
    tail.free_off = 0;
    seq = 1;
  }
  uint8_t rec[nrf_ota::kFullLen];
  memset(rec, 0, sizeof(rec));
  rec[0] = nrf_ota::kMagic0;
  rec[1] = nrf_ota::kMagic1;
  rec[2] = type;
  rec[3] = nrf_ota::kVersion;
  nrf_ota::putLe16(rec + nrf_ota::kFullSeqOff, seq);
  nrf_ota::putLe16(rec + nrf_ota::kFullProgressOff, progress);
  nrf_ota::putLe16(rec + nrf_ota::kFullTrialOff, trial);
  rec[nrf_ota::kFullDirOff] = dir;
  rec[nrf_ota::kFullPadOff] = 0;
  nrf_ota::putLe32(rec + nrf_ota::kFullSizeNewOff, size_new);
  nrf_ota::putLe32(rec + nrf_ota::kFullSizeOldOff, size_old);
  memcpy(rec + nrf_ota::kFullShaNewOff, sha_new, 32);
  memcpy(rec + nrf_ota::kFullShaOldOff, sha_old, 32);
  nrf_ota::sealFull(rec);
  uint32_t addr = status_addr + tail.free_off;
  // Status page is 0xFF erased. Flash programs 1 to 0 only, so direct NVMC
  // writes without a preceding erase of the whole page would fail on rewrite.
  // The erase above covers the full page case; the append case below relies on
  // erased space after the last record being 0xFF.
  if (!nvmcWrite(addr, rec, nrf_ota::kFullLen)) return false;
  return nrf_ota::verifyFull((const uint8_t*)addr);
}

static bool appendProgress(uint32_t status_addr, uint16_t pages) {
  Tail tail;
  if (!scanJournal(status_addr, tail)) return false;
  uint16_t seq = tail.empty ? 1 : (uint16_t)(tail.last_seq + 1);
  if (seq == 0) seq = 1;
  if (tail.free_off + nrf_ota::kProgressLen > nrf_ota::kPageSize) {
    if (!nvmcErasePage(status_addr)) return false;
    tail.free_off = 0;
    seq = 1;
  }
  uint8_t rec[nrf_ota::kProgressLen];
  memset(rec, 0, sizeof(rec));
  rec[0] = nrf_ota::kMagic0;
  rec[1] = nrf_ota::kMagic1;
  rec[2] = nrf_ota::kRecProgress;
  rec[3] = nrf_ota::kVersion;
  nrf_ota::putLe16(rec + nrf_ota::kProgressSeqOff, seq);
  nrf_ota::putLe16(rec + nrf_ota::kProgressPagesOff, pages);
  nrf_ota::sealProgress(rec);
  uint32_t addr = status_addr + tail.free_off;
  if (!nvmcWrite(addr, rec, nrf_ota::kProgressLen)) return false;
  const uint8_t* back = (const uint8_t*)addr;
  return nrf_ota::verifyProgress(back);
}

#if defined(STAGE0_QSPI)

// Minimal QSPI in SPI mode bit bang. Slower than quad, but small enough for
// the 4 KB page, needs no nrfx dependency, and holds the copy to seconds
// for a 500 KB image. Pins come from the board variant at build time.
#ifndef PIN_QSPI_SCK
#define PIN_QSPI_SCK 21
#endif
#ifndef PIN_QSPI_CS
#define PIN_QSPI_CS 22
#endif
#ifndef PIN_QSPI_IO0
#define PIN_QSPI_IO0 23
#endif
#ifndef PIN_QSPI_IO1
#define PIN_QSPI_IO1 24
#endif

constexpr uint32_t kGpioOutSet = 0x50000000;
constexpr uint32_t kGpioOutClr = 0x50000004;
constexpr uint32_t kGpioDirSet = 0x50000008;
constexpr uint32_t kGpioIn = 0x50000010;

inline void pinOut(uint32_t pin, bool high) {
  if (high) {
    *(volatile uint32_t*)(kGpioOutSet + (pin / 32) * 4) = (1u << (pin % 32));
  } else {
    *(volatile uint32_t*)(kGpioOutClr + (pin / 32) * 4) = (1u << (pin % 32));
  }
}
inline void pinDir(uint32_t pin, bool out) {
  if (out) {
    *(volatile uint32_t*)(kGpioDirSet + (pin / 32) * 4) = (1u << (pin % 32));
  } else {
    *(volatile uint32_t*)(kGpioDirSet + (pin / 32) * 4) = 0;
  }
}
inline bool pinIn(uint32_t pin) {
  return (*(volatile uint32_t*)(kGpioIn + (pin / 32) * 4) >> (pin % 32)) & 1u;
}

static void spiInit() {
  pinDir(PIN_QSPI_SCK, true);
  pinDir(PIN_QSPI_CS, true);
  pinDir(PIN_QSPI_IO0, true);
  pinDir(PIN_QSPI_IO1, false);
  pinOut(PIN_QSPI_SCK, false);
  pinOut(PIN_QSPI_CS, true);
  pinOut(PIN_QSPI_IO0, false);
}

static uint8_t spiTransfer(uint8_t b) {
  uint8_t out = 0;
  for (int i = 0; i < 8; i++) {
    pinOut(PIN_QSPI_IO0, (b >> (7 - i)) & 1u);
    pinOut(PIN_QSPI_SCK, true);
    out = (uint8_t)((out << 1) | (pinIn(PIN_QSPI_IO1) ? 1 : 0));
    pinOut(PIN_QSPI_SCK, false);
  }
  return out;
}

static void spiCmd(uint8_t cmd) {
  pinOut(PIN_QSPI_CS, false);
  spiTransfer(cmd);
  pinOut(PIN_QSPI_CS, true);
}

static void qspiEraseSector(uint32_t addr) {
  spiCmd(0x06);
  pinOut(PIN_QSPI_CS, false);
  spiTransfer(0x20);
  spiTransfer((addr >> 16) & 0xFF);
  spiTransfer((addr >> 8) & 0xFF);
  spiTransfer(addr & 0xFF);
  pinOut(PIN_QSPI_CS, true);
  for (volatile int i = 0; i < 5000; i++) { }
}

static void qspiRead(uint32_t addr, uint8_t* buf, size_t len) {
  spiCmd(0x06);
  pinOut(PIN_QSPI_CS, false);
  spiTransfer(0x03);
  spiTransfer((addr >> 16) & 0xFF);
  spiTransfer((addr >> 8) & 0xFF);
  spiTransfer(addr & 0xFF);
  for (size_t i = 0; i < len; i++) buf[i] = spiTransfer(0xFF);
  pinOut(PIN_QSPI_CS, true);
}

static void qspiProgram(uint32_t addr, const uint8_t* buf, size_t len) {
  spiCmd(0x06);
  pinOut(PIN_QSPI_CS, false);
  spiTransfer(0x02);
  spiTransfer((addr >> 16) & 0xFF);
  spiTransfer((addr >> 8) & 0xFF);
  spiTransfer(addr & 0xFF);
  for (size_t i = 0; i < len; i++) spiTransfer(buf[i]);
  pinOut(PIN_QSPI_CS, true);
  for (volatile int i = 0; i < 2000; i++) { }
}

static bool copyQspiToInternal(uint32_t qspi_off, uint32_t internal_addr, uint32_t size) {
  uint8_t buf[256];
  for (uint32_t off = 0; off < size; off += nrf_ota::kPageSize) {
    uint32_t page = nrf_ota::kPageSize;
    if (off + page > size) page = size - off;
    uint32_t internal_page = (internal_addr + off) & ~0xFFFu;
    if (!nvmcErasePage(internal_page)) return false;
    for (uint32_t done = 0; done < page; done += 256) {
      size_t n = page - done < 256 ? page - done : 256;
      qspiRead(qspi_off + off + done, buf, n);
      if (!nvmcWrite(internal_addr + off + done, buf, n)) return false;
    }
  }
  return true;
}

static bool copyInternalToQspi(uint32_t internal_addr, uint32_t qspi_off, uint32_t size) {
  uint8_t buf[256];
  for (uint32_t off = 0; off < size; off += nrf_ota::kPageSize) {
    qspiEraseSector(qspi_off + off);
    uint32_t page = nrf_ota::kPageSize;
    if (off + page > size) page = size - off;
    for (uint32_t done = 0; done < page; done += 256) {
      size_t n = page - done < 256 ? page - done : 256;
      memcpy(buf, (const void*)(internal_addr + off + done), n);
      qspiProgram(qspi_off + off + done, buf, n);
    }
  }
  return true;
}

#endif  // STAGE0_QSPI

// Jump to the app entry with its stack and vector base. The app base is fixed
// per track (Slot A for dual, linker ORIGIN for QSPI) and exported as
// __app_base from the app linker. Stage0 is linked at the SoftDevice end, so
// this value is a build-time constant passed in.
extern "C" void Stage0Jump(uint32_t app_base) {
  uint32_t* vt = (uint32_t*)app_base;
  uint32_t sp = vt[0];
  uint32_t pc = vt[1];
  __asm__ volatile("msr msp, %0\n\tbx %1\n\t" ::"r"(sp), "r"(pc));
  __builtin_unreachable();
}

extern "C" void Reset_Handler() {
  const uint32_t kStatusAddr =
#if defined(STAGE0_QSPI)
      nrf_ota::kQspiStatusAddr;
#else
      nrf_ota::kStatusAddr;
#endif
  const uint32_t kAppBase =
#if defined(STAGE0_QSPI)
      (uint32_t)__app_base_stage0;
#else
      nrf_ota::kSlotA;
#endif
  Tail tail;
  if (!scanJournal(kStatusAddr, tail) || tail.empty) {
    Stage0Jump(kAppBase);
    return;
  }
  if (tail.last_type == nrf_ota::kRecJob) {
    // Copy or swap now, then jump to the fresh image in trial.
#if defined(STAGE0_QSPI)
    spiInit();
    if (tail.dir == 0) {
      // Back up the running image, then copy the staged image inward.
      if (!appendProgress(kStatusAddr, 0)) { Stage0Jump(kAppBase); return; }
      if (!copyInternalToQspi(kAppBase, nrf_ota::kQspiBackupOff, tail.size_old)) {
        Stage0Jump(kAppBase);
        return;
      }
      appendProgress(kStatusAddr, 1);
      if (!copyQspiToInternal(nrf_ota::kQspiStagedOff, kAppBase, tail.size_new)) {
        Stage0Jump(kAppBase);
        return;
      }
      appendProgress(kStatusAddr, 2);
      appendFull(kStatusAddr, nrf_ota::kRecSwapped, 2, 0, 0, tail.size_new, tail.size_old,
                 tail.sha_new, tail.sha_old);
    } else {
      // Revert: the backup in QSPI holds the previous image.
      appendProgress(kStatusAddr, 0);
      if (!copyQspiToInternal(nrf_ota::kQspiBackupOff, kAppBase, tail.size_new)) {
        Stage0Jump(kAppBase);
        return;
      }
      appendProgress(kStatusAddr, 1);
      appendFull(kStatusAddr, nrf_ota::kRecConfirm, 1, 0, 0, tail.size_new, tail.size_old,
                 tail.sha_new, tail.sha_old);
    }
    Stage0Jump(kAppBase);
    return;
#else
    // Dual slot page swap with two 4 KB RAM buffers. The buffers live in app
    // RAM that is unused before the app boots, so no backup is needed for the
    // swap itself. Progress is journalled every 8 pages.
    uint8_t* buf_a = (uint8_t*)0x20006000;
    uint8_t* buf_b = (uint8_t*)0x20007000;
    uint16_t progress = tail.progress;
    for (uint16_t i = progress; i < nrf_ota::kSlotPages; i++) {
      uint32_t a = nrf_ota::kSlotA + (uint32_t)i * nrf_ota::kPageSize;
      uint32_t b = nrf_ota::kSlotB + (uint32_t)i * nrf_ota::kPageSize;
      memcpy(buf_a, (const void*)a, nrf_ota::kPageSize);
      memcpy(buf_b, (const void*)b, nrf_ota::kPageSize);
      if (!nvmcErasePage(a)) { Stage0Jump(nrf_ota::kSlotA); return; }
      if (!nvmcWrite(a, buf_b, nrf_ota::kPageSize)) { Stage0Jump(nrf_ota::kSlotA); return; }
      if (!nvmcErasePage(b)) { Stage0Jump(nrf_ota::kSlotA); return; }
      if (!nvmcWrite(b, buf_a, nrf_ota::kPageSize)) { Stage0Jump(nrf_ota::kSlotA); return; }
      if ((i % 8) == 7) appendProgress(kStatusAddr, (uint16_t)(i + 1));
    }
    appendFull(kStatusAddr, nrf_ota::kRecSwapped, nrf_ota::kSlotPages, tail.trial, 0,
               tail.size_new, tail.size_old, tail.sha_new, tail.sha_old);
    Stage0Jump(nrf_ota::kSlotA);
    return;
#endif
  }
  if (tail.last_type == nrf_ota::kRecSwapped || tail.last_type == nrf_ota::kRecTrial) {
    uint16_t trial = (uint16_t)(tail.trial + 1);
    if (trial >= nrf_ota::kMaxTrialBoots) {
#if defined(STAGE0_QSPI)
      // Automatic revert from the backup.
      spiInit();
      appendFull(kStatusAddr, nrf_ota::kRecJob, 0, 0, 1, tail.size_old, tail.size_new,
                 tail.sha_old, tail.sha_new);
      copyQspiToInternal(nrf_ota::kQspiBackupOff, kAppBase, tail.size_old);
      appendFull(kStatusAddr, nrf_ota::kRecConfirm, 0, 0, 0, tail.size_old, tail.size_new,
                 tail.sha_old, tail.sha_new);
#else
      appendFull(kStatusAddr, nrf_ota::kRecJob, 0, 0, 1, tail.size_old, tail.size_new,
                 tail.sha_old, tail.sha_new);
#endif
    } else {
      appendFull(kStatusAddr, nrf_ota::kRecTrial, tail.progress, trial, 0, tail.size_new,
                 tail.size_old, tail.sha_new, tail.sha_old);
    }
    Stage0Jump(kAppBase);
    return;
  }
  Stage0Jump(kAppBase);
}
