// stage0.cpp - nRF52 OTA Stage0 loader. Bare metal, no Arduino, no SoftDevice.
// Runs at the SoftDevice end (first reset after the MBR). For dual slot builds
// it swaps Slot A and Slot B page by page through a spare backup page. For QSPI
// builds it backs up the running internal image to the QSPI backup area and
// copies the staged QSPI image inward. Both tracks journal through
// NrfOtaLayout.h records and jump to the app entry at __app_base with its stack
// and vector address. A fresh image gets 3 trial boots without a confirm
// before the loader restores the backup or swaps back. Bench validation is
// pending; keep the copy in 4 KB page steps so power loss resumes from the
// journal. Any copy or swap error halts here instead of jumping to a known
// partial image, which needs a USB DFU to recover.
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
extern "C" int memcmp(const void* a, const void* b, size_t n) {
  const uint8_t* x = (const uint8_t*)a;
  const uint8_t* y = (const uint8_t*)b;
  for (size_t i = 0; i < n; i++) {
    if (x[i] != y[i]) return (int)x[i] - (int)y[i];
  }
  return 0;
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
    (uint32_t)DefaultHandler, (uint32_t)DefaultHandler, (uint32_t)DefaultHandler,
};

extern "C" void DefaultHandler() {
  while (1) { }
}

// Halt instead of jumping to a known partial image. Recovery is a USB DFU.
// If a watchdog is running (started for a job, or left running by a soft
// reset) it resets this halt and the copy is retried; otherwise the node
// stays halted until a power cycle.
[[noreturn]] static void Stage0Halt() {
  __asm__ volatile("cpsid i");
  while (1) { __asm__ volatile("nop"); }
}

// NVMC registers for nRF52840. Direct mapped writes, polled READY.
// Offsets per nrf52.h NRF_NVMC_Type: READY 0x400, CONFIG 0x504,
// ERASEPAGE 0x508. 0x514 is ERASEUICR and must never be used as a page erase.
constexpr uint32_t kNvMcBase = 0x4001E000;
volatile uint32_t* const kNvConfig = (volatile uint32_t*)(kNvMcBase + 0x504);
volatile uint32_t* const kNvReady = (volatile uint32_t*)(kNvMcBase + 0x400);
volatile uint32_t* const kNvPageErase = (volatile uint32_t*)(kNvMcBase + 0x508);
inline void nvmcWait() {
  while (*kNvReady == 0) { }
}
inline bool nvmcErasePage(uint32_t page_addr) {
  *kNvConfig = 2;  // NVMC_CONFIG_WEN_Een; 3 is reserved, not erase.
  __asm__ volatile("dsb sy");
  __asm__ volatile("isb sy");
  *kNvPageErase = page_addr;
  nvmcWait();
  *kNvConfig = 0;
  return true;
}
inline bool nvmcWrite(uint32_t dst, const uint8_t* src, size_t len) {
  *kNvConfig = 1;  // NVMC_CONFIG_WEN_Wen.
  __asm__ volatile("dsb sy");
  __asm__ volatile("isb sy");
  while (len != 0) {
    // Journal records are packed. NVMC still needs aligned word writes;
    // one bits in the unused lanes leave adjacent record bytes unchanged.
    const size_t offset = dst % 4;
    const size_t room = 4 - offset;
    const size_t count = len < room ? len : room;
    uint32_t word = 0xFFFFFFFFu;
    memcpy((uint8_t*)&word + offset, src, count);
    *(volatile uint32_t*)(dst - offset) = word;
    dst += count;
    src += count;
    len -= count;
  }
  nvmcWait();
  *kNvConfig = 0;
  return true;
}

// Adafruit's nRF52840 bootloader stores bank_0 and bank_0_crc in the first
// settings word. A nonzero CRC would cover the seed, and reject the first
// LoRa update on reboot. Clear only those CRC bits so no page erase is needed
// and the bootloader retains the rest of its settings.
static void allowBootloaderImageChanges() {
  constexpr uint32_t kSettingsAddr = 0x000FF000;
  constexpr uint32_t kValidApp = 1;
  const auto* settings = (volatile const uint32_t*)kSettingsAddr;
  const uint32_t current = *settings;
  if ((current & 0xFFFFu) != kValidApp || current == kValidApp) return;
  nvmcWrite(kSettingsAddr, (const uint8_t*)&kValidApp, sizeof(kValidApp));
  if (*settings != kValidApp) Stage0Halt();
}

struct Stage0JournalFlash {
  uint32_t addresses[2];

  const uint8_t* page(unsigned index) const { return (const uint8_t*)addresses[index]; }
  bool erase(unsigned index) { return nvmcErasePage(addresses[index]); }
  bool write(unsigned index, size_t off, const uint8_t* rec, size_t len) {
    return nvmcWrite(addresses[index] + off, rec, len);
  }
};

#if defined(STAGE0_QSPI)

// Minimal QSPI in SPI mode bit bang. Slower than quad, but small enough for
// the 4 KB page, needs no nrfx dependency, and holds the copy to seconds
// for a 500 KB image. Pins come from the board variant at build time,
// passed as PIN_QSPI_* compile defines by the Makefile.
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
#ifndef PIN_QSPI_IO2
#define PIN_QSPI_IO2 0xFFFFFFFFu
#endif
#ifndef PIN_QSPI_IO3
#define PIN_QSPI_IO3 0xFFFFFFFFu
#endif

// GPIO P0 registers per nrf52.h. The 321 word reserved block means the live
// registers start at +0x504. P1 is +0x10000 from P0.
constexpr uint32_t kGpioOutSet = 0x50000508;
constexpr uint32_t kGpioOutClr = 0x5000050C;
constexpr uint32_t kGpioDirSet = 0x50000518;
constexpr uint32_t kGpioIn = 0x50000510;
constexpr uint32_t kGpioPinCnf = 0x50000700;

inline volatile uint32_t& gpioReg(uint32_t reg, uint32_t pin) {
  return *(volatile uint32_t*)(reg + (pin / 32) * 0x10000);
}

inline void pinOut(uint32_t pin, bool high) {
  gpioReg(high ? kGpioOutSet : kGpioOutClr, pin) = 1u << (pin % 32);
}
inline bool pinIn(uint32_t pin) {
  return (gpioReg(kGpioIn, pin) >> (pin % 32)) & 1u;
}

static void spiInit() {
  // Connect the input buffer as well as clearing DIR; reset leaves it disconnected.
  gpioReg(kGpioPinCnf + (PIN_QSPI_IO1 % 32) * 4, PIN_QSPI_IO1) = 0;
  pinOut(PIN_QSPI_SCK, false);
  pinOut(PIN_QSPI_CS, true);
  pinOut(PIN_QSPI_IO0, false);
  gpioReg(kGpioDirSet, PIN_QSPI_SCK) = 1u << (PIN_QSPI_SCK % 32);
  gpioReg(kGpioDirSet, PIN_QSPI_CS) = 1u << (PIN_QSPI_CS % 32);
  gpioReg(kGpioDirSet, PIN_QSPI_IO0) = 1u << (PIN_QSPI_IO0 % 32);
#if PIN_QSPI_IO2 != 0xFFFFFFFFu
  // WP must be high while programming, and HOLD must be high in SPI mode.
  pinOut(PIN_QSPI_IO2, true);
  gpioReg(kGpioDirSet, PIN_QSPI_IO2) = 1u << (PIN_QSPI_IO2 % 32);
#endif
#if PIN_QSPI_IO3 != 0xFFFFFFFFu
  pinOut(PIN_QSPI_IO3, true);
  gpioReg(kGpioDirSet, PIN_QSPI_IO3) = 1u << (PIN_QSPI_IO3 % 32);
#endif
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

// Read status register 1 (opcode 0x05). Returns the byte.
static uint8_t qspiReadStatus() {
  pinOut(PIN_QSPI_CS, false);
  spiTransfer(0x05);
  uint8_t s = spiTransfer(0xFF);
  pinOut(PIN_QSPI_CS, true);
  return s;
}

// Poll write-in-progress until clear. Returns false on timeout.
static bool qspiWaitReady() {
  for (uint32_t tries = 0; tries < 200000; tries++) {
    if ((qspiReadStatus() & 0x01) == 0) return true;
  }
  return false;
}

static bool qspiEraseSector(uint32_t addr) {
  spiCmd(0x06);
  pinOut(PIN_QSPI_CS, false);
  spiTransfer(0x20);
  spiTransfer((addr >> 16) & 0xFF);
  spiTransfer((addr >> 8) & 0xFF);
  spiTransfer(addr & 0xFF);
  pinOut(PIN_QSPI_CS, true);
  return qspiWaitReady();
}

static bool qspiRead(uint32_t addr, uint8_t* buf, size_t len) {
  pinOut(PIN_QSPI_CS, false);
  spiTransfer(0x03);
  spiTransfer((addr >> 16) & 0xFF);
  spiTransfer((addr >> 8) & 0xFF);
  spiTransfer(addr & 0xFF);
  for (size_t i = 0; i < len; i++) buf[i] = spiTransfer(0xFF);
  pinOut(PIN_QSPI_CS, true);
  return true;
}

static bool qspiProgram(uint32_t addr, const uint8_t* buf, size_t len) {
  spiCmd(0x06);
  pinOut(PIN_QSPI_CS, false);
  spiTransfer(0x02);
  spiTransfer((addr >> 16) & 0xFF);
  spiTransfer((addr >> 8) & 0xFF);
  spiTransfer(addr & 0xFF);
  for (size_t i = 0; i < len; i++) spiTransfer(buf[i]);
  pinOut(PIN_QSPI_CS, true);
  return qspiWaitReady();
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
      nrf_ota::wdtFeed();
      if (!qspiRead(qspi_off + off + done, buf, n)) return false;
      if (!nvmcWrite(internal_addr + off + done, buf, n)) return false;
      if (memcmp((const void*)(internal_addr + off + done), buf, n) != 0) return false;
    }
  }
  return true;
}

static bool copyInternalToQspi(uint32_t internal_addr, uint32_t qspi_off, uint32_t size) {
  uint8_t buf[256];
  for (uint32_t off = 0; off < size; off += nrf_ota::kPageSize) {
    if (!qspiEraseSector(qspi_off + off)) return false;
    uint32_t page = nrf_ota::kPageSize;
    if (off + page > size) page = size - off;
    for (uint32_t done = 0; done < page; done += 256) {
      size_t n = page - done < 256 ? page - done : 256;
      nrf_ota::wdtFeed();
      memcpy(buf, (const void*)(internal_addr + off + done), n);
      if (!qspiProgram(qspi_off + off + done, buf, n)) return false;
      if (!qspiRead(qspi_off + off + done, buf, n)) return false;
      if (memcmp(buf, (const void*)(internal_addr + off + done), n) != 0) return false;
    }
  }
  return true;
}

#endif  // STAGE0_QSPI

#if !defined(STAGE0_QSPI)
// Dual slot needs one 4 KB RAM buffer for page copies. It lives in .bss so
// the linker keeps it out of the way of .data and the stack.
static uint8_t g_pageBuf[nrf_ota::kPageSize];

// Copy one internal page src to dst with erase, write and read verify.
static bool copyPage(uint32_t dst, uint32_t src) {
  nrf_ota::wdtFeed();
  memcpy(g_pageBuf, (const void*)src, nrf_ota::kPageSize);
  if (!nvmcErasePage(dst)) return false;
  if (!nvmcWrite(dst, g_pageBuf, nrf_ota::kPageSize)) return false;
  return memcmp((const void*)dst, g_pageBuf, nrf_ota::kPageSize) == 0;
}
#endif

extern "C" [[noreturn]] void Stage0Jump(uint32_t app_base) {
  const auto* vectors = (const uint32_t*)app_base;
  const uint32_t sp = vectors[0];
  const uint32_t pc = vectors[1];

  // Keep the bootloader's MBR -> SoftDevice routing. Change only the
  // SoftDevice's app vector base, as the bootloader does. SVC is masked by
  // PRIMASK, so unmask it here; the bootloader has disabled the NVIC IRQs.
  register uint32_t result __asm__("r0") = app_base;
  __asm__ volatile("cpsie i\n\tisb\n\tsvc 0x13"  // sd_softdevice_vector_table_base_set
                   : "+r"(result) :: "r1", "r2", "r3", "r12", "lr", "memory");
  if (result != 0) Stage0Halt();
  __asm__ volatile("msr msp, %0\n\tbx %1" :: "r"(sp), "r"(pc) : "memory");
  __builtin_unreachable();
}

extern "C" void Reset_Handler() {
  // Keep exceptions masked while the loader is modifying flash.
  __asm__ volatile("cpsid i");
  allowBootloaderImageChanges();
#if defined(STAGE0_QSPI)
  const uint32_t kAppBase = (uint32_t)__app_base_stage0;
  const uint32_t internalSize = nrf_ota::kQspiStatusSpareAddr - kAppBase;
  nrf_ota::Journal<Stage0JournalFlash> journal{Stage0JournalFlash{
      {nrf_ota::kQspiStatusAddr, nrf_ota::kQspiStatusSpareAddr}}};
#else
  const uint32_t kAppBase = nrf_ota::kSlotA;
  nrf_ota::Journal<Stage0JournalFlash> journal{Stage0JournalFlash{
      {nrf_ota::kStatusAddr, nrf_ota::kDualStatusSpareAddr}}};
#endif
  nrf_ota::JournalTail tail;
  journal.scan(tail);
  if (tail.empty) Stage0Jump(kAppBase);
  if (tail.last_type == nrf_ota::kRecSwapped || tail.last_type == nrf_ota::kRecTrial) {
    const uint16_t trial = (uint16_t)(tail.trial + 1);
    if (trial <= nrf_ota::kMaxTrialBoots) {
      if (!journal.appendFull(nrf_ota::kRecTrial, tail.progress, trial, 0, tail.size_new,
                              tail.size_old, tail.sha_new, tail.sha_old))
        Stage0Halt();
      nrf_ota::wdtStart();  // unconfirmed image: a hang must reset and count
      Stage0Jump(kAppBase);
    }
    // A rollback uses the same job whether power is lost or not.
    if (!journal.appendFull(nrf_ota::kRecJob, 0, 0, 1, tail.size_old, tail.size_new,
                            tail.sha_old, tail.sha_new))
      Stage0Halt();
    journal.scan(tail);
  }
  // A progress tail with a job as its last full record means a swap or copy
  // was interrupted mid flight. Resume that job instead of jumping on.
  const bool isJob = (tail.last_type == nrf_ota::kRecJob) ||
                     (tail.last_type == nrf_ota::kRecProgress &&
                      tail.last_full_type == nrf_ota::kRecJob);
  if (isJob) {
    // Start the watchdog before the copy so the per-chunk feeds protect a cold
    // boot too, and leave it running through the jump to the new image.
    nrf_ota::wdtStart();
#if defined(STAGE0_QSPI)
    spiInit();
    if (tail.dir == 0) {
      // Forward: backup stays untouched once its progress is recorded.
      // Re-backing up a partial internal image would destroy the good copy.
      if (tail.size_new == 0 || tail.size_new > internalSize || tail.size_old == 0 ||
          tail.size_old > internalSize) Stage0Halt();
      if (tail.progress < 1) {
        if (!copyInternalToQspi(kAppBase, nrf_ota::kQspiBackupOff, tail.size_old))
          Stage0Halt();
        if (!journal.appendProgress(1)) Stage0Halt();
      }
      if (tail.progress < 2) {
        if (!copyQspiToInternal(nrf_ota::kQspiStagedOff, kAppBase, tail.size_new))
          Stage0Halt();
        if (!journal.appendProgress(2)) Stage0Halt();
      }
      if (!journal.appendFull(nrf_ota::kRecSwapped, 2, 0, 0, tail.size_new,
                      tail.size_old, tail.sha_new, tail.sha_old))
        Stage0Halt();
    } else {
      // Revert: backup holds the previous image.
      if (tail.size_new == 0 || tail.size_new > internalSize) Stage0Halt();
      if (tail.progress < 1) {
        if (!copyQspiToInternal(nrf_ota::kQspiBackupOff, kAppBase, tail.size_new))
          Stage0Halt();
        if (!journal.appendProgress(1)) Stage0Halt();
      }
      if (!journal.appendFull(nrf_ota::kRecConfirm, 1, 0, 0, tail.size_new,
                      tail.size_old, tail.sha_new, tail.sha_old))
        Stage0Halt();
    }
    Stage0Jump(kAppBase);
    return;
#else
    // Dual slot swap through one spare backup page. For each page the old
    // Slot A page is first copied to the backup page and journaled, then the
    // staged Slot B page is copied to Slot A and journaled, then the backup
    // to Slot B and journaled. Each step is journaled before the next, so a
    // crash redoes only the two copies from the last journal, never the
    // backup and never a done page. Progress is 3*i+1 for backup done,
    // 3*i+2 for B to A done and 3*i+3 for page done, so job start at 0 is
    // distinct from page 0 backup done.
    if (tail.size_new == 0 || tail.size_new > nrf_ota::kAppCapSize ||
        tail.size_old == 0 || tail.size_old > nrf_ota::kAppCapSize)
      Stage0Halt();
    const uint32_t maxSize =
        tail.size_new > tail.size_old ? tail.size_new : tail.size_old;
    const uint16_t numPages =
        (uint16_t)((maxSize + nrf_ota::kPageSize - 1) / nrf_ota::kPageSize);
    if (numPages == 0 || numPages > nrf_ota::kAppCapPages) Stage0Halt();
    const uint16_t resume = tail.progress;
    for (uint16_t i = 0; i < numPages; i++) {
      const uint16_t backupProg = (uint16_t)(3 * i + 1);
      const uint16_t bToAProg = (uint16_t)(3 * i + 2);
      const uint16_t doneProg = (uint16_t)(3 * i + 3);
      if (resume >= doneProg) continue;
      const bool backupDone = (resume >= backupProg);
      const bool bToADone = (resume >= bToAProg);
      const uint32_t a = nrf_ota::kSlotA + (uint32_t)i * nrf_ota::kPageSize;
      const uint32_t b = nrf_ota::kSlotB + (uint32_t)i * nrf_ota::kPageSize;
      if (!backupDone) {
        if (!copyPage(nrf_ota::kDualBackupAddr, a)) Stage0Halt();
        if (!journal.appendProgress(backupProg)) Stage0Halt();
      }
      if (!bToADone) {
        if (!copyPage(a, b)) Stage0Halt();
        if (!journal.appendProgress(bToAProg)) Stage0Halt();
      }
      if (!copyPage(b, nrf_ota::kDualBackupAddr)) Stage0Halt();
      if (!journal.appendProgress(doneProg)) Stage0Halt();
    }
    const uint8_t outcome = tail.dir == 0 ? nrf_ota::kRecSwapped : nrf_ota::kRecConfirm;
    if (!journal.appendFull(outcome, (uint16_t)(3 * numPages), 0, 0, tail.size_new,
                            tail.size_old, tail.sha_new, tail.sha_old))
      Stage0Halt();
    Stage0Jump(nrf_ota::kSlotA);
    return;
#endif
  }
  Stage0Jump(kAppBase);
}
