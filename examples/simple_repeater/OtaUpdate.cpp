// OtaUpdate.cpp — the LoRa OTA engine for the ESP32 and nRF52 simple_repeater
// firmware. See OtaUpdate.h for the wire format, the arm/token contract, and
// the boot-health marker. Fork-owned. The ops ride inside an admin client's REQ
// and the OP_REPORT comes back inside the RESPONSE, so intermediate nodes
// only ever see ordinary request/response traffic.

#include "OtaUpdate.h"

#include <Arduino.h>
#include <stdlib.h>
#include <SHA256.h>
#if defined(ESP32) && defined(ARDUINO)
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

#if defined(NRF52_OTA) || defined(NRF52_OTA_QSPI)
#include "NrfOtaLayout.h"
#include "flash/flash_nrf5x.h"
#endif
#if defined(NRF52_OTA_QSPI)
#include "CustomLFS_QSPIFlash.h"
#include "QspiStaging.h"
#endif

// Streaming raw-DEFLATE decompressor. ESP32 uses the miniz implementation in
// ROM (zero flash cost, 32 KiB window); native tests use the host's zlib.
// nRF52 OTA builds (dual-slot and QSPI) vendor uzlib's inflate-only
// tinflate.c (zlib license, see uzlib-LICENSE.txt) behind a 4 KiB ring:
// the app must encode streams for those nodes with windowBits=12,
// negotiated by the OTA_CODEC_DEFLATE_4K status bit (older apps see no
// DEFLATE bit there and keep sending raw literals, which still update the
// node). Other firmware targets have no OTA slot, so their OTA ops are
// inert and need no decompressor.
#if defined(ESP32)
#define OTA_HAS_INFLATER
#include <rom/miniz.h>
struct ZInflater {
  tinfl_decompressor d;
  uint8_t* scratch;
  size_t dict_ofs = 0;   // write position in the 32 KB wrapping dictionary
  bool done = false;
};
#elif defined(NRF52_OTA) || defined(NRF52_OTA_QSPI) || defined(OTA_HOST_UZLIB)
#define OTA_HAS_INFLATER
#define OTA_HAS_UZLIB_INFLATER  // OTA_HOST_UZLIB: the native_ota_uzlib test
                                // env compiles this branch on the host
#define OTA_NRF_Z_DICT_SIZE 4096u     // windowBits=12 ring; larger distances rejected
#define OTA_NRF_Z_OUT_CHUNK 1024u     // emitted output chunk (scratch allocation)
#define OTA_NRF_Z_PENDING_CAP 8192u   // unconsumed compressed-input tail cap
#include "uzlib.h"
// tinf_compat.h (pulled in by uzlib.h) renames fields such as readSource;
// undo those macros so they cannot rename members of this file's classes.
#undef readSource
#undef destSize
#undef destStart
struct ZInflater {
  uzlib_uncomp d;
  uzlib_uncomp snap;       // rollback snapshot of d (see zFeed)
  uint8_t* scratch = nullptr;    // OTA_NRF_Z_OUT_CHUNK output bytes
  uint8_t* dict = nullptr;       // OTA_NRF_Z_DICT_SIZE ring
  uint8_t* snap_dict = nullptr;  // rollback copy of dict
  uint8_t* pending = nullptr;    // compressed input not yet consumed
  size_t pending_len = 0;
  bool done = false;
};
#elif !defined(ARDUINO)
#define OTA_HAS_INFLATER
#include <zlib.h>
struct ZInflater {
  z_stream s;
  uint8_t* scratch;
  bool started = false;
  bool done = false;
};
#else
struct ZInflater {
  uint8_t* scratch = nullptr;   // unused: no inflater on this platform
  bool done = false;
};
#endif

typedef bool (*ZEmit)(void* ctx, const uint8_t* data, size_t len);

static ZInflater* zInit() {
#ifdef OTA_HAS_UZLIB_INFLATER
  auto* z = new ZInflater();
  if (z == nullptr) return nullptr;
  z->dict = (uint8_t*)malloc(OTA_NRF_Z_DICT_SIZE);
  z->snap_dict = (uint8_t*)malloc(OTA_NRF_Z_DICT_SIZE);
  z->scratch = (uint8_t*)malloc(OTA_NRF_Z_OUT_CHUNK);
  z->pending = (uint8_t*)malloc(OTA_NRF_Z_PENDING_CAP);
  if (z->dict == nullptr || z->snap_dict == nullptr ||
      z->scratch == nullptr || z->pending == nullptr) {
    free(z->dict);
    free(z->snap_dict);
    free(z->scratch);
    free(z->pending);
    delete z;
    return nullptr;
  }
  memset(z->dict, 0, OTA_NRF_Z_DICT_SIZE);
  memset(&z->d, 0, sizeof(z->d));
  uzlib_init();
  uzlib_uncompress_init(&z->d, z->dict, OTA_NRF_Z_DICT_SIZE);
  z->d.source = nullptr;
  z->d.source_limit = nullptr;
  z->d.source_read_cb = nullptr;
  z->d.dest_start = nullptr;
  z->d.dest = nullptr;
  z->d.dest_limit = nullptr;
  z->d.checksum_type = TINF_CHKSUM_NONE;
  return z;
#elif defined(OTA_HAS_INFLATER)
  auto* z = new ZInflater();
  if (z == nullptr) return nullptr;
  // A DEFLATE window is up to 32 KB; both decoders need that much scratch.
  z->scratch = (uint8_t*)malloc(32768);
  if (z->scratch == nullptr) { delete z; return nullptr; }
#if defined(ESP32)
  tinfl_init(&z->d);
#else
  memset(&z->s, 0, sizeof(z->s));
  if (inflateInit2(&z->s, -15) != Z_OK) {
    free(z->scratch);
    delete z;
    return nullptr;
  }
  z->started = true;
#endif
  return z;
#else
  return nullptr;   // no OTA slot on this platform
#endif
}

static bool zFeed(ZInflater* z, const uint8_t* in, size_t in_len,
                  uint8_t* scratch, size_t scratch_cap, bool more,
                  ZEmit emit, void* ctx) {
#if defined(ESP32)
  size_t in_ofs = 0;
  uint8_t* const base = scratch;
  const uint32_t flags = more ? TINFL_FLAG_HAS_MORE_INPUT : 0;
  // miniz writes both size arguments back as bytes CONSUMED and bytes WRITTEN
  // (unlike zlib's "left" counters). It also treats the output as a wrapping
  // 32 KB dictionary, so write at the current offset and pass the space left.
  tinfl_status st = TINFL_STATUS_NEEDS_MORE_INPUT;
  do {
    size_t chunk = in_len - in_ofs;
    size_t out_left = scratch_cap - z->dict_ofs;
    st = tinfl_decompress(&z->d, in + in_ofs, &chunk,
        base, base + z->dict_ofs, &out_left, flags);
    if (st < TINFL_STATUS_DONE) return false;
    in_ofs += chunk;
    if (out_left > 0 && !emit(ctx, base + z->dict_ofs, out_left)) return false;
    if (st == TINFL_STATUS_DONE) { z->done = true; break; }
    z->dict_ofs = (z->dict_ofs + out_left) & (scratch_cap - 1);
    if (chunk == 0 && out_left == 0) break;
  } while (in_ofs < in_len || st == TINFL_STATUS_HAS_MORE_OUTPUT);
  return true;
#elif defined(OTA_HAS_UZLIB_INFLATER)
  // uzlib cannot resume mid-symbol when a chunk ends: its bit reader
  // would consume phantom zero bytes past the input. So each attempt to
  // decode one output chunk snapshots the decoder state and the ring;
  // an attempt that runs out of input (eof, or an error it caused) is
  // rolled back whole and retried when the next chunk lands. Committed
  // segments are the ones that filled the output chunk (or finished)
  // without touching EOF. The pending tail therefore stays at a few
  // hundred bytes for any well-formed stream; the cap only trips on a
  // stream that cannot make progress. scratch_cap is the legacy 32768
  // from the call sites and is deliberately not trusted: the uzlib
  // branch owns its smaller output chunk.
  (void)scratch_cap;
  if (z == nullptr || scratch == nullptr ||
      (in == nullptr && in_len > 0)) {
    return false;
  }
  if (z->done) return false;  // stream finished; a new one starts via zInit
  // Top up the pending tail and decode in turn, so one call accepts any
  // chunk size: a rollback leaves the unconsumed tail in pending, and
  // the loop refills it from this same call before giving up.
  size_t in_off = 0;
  while (!z->done) {
    if (in_off < in_len) {
      if (z->pending_len == OTA_NRF_Z_PENDING_CAP) return false;
      size_t take = in_len - in_off;
      const size_t room = OTA_NRF_Z_PENDING_CAP - z->pending_len;
      if (take > room) take = room;
      memcpy(z->pending + z->pending_len, in + in_off, take);
      z->pending_len += take;
      in_off += take;
    }
    z->snap = z->d;
    memcpy(z->snap_dict, z->dict, OTA_NRF_Z_DICT_SIZE);
    z->d.source = z->pending;
    z->d.source_limit = z->pending + z->pending_len;
    z->d.source_read_cb = nullptr;
    z->d.eof = false;
    z->d.dest_start = scratch;
    z->d.dest = scratch;
    z->d.dest_limit = scratch + OTA_NRF_Z_OUT_CHUNK;
    const int rc = uzlib_uncompress(&z->d);
    const size_t produced = (size_t)(z->d.dest - scratch);
    const size_t consumed = (size_t)(z->d.source - z->pending);
    if (rc < 0 || z->d.eof) {
      if (!z->d.eof) return false;  // genuine data/dictionary error
      z->d = z->snap;
      memcpy(z->dict, z->snap_dict, OTA_NRF_Z_DICT_SIZE);
      if (in_off < in_len) continue;  // refill from this call and retry
      return more;  // ran out of input: wait for the next chunk, or fail if final
    }
    if (produced > 0 && !emit(ctx, scratch, produced)) return false;
    if (consumed > 0 && consumed < z->pending_len) {
      memmove(z->pending, z->pending + consumed, z->pending_len - consumed);
    }
    z->pending_len -= consumed;
    if (rc == TINF_DONE) {
      z->done = true;
      break;
    }
    if (produced == 0 && consumed == 0) return false;  // no progress possible
    if (in_off >= in_len && z->pending_len == 0) return more;
  }
  return true;
#elif defined(OTA_HAS_INFLATER)
  z->s.next_in = const_cast<Bytef*>(in);
  z->s.avail_in = in_len;
  while (!z->done) {
    z->s.next_out = scratch;
    z->s.avail_out = scratch_cap;
    const int rc = inflate(&z->s, Z_NO_FLUSH);
    if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) return false;
    const size_t produced = scratch_cap - z->s.avail_out;
    if (produced > 0 && !emit(ctx, scratch, produced)) return false;
    if (rc == Z_STREAM_END) { z->done = true; break; }
    if (z->s.avail_in == 0) break;
    if (produced == 0) break;
  }
  return true;
#else
  (void)z; (void)in; (void)in_len; (void)scratch; (void)scratch_cap; (void)more;
  (void)emit; (void)ctx;
  return false;   // unreachable: no OTA slot on this platform
#endif
}

static void zFree(ZInflater* z) {
  if (z == nullptr) return;
#if defined(OTA_HAS_UZLIB_INFLATER)
  free(z->dict);
  free(z->snap_dict);
  free(z->pending);
#elif defined(OTA_HAS_INFLATER) && !defined(ESP32)
  if (z->started) inflateEnd(&z->s);
#endif
  free(z->scratch);
  delete z;
}

#include <Utils.h>

#include "BatteryGate.h"
#include "CliUtil.h"
#include "PersistUtil.h"             // crc16_ccitt (the wire CRC)

#if defined(ESP32)
#include <esp_ota_ops.h>
#endif

#if defined(NRF52_OTA) || defined(NRF52_OTA_QSPI)
// nRF52 build-time image length helpers for the running SHA. The app image is
// contiguous flash from the app base to the end of initialized data (text plus
// the data image it carries), which is exactly the .bin length the phone hashes.
extern uint8_t __etext[];
extern uint8_t __data_start__[];
extern uint8_t __data_end__[];
extern uint8_t __app_base[];
#endif

// All fixed CLI replies go through one snprintf call.
static void cliSay(char* reply, const char* text) {
  // The online core passes nullptr: it only cares about success or failure.
  if (reply != nullptr) snprintf(reply, CLI_REPLY_MAX, "%s", text);
}

static uint16_t le16(const uint8_t* p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t le32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint8_t* putLe16(uint8_t* p, uint16_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  return p + 2;
}
static uint8_t* putLe32(uint8_t* p, uint32_t v) {
  for (int k = 0; k < 4; k++) p[k] = (uint8_t)(v >> (8 * k));
  return p + 4;
}

// Close an outgoing frame whose payload (magic..body) is already in `out`:
// appends the CRC-16 and returns the total frame length. Every frame this
// engine sends ends exactly this way.
static size_t sealFrame(uint8_t* out, size_t payload_len) {
  uint16_t crc = crc16_ccitt(out, payload_len);
  out[payload_len] = (uint8_t)(crc & 0xFF);
  out[payload_len + 1] = (uint8_t)(crc >> 8);
  return payload_len + 2;
}

// Start an outgoing frame: magic + op code, ready for its body and sealFrame().
static void frameHeader(uint8_t* out, uint8_t op) {
  out[0] = OTA_MAGIC0;
  out[1] = OTA_MAGIC1;
  out[2] = op;
}

// Every report is "magic + op + body + CRC"; finish one whose body is already
// in out+3. Keeps the report builders to a single framing step.
static size_t finishReport(uint8_t* out, uint8_t op, size_t body_len) {
  frameHeader(out, op);
  return sealFrame(out, 3 + body_len);
}

// ------------------------------------------------------------------ slot io

#if defined(ESP32)

// The only code in this file that knows about partitions. Wraps esp_ota_*;
// everything else is flash-agnostic and host-tested against a fake.
class Esp32SlotIo : public OtaSlotIo {
  const esp_partition_t* _inactive = esp_ota_get_next_update_partition(nullptr);
  const esp_partition_t* _running = esp_ota_get_running_partition();
  esp_ota_handle_t _handle = 0;
  bool _begun = false;

public:
  Esp32SlotIo() = default;   // partitions looked up statically at load

  uint32_t slotSize() const override { return _inactive ? _inactive->size : 0; }
  uint32_t sourceSize() const override { return _running ? _running->size : 0; }

  bool beginWrite(uint32_t image_size) override {
    _begun = false;
    if (_inactive == nullptr || image_size == 0 || image_size > slotSize()) return false;
    // Erase sectors as the stream writes them. Erasing the whole image in
    // esp_ota_begin blocks the caller for seconds on the 80 MHz Heltec V4 and
    // trips the AsyncTCP task watchdog on the WiFi ops endpoint.
    if (esp_ota_begin(_inactive, OTA_WITH_SEQUENTIAL_WRITES, &_handle) != ESP_OK) {
      _handle = 0;
      return false;
    }
    _begun = true;
    return true;
  }
  bool append(const uint8_t* data, size_t len) override {
    return esp_ota_write(_handle, data, len) == ESP_OK;
  }
  bool readSource(uint32_t off, uint8_t* out, size_t len) override {
    return _running != nullptr && esp_partition_read(_running, off, out, len) == ESP_OK;
  }
  bool readStaged(uint32_t off, uint8_t* out, size_t len) override {
    return _inactive != nullptr && esp_partition_read(_inactive, off, out, len) == ESP_OK;
  }
  bool endWrite() override {
    if (!_begun) return false;
    bool ok = esp_ota_end(_handle) == ESP_OK;
    _handle = 0;
    _begun = false;
    return ok;
  }
  void abortWrite() override {
    if (_handle != 0) {
      esp_ota_abort(_handle);
      _handle = 0;
    }
    _begun = false;
  }
  bool setInactiveAsBoot() override {
    return _inactive != nullptr && esp_ota_set_boot_partition(_inactive) == ESP_OK;
  }
};

#endif   // ESP32

#if defined(NRF52_OTA) || defined(NRF52_OTA_QSPI)

struct NrfJournalFlash {
  uint32_t addresses[2];

  const uint8_t* page(unsigned index) const { return (const uint8_t*)addresses[index]; }
  bool erase(unsigned index) {
    flash_nrf5x_flush();
    return flash_nrf5x_erase(addresses[index]);
  }
  bool write(unsigned index, size_t off, const uint8_t* rec, size_t len) {
    if (flash_nrf5x_write(addresses[index] + off, rec, len) != (int)len) return false;
    flash_nrf5x_flush();
    return true;
  }
};

#if defined(NRF52_OTA)

// The only code in this file that knows the dual slot flash addresses.
// Appends stream into Slot B through the platform flash cache, which erases
// a page on flush and handles the SoftDevice async write behind the scenes.
// Apply and rollback only append a swap job to the status page; the Stage0
// loader does the page swap at the next boot, so the app never copies over
// its own running slot.
class NrfSlotIo : public OtaSlotIo {
  uint32_t _write_off = 0;
  bool _begun = false;

  nrf_ota::Journal<NrfJournalFlash> journal{NrfJournalFlash{
      {nrf_ota::kStatusAddr, nrf_ota::kDualStatusSpareAddr}}};

  bool appendFull(uint8_t type, uint16_t progress, uint16_t trial, uint8_t dir,
                  uint32_t size_new, uint32_t size_old, const uint8_t sha_new[32],
                  const uint8_t sha_old[32]) {
    return journal.appendFull(type, progress, trial, dir, size_new, size_old, sha_new, sha_old,
                              true);
  }

public:
  // The app is linked for 96 pages (0x60000). Page 96 of each slot is the
  // Stage0 backup and must never be staged as image bytes.
  uint32_t slotSize() const override { return nrf_ota::kAppCapSize; }
  uint32_t sourceSize() const override { return nrf_ota::kAppCapSize; }

  bool beginWrite(uint32_t image_size) override {
    if (image_size == 0 || image_size > nrf_ota::kAppCapSize) return false;
    _write_off = 0;
    _begun = true;
    return true;
  }
  bool append(const uint8_t* data, size_t len) override {
    if (!_begun || len == 0) return len == 0;
    if ((uint64_t)_write_off + len > nrf_ota::kAppCapSize) return false;
    uint32_t addr = nrf_ota::kSlotB + _write_off;
    if (flash_nrf5x_write(addr, data, (uint32_t)len) != (int)len) return false;
    _write_off += (uint32_t)len;
    return true;
  }
  bool readSource(uint32_t off, uint8_t* out, size_t len) override {
    if ((uint64_t)off + len > nrf_ota::kAppCapSize) return false;
    return flash_nrf5x_read(out, nrf_ota::kSlotA + off, (uint32_t)len) == (int)len;
  }
  bool readStaged(uint32_t off, uint8_t* out, size_t len) override {
    if ((uint64_t)off + len > nrf_ota::kAppCapSize) return false;
    return flash_nrf5x_read(out, nrf_ota::kSlotB + off, (uint32_t)len) == (int)len;
  }
  bool endWrite() override {
    if (!_begun) return false;
    flash_nrf5x_flush();
    _begun = false;
    return true;
  }
  void abortWrite() override {
    _write_off = 0;
    _begun = false;
  }
  bool setInactiveAsBoot() override {
    // nRF52 applies through the swap job below, never through a partition flip.
    return false;
  }
  bool requestBootStaged(uint32_t new_size, const uint8_t new_sha[32], uint32_t old_size,
                         const uint8_t old_sha[32]) override {
    flash_nrf5x_flush();
    return appendFull(nrf_ota::kRecJob, 0, 0, 0, new_size, old_size, new_sha, old_sha);
  }
  bool requestBootPrevious() override {
    nrf_ota::JournalTail tail;
    journal.scan(tail);
    if (tail.empty) return false;
    if (tail.last_type != nrf_ota::kRecSwapped && tail.last_type != nrf_ota::kRecTrial &&
        tail.last_type != nrf_ota::kRecConfirm) {
      return false;
    }
    flash_nrf5x_flush();
    // After a swap the staged slot holds the previous image: swap the roles back.
    return appendFull(nrf_ota::kRecJob, 0, 0, 1, tail.size_old, tail.size_new, tail.sha_old,
                      tail.sha_new);
  }
  bool confirmRunning() override {
    nrf_ota::JournalTail tail;
    journal.scan(tail);
    if (tail.empty) return true;  // seed image: nothing owed to the loader
    if (tail.last_type == nrf_ota::kRecConfirm) return true;
    if (tail.last_type != nrf_ota::kRecSwapped && tail.last_type != nrf_ota::kRecTrial) {
      return true;
    }
    return appendFull(nrf_ota::kRecConfirm, tail.progress, tail.trial, 0, tail.size_new,
                      tail.size_old, tail.sha_new, tail.sha_old);
  }
  bool expectedRunning(uint32_t* size, uint8_t sha[32]) override {
    nrf_ota::JournalTail tail;
    journal.scan(tail);
    if (tail.empty) return false;
    if (tail.last_type != nrf_ota::kRecSwapped && tail.last_type != nrf_ota::kRecTrial) {
      return false;
    }
    if (size != nullptr) *size = tail.size_new;
    if (sha != nullptr) memcpy(sha, tail.sha_new, 32);
    return true;
  }
};

#endif  // NRF52_OTA

#if defined(NRF52_OTA_QSPI)

// Raw QSPI driver for the staged image. CustomLFS_QSPIFlash.begin() mounts and
// can format a LittleFS disk over the whole chip, which would erase the OTA
// backup area at 1 MB. The repeater uses InternalFS for its files and needs
// raw access only, so this minimal driver inits the QSPI peripheral in SPI
// mode and never mounts a filesystem. Same pin mapping and timing as
// CustomLFS_QSPIFlash by design.
static bool g_raw_qspi_init = false;
static volatile bool g_raw_qspi_pending = false;
static volatile bool g_raw_qspi_complete = false;
static volatile nrfx_err_t g_raw_qspi_result = NRFX_SUCCESS;

static void rawQspiEventHandler(nrfx_qspi_evt_t event, void* ctx) {
  (void)ctx;
  g_raw_qspi_pending = false;
  g_raw_qspi_complete = true;
  g_raw_qspi_result = (event == NRFX_QSPI_EVENT_DONE) ? NRFX_SUCCESS : NRFX_ERROR_INTERNAL;
}

static bool rawQspiWait(uint32_t timeout_ms) {
  const uint32_t start = millis();
  while (g_raw_qspi_pending && (uint32_t)(millis() - start) < timeout_ms) {
    delay(1);
    if (g_raw_qspi_complete) {
      g_raw_qspi_pending = false;
      return g_raw_qspi_result == NRFX_SUCCESS;
    }
  }
  if (g_raw_qspi_complete) {
    g_raw_qspi_pending = false;
    return g_raw_qspi_result == NRFX_SUCCESS;
  }
  if (g_raw_qspi_pending) {
    g_raw_qspi_pending = false;
    g_raw_qspi_complete = false;
    g_raw_qspi_result = NRFX_ERROR_TIMEOUT;
    return false;
  }
  return g_raw_qspi_result == NRFX_SUCCESS;
}

static bool rawQspiWaitReady() {
  const uint32_t timeout = millis() + 5000;
  while (millis() < timeout) {
    const uint32_t status = NRF_QSPI->STATUS;
    if ((status & 0x08) == 0x08 && (status & 0x01000000) == 0) return true;
    delay(1);
  }
  return false;
}

static bool rawQspiInit() {
  if (g_raw_qspi_init) return true;
#if defined(PIN_QSPI_SCK) && defined(PIN_QSPI_CS) && defined(PIN_QSPI_IO0) && defined(PIN_QSPI_IO1)
  if (PIN_QSPI_SCK < 0 || PIN_QSPI_CS < 0 || PIN_QSPI_IO0 < 0 || PIN_QSPI_IO1 < 0)
    return false;
#else
  return false;
#endif
  nrfx_qspi_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.pins.sck_pin = g_ADigitalPinMap[PIN_QSPI_SCK];
  cfg.pins.csn_pin = g_ADigitalPinMap[PIN_QSPI_CS];
  cfg.pins.io0_pin = g_ADigitalPinMap[PIN_QSPI_IO0];
  cfg.pins.io1_pin = g_ADigitalPinMap[PIN_QSPI_IO1];
#if defined(PIN_QSPI_IO2)
  cfg.pins.io2_pin = g_ADigitalPinMap[PIN_QSPI_IO2];
#else
  cfg.pins.io2_pin = 0xFF;
#endif
#if defined(PIN_QSPI_IO3)
  cfg.pins.io3_pin = g_ADigitalPinMap[PIN_QSPI_IO3];
#else
  cfg.pins.io3_pin = 0xFF;
#endif
  cfg.prot_if.readoc = NRF_QSPI_READOC_FASTREAD;
  cfg.prot_if.writeoc = NRF_QSPI_WRITEOC_PP;
  cfg.prot_if.addrmode = NRF_QSPI_ADDRMODE_24BIT;
  cfg.prot_if.dpmconfig = false;
  cfg.phy_if.sck_freq = NRF_QSPI_FREQ_32MDIV2;
  cfg.phy_if.spi_mode = NRF_QSPI_MODE_0;
  cfg.phy_if.dpmen = false;
  if (nrfx_qspi_init(&cfg, rawQspiEventHandler, nullptr) != NRFX_SUCCESS) return false;
  NVIC_SetPriority(QSPI_IRQn, 2);
  NRF_QSPI->TASKS_ACTIVATE = 1;
  if (!rawQspiWaitReady()) return false;
  g_raw_qspi_init = true;
  return true;
}

static bool rawQspiRead(uint32_t addr, void* buffer, uint32_t size) {
  if (!rawQspiInit() || buffer == nullptr || size == 0 || g_raw_qspi_pending)
    return false;
  g_raw_qspi_pending = true;
  g_raw_qspi_complete = false;
  g_raw_qspi_result = NRFX_ERROR_BUSY;
  if (nrfx_qspi_read(buffer, size, addr) != NRFX_SUCCESS) {
    g_raw_qspi_pending = false;
    g_raw_qspi_complete = false;
    g_raw_qspi_result = NRFX_SUCCESS;
    return false;
  }
  return rawQspiWait(5000);
}

static bool rawQspiWrite(uint32_t addr, const void* buffer, uint32_t size) {
  if (!rawQspiInit() || buffer == nullptr || size == 0 || g_raw_qspi_pending)
    return false;
  g_raw_qspi_pending = true;
  g_raw_qspi_complete = false;
  g_raw_qspi_result = NRFX_ERROR_BUSY;
  if (nrfx_qspi_write(buffer, size, addr) != NRFX_SUCCESS) {
    g_raw_qspi_pending = false;
    g_raw_qspi_complete = false;
    g_raw_qspi_result = NRFX_SUCCESS;
    return false;
  }
  return rawQspiWait(10000);
}

static bool rawQspiErase(uint32_t addr) {
  if (!rawQspiInit() || g_raw_qspi_pending) return false;
  g_raw_qspi_pending = true;
  g_raw_qspi_complete = false;
  g_raw_qspi_result = NRFX_ERROR_BUSY;
  if (nrfx_qspi_erase(NRF_QSPI_ERASE_LEN_4KB, addr) != NRFX_SUCCESS) {
    g_raw_qspi_pending = false;
    g_raw_qspi_complete = false;
    g_raw_qspi_result = NRFX_SUCCESS;
    return false;
  }
  return rawQspiWait(30000);
}

// Staging in external QSPI flash. The running image lives in the single
// internal slot at the app base; the staged image is streamed to the QSPI
// staged area. At apply the app appends a copy job to the internal status
// page and resets. Stage0 copies the staged image inward over the running
// image after backing the running image up to the QSPI backup area. Backup
// is only needed here because the internal slot is single.
class QspiSlotIo : public OtaSlotIo {
  // The QSPI rules (word-aligned buffers and lengths, lazy page erase, the
  // unflushed tail) live in QspiStaging.h so the host tests can drive them.
  // This adapter only adds the staged-region base and the nrfx transfers.
  struct Device {
    bool erasePage(uint32_t off) { return rawQspiErase(nrf_ota::kQspiStagedOff + off); }
    bool write(uint32_t off, const uint8_t* buf, uint32_t len) {
      return rawQspiWrite(nrf_ota::kQspiStagedOff + off, buf, len);
    }
    bool read(uint32_t off, uint8_t* buf, uint32_t len) {
      return rawQspiRead(nrf_ota::kQspiStagedOff + off, buf, len);
    }
  };

  Device _device;
  nrf_ota::QspiStaging<Device> _staging{_device, internalSize()};
  bool _qspi_ready = false;

  bool qspiReady() {
    if (_qspi_ready) return true;
    if (!rawQspiInit()) return false;
    _qspi_ready = true;
    return true;
  }

  static uint32_t appBase() { return (uint32_t)&__app_base; }
  static uint32_t internalSize() { return nrf_ota::kQspiStatusSpareAddr - appBase(); }

  nrf_ota::Journal<NrfJournalFlash> journal{NrfJournalFlash{
      {nrf_ota::kQspiStatusAddr, nrf_ota::kQspiStatusSpareAddr}}};

  bool appendFull(uint8_t type, uint16_t progress, uint16_t trial, uint8_t dir,
                  uint32_t size_new, uint32_t size_old, const uint8_t sha_new[32],
                  const uint8_t sha_old[32]) {
    return journal.appendFull(type, progress, trial, dir, size_new, size_old, sha_new, sha_old,
                              true);
  }

public:
  // The staged region is wider (1 MB) than the single internal slot, so the
  // usable staged size is the internal slot. Stage0 copies the staged image
  // inward starting at __app_base with no bound, so an arm above this size
  // would overwrite the status page mid-copy.
  uint32_t slotSize() const override { return internalSize(); }
  uint32_t sourceSize() const override { return internalSize(); }

  bool beginWrite(uint32_t image_size) override {
    // Keep the original order: reject an invalid arm before touching QSPI.
    if (image_size == 0 || image_size > internalSize()) return false;
    if (!qspiReady()) return false;
    return _staging.begin(image_size);
  }
  bool append(const uint8_t* data, size_t len) override { return _staging.append(data, len); }
  bool readSource(uint32_t off, uint8_t* out, size_t len) override {
    if ((uint64_t)off + len > sourceSize()) return false;
    return flash_nrf5x_read(out, appBase() + off, (uint32_t)len) == (int)len;
  }
  bool readStaged(uint32_t off, uint8_t* out, size_t len) override {
    return _staging.read(off, out, len);
  }
  bool endWrite() override { return _staging.end(); }
  void abortWrite() override { _staging.abort(); }
  bool setInactiveAsBoot() override { return false; }
  bool requestBootStaged(uint32_t new_size, const uint8_t new_sha[32], uint32_t old_size,
                         const uint8_t old_sha[32]) override {
    flash_nrf5x_flush();
    return appendFull(nrf_ota::kRecJob, 0, 0, 0, new_size, old_size, new_sha, old_sha);
  }
  bool requestBootPrevious() override {
    nrf_ota::JournalTail tail;
    journal.scan(tail);
    if (tail.empty) return false;
    if (tail.last_type != nrf_ota::kRecSwapped && tail.last_type != nrf_ota::kRecTrial &&
        tail.last_type != nrf_ota::kRecConfirm) {
      return false;
    }
    flash_nrf5x_flush();
    return appendFull(nrf_ota::kRecJob, 0, 0, 1, tail.size_old, tail.size_new, tail.sha_old,
                      tail.sha_new);
  }
  bool confirmRunning() override {
    nrf_ota::JournalTail tail;
    journal.scan(tail);
    if (tail.empty) return true;
    if (tail.last_type == nrf_ota::kRecConfirm) return true;
    if (tail.last_type != nrf_ota::kRecSwapped && tail.last_type != nrf_ota::kRecTrial) {
      return true;
    }
    return appendFull(nrf_ota::kRecConfirm, tail.progress, tail.trial, 0, tail.size_new,
                      tail.size_old, tail.sha_new, tail.sha_old);
  }
  bool expectedRunning(uint32_t* size, uint8_t sha[32]) override {
    nrf_ota::JournalTail tail;
    journal.scan(tail);
    if (tail.empty) return false;
    if (tail.last_type != nrf_ota::kRecSwapped && tail.last_type != nrf_ota::kRecTrial) {
      return false;
    }
    if (size != nullptr) *size = tail.size_new;
    if (sha != nullptr) memcpy(sha, tail.sha_new, 32);
    return true;
  }
};

#endif  // NRF52_OTA_QSPI
#endif  // NRF52 shared helpers

// Long OTA work can run from the AsyncTCP task serving WiFi ops. Reset the
// calling task's watchdog when it is subscribed and let the idle task run so a
// large image cannot trip the 5 s TWDT.
void otaServiceWatchdog() {
#if defined(ESP32) && defined(ARDUINO)
  if (esp_task_wdt_status(nullptr) != ESP_OK) return;
  (void)esp_task_wdt_reset();
  vTaskDelay(1);
#endif
}

static bool updateHashSlot(OtaSlotIo* io, bool staged, uint32_t start,
                           uint32_t size, SHA256& sha) {
  uint8_t buf[1024];
  uint32_t off = start;
  const uint32_t end = start + size;
  uint32_t next_service = start + 64u * 1024u;
  while (off < end) {
    size_t n = end - off < sizeof(buf) ? end - off : sizeof(buf);
    if (staged ? !io->readStaged(off, buf, n) : !io->readSource(off, buf, n)) return false;
    sha.update(buf, n);
    off += (uint32_t)n;
    if (off >= next_service) {
      otaServiceWatchdog();
      next_service = off + 64u * 1024u;
    }
  }
  return true;
}

// SHA-256 over `size` bytes of one slot, read in 1 KB slices. Shared by the
// OP_END verification (staged) and hashRunningImage() (running).
static bool hashSlot(OtaSlotIo* io, bool staged, uint32_t start, uint32_t size, uint8_t out[32]) {
  SHA256 sha;
  if (!updateHashSlot(io, staged, start, size, sha)) return false;
  sha.finalize(out, 32);
  return true;
}

// One slot read, staged or running.
static bool slotRead(OtaSlotIo* io, bool staged, uint32_t off, uint8_t* out, size_t len) {
  return staged ? io->readStaged(off, out, len) : io->readSource(off, out, len);
}

// Length of the app image in the *running* slot: the ESP image header
// (24 bytes: magic, segment count, ..., chip id, hash_appended) followed by
// each segment header + payload, a checksum byte and 16-byte padding. This is
// exactly what an update wrote — the .bin length — not the erase-filled
// partition. Returns 0 when the bytes are not an ESP app image.
static uint32_t runningImageLength(OtaSlotIo* io) {
#if defined(NRF52_OTA) || defined(NRF52_OTA_QSPI)
  (void)io;
  // The nRF52 image is contiguous flash from the app base to the end of
  // initialized data: text plus the data image it carries. This is the .bin
  // length the phone hashes, so the running SHA matches byte for byte.
  // __app_base is Slot A on dual slot builds and one page after Stage0 at
  // the SoftDevice end on QSPI builds, both exported by the OTA linkers.
  uint32_t text_len = (uint32_t)&__etext - (uint32_t)&__app_base;
  uint32_t data_len = (uint32_t)&__data_end__ - (uint32_t)&__data_start__;
  uint32_t len = text_len + data_len;
#if defined(NRF52_OTA)
  if (len == 0 || len > nrf_ota::kAppCapSize) return 0;
#else
  const uint32_t inner = nrf_ota::kQspiStatusSpareAddr - (uint32_t)&__app_base;
  if (len == 0 || len > inner) return 0;
#endif
  return len;
#else
  uint8_t h[24];
  if (!slotRead(io, false, 0, h, sizeof(h))) return 0;
  if (h[0] != 0xE9 || h[1] < 1 || h[1] > 16) return 0;   // magic, segment count
  uint32_t off = sizeof(h);
  for (uint8_t i = 0; i < h[1]; i++) {
    uint8_t seg[8];
    if (!slotRead(io, false, off, seg, sizeof(seg))) return 0;
    uint32_t len = (uint32_t)seg[4] | ((uint32_t)seg[5] << 8) |
                   ((uint32_t)seg[6] << 16) | ((uint32_t)seg[7] << 24);
    // Reject before the addition: a corrupt header can declare a huge segment.
    if ((uint64_t)off + 8 + len > io->sourceSize()) return 0;
    off += 8 + len;
    off = (off + 3) & ~3u;                               // payloads are 4-byte aligned
    if (off >= io->sourceSize()) return 0;               // garbage: refuse
  }
  off += 1;                                              // trailing checksum byte
  return (off + 15) & ~15u;                              // images are padded to 16
#endif
}

// SHA-256 of the running app image, over exactly the bytes the update wrote.
// esptool appends a SHA-256 of the image to every .bin by default; it is
// included when it verifies against the computed hash, so this equals the hash
// the app computes over its own image file (the delta base match). Returns
// false when the slot does not hold a recognisable image. nRF52 images carry
// no appended digest, so the hash is just the image bytes.
static bool hashRunningImage(OtaSlotIo* io, uint8_t out[32], uint32_t* hashed_len = nullptr) {
#if defined(NRF52_OTA) || defined(NRF52_OTA_QSPI)
  const uint32_t len = runningImageLength(io);
  if (len == 0) return false;
  if (!hashSlot(io, /*staged=*/false, 0, len, out)) return false;
  if (hashed_len != nullptr) *hashed_len = len;
  return true;
#else
  const uint32_t len = runningImageLength(io);
  if (len == 0) return false;
  // One read pass: the appended esptool digest is checked against a copy of
  // the hash state, then only the 32 digest bytes are added for the final
  // image hash. Reading the image twice doubled the time spent in the
  // AsyncTCP watchdog window on the first /ota/status after boot.
  SHA256 sha;
  if (!updateHashSlot(io, /*staged=*/false, 0, len, sha)) return false;
  SHA256 with_digest = sha;
  sha.finalize(out, 32);
  uint8_t digest[32];
  if (slotRead(io, false, len, digest, sizeof(digest)) && memcmp(digest, out, 32) == 0) {
    with_digest.update(digest, sizeof(digest));
    with_digest.finalize(out, 32);
    if (hashed_len != nullptr) *hashed_len = len + sizeof(digest);
  } else if (hashed_len != nullptr) {
    *hashed_len = len;
  }
  return true;
#endif
}

// Flip to the staged image and reboot. On ESP32 this points the bootloader at
// the inactive slot; on nRF52 it appends a swap job carrying the staged and
// running sizes and digests. Returns false when the node cannot be pointed at
// the new image (it keeps running the current firmware); on-device reboot()
// does not return.
static bool flipToStagedAndReboot(OtaSlotIo* io, mesh::MainBoard* board, uint32_t new_size,
                                  const uint8_t new_sha[32], uint32_t old_size,
                                  const uint8_t old_sha[32]) {
  if (io == nullptr || !io->requestBootStaged(new_size, new_sha, old_size, old_sha)) return false;
  if (board != nullptr) board->reboot();   // does not return on-device
  return true;
}

// Flip back to the previous image and reboot. On ESP32 this is the same
// partition flip; on nRF52 it appends a revert swap job that the loader
// resolves from the journal.
static bool flipToPreviousAndReboot(OtaSlotIo* io, mesh::MainBoard* board) {
  if (io == nullptr || !io->requestBootPrevious()) return false;
  if (board != nullptr) board->reboot();   // does not return on-device
  return true;
}

// Console trace for boot verdicts. Host builds have no Serial; the native
// suite asserts the same transitions directly, so this is a no-op there.
static void otaLog(const char* line) {
#if defined(ARDUINO)
  Serial.println(line);
#else
  (void)line;
#endif
}

// --------------------------------------------------------------- session

OtaUpdate::OtaUpdate() = default;
OtaUpdate::~OtaUpdate() {
  resetSession();
  free(_stream_buf);
  free(_stream_plain);
  _stream_buf = nullptr;
  _stream_plain = nullptr;
}
void OtaUpdate::begin(FILESYSTEM* fs, BatteryGate* gate, mesh::MainBoard* board, const char* firmware_version, mesh::RNG* rng) {
  _fs = fs;
  _gate = gate;
  _board = board;
  _rng = rng;
  _version = firmware_version ? firmware_version : "";

#if defined(ESP32)
  if (_io == nullptr) _io = new Esp32SlotIo();   // lives for the board's lifetime
#elif defined(NRF52_OTA_QSPI)
  if (_io == nullptr) _io = new QspiSlotIo();   // lives for the board's lifetime
#elif defined(NRF52_OTA)
  if (_io == nullptr) _io = new NrfSlotIo();   // lives for the board's lifetime
#endif

  adoptPendVerdict();
}

// The marker means this boot of a freshly-applied image owes the board a
// verdict. Adopted by both entry points (earlyBootCheck before the radio
// starts, begin() for the paths that skip it).
bool OtaUpdate::adoptPendVerdict() {
  uint16_t nonce;
  if (!readPend(&nonce, nullptr)) return false;
#if defined(NRF52_OTA) || defined(NRF52_OTA_QSPI)
  // An orphan pend (power lost after the marker write but before the swap
  // job landed) must not owe a verdict. If the loader expects no new image,
  // clear it and stay on the old image.
  if (_io != nullptr && !_io->expectedRunning(nullptr, nullptr)) {
    deletePend();
    return false;
  }
#endif
  _health_pending = true;
  _health_nonce = nonce;
  return true;
}

void OtaUpdate::loop() {
  if (_health_checked) {
    // wrap-safe deadline test: passed once elapsed millis lands in the positive u32 half
    if (_health_pending && (uint32_t)(millis() - _health_deadline) < 0x80000000u) {
      rollbackToPrevious("health timeout");
    }
    return;
  }
  _health_checked = true;
  if (!_health_pending) return;

  if (sendHealthProbe()) {
    _health_sent = true;
    _health_deadline = millis() + kHealthTimeoutMs;
  } else {
    rollbackToPrevious("health probe not sent");
  }
}

void OtaUpdate::onTxResult(const mesh::Packet* pkt, bool ok) {
  if (!_health_pending || !_health_sent) return;
  if (pkt == nullptr || pkt->payload_len != OTA_HEALTH_LEN) return;
  if (pkt->payload[0] != OTA_MAGIC0 || pkt->payload[1] != OTA_MAGIC1 ||
      pkt->payload[2] != OTA_OP_NOP) {
    return;
  }
  if (le16(pkt->payload + 3) != _health_nonce) return;
  if (ok) {
    // The loader expects the running bytes to match the job it swapped. A
    // mismatch means the swap itself corrupted flash, so revert instead of
    // confirming a suspect image.
    if (_io != nullptr) {
      uint32_t exp_size = 0;
      uint8_t exp_sha[32] = {0};
      if (_io->expectedRunning(&exp_size, exp_sha)) {
        ensureRunningSha();
        if (exp_size != _running_len || memcmp(exp_sha, _running_sha, 32) != 0) {
          rollbackToPrevious("running hash mismatch");
          return;
        }
      }
      _io->confirmRunning();
    }
    deletePend();
    _health_pending = false;
  } else {
    rollbackToPrevious("health probe tx failed");
  }
}

void OtaUpdate::resetSession() {
  closeInflater();
  closeStream();
  if (_io != nullptr) _io->abortWrite();
  _state = State::Idle;
  _err = OTA_ERR_NONE;
  _size = 0;
  _written = 0;
  _expect = 1;
  _session_id = 0;
  _local_source = false;
  clearHeld();
}

void OtaUpdate::abortStaging(uint8_t err) {
  MESH_DEBUG_PRINTLN("ota: staging aborted (err=%u)", err);
  resetSession();
  _state = State::Error;
  _err = err;
}

void OtaUpdate::armSession(uint32_t size, const uint8_t sha[32]) {
  if (_io == nullptr) { _err = OTA_ERR_SLOT; return; }
  if (_gate != nullptr && _gate->isSuspended()) { _err = OTA_ERR_BATTERY; return; }
  if (size == 0 || size > _io->slotSize()) { _err = OTA_ERR_SLOT; return; }
  if (!_io->beginWrite(size)) { _err = OTA_ERR_IO; return; }
  _size = size;
  _written = 0;
  _expect = 1;
  clearHeld();
  _session_id = 0;
  if (_rng != nullptr) {
    _rng->random((uint8_t*)&_session_id, sizeof(_session_id));
    if (_session_id == 0) _session_id = 1;   // zero means "no session"
  }
  memcpy(_expected_sha, sha, 32);
  _state = State::Staging;
  _err = OTA_ERR_NONE;
}

bool OtaUpdate::batterySuspended() const {
  return _gate != nullptr && _gate->isSuspended();
}

uint32_t OtaUpdate::ownTargetId() const {
#if defined(OTA_PIO_ENV)
  static uint32_t id = 0;
  if (id == 0) {
    uint8_t hash[4];
    mesh::Utils::sha256(hash, 4, (const uint8_t*)OTA_PIO_ENV, (int)strlen(OTA_PIO_ENV));
    id = le32(hash);
  }
  return id;
#else
  return 0;
#endif
}

uint32_t OtaUpdate::features() const {
  if (_io == nullptr) return 0;
  uint32_t bits = OTA_FEAT_DELTA | OTA_FEAT_APPLY | OTA_FEAT_BLOCK_HASH |
                  OTA_FEAT_STAGED_HASH | OTA_FEAT_STATUS | OTA_FEAT_PING;
#ifdef OTA_HAS_ONLINE_FETCH
  bits |= OTA_FEAT_ONLINE_FETCH;
#endif
#ifdef OTA_HAS_WIFI_OTA
  bits |= OTA_FEAT_WIFI_OTA;
#endif
#ifdef OTA_HAS_BLE_OTA
  bits |= OTA_FEAT_BLE_OTA;
#endif
#if defined(OTA_HAS_WIFI_OTA) || defined(OTA_HAS_BLE_OTA)
  bits |= OTA_FEAT_OPS_QUERY;
#endif
#if OTA_SACK_DEPTH > 0
  bits |= OTA_FEAT_SACK;
#endif
#ifdef OTA_HAS_INFLATER
  bits |= OTA_FEAT_STREAM;  // needs an inflater (ESP32 ROM, host zlib, or
                            // the vendored uzlib on nRF52 OTA builds)
#endif
  return bits;
}

// The frozen 79-byte body shared verbatim by INFO_REPORT and STATUS_REPORT.
void OtaUpdate::writeIdentity(uint8_t* p, uint32_t feature_bits) {
  memset(p, 0, OTA_INFO_BODY);
  p[0] = OTA_WIRE_VERSION;
  putLe32(p + 1, ownTargetId());
  putLe32(p + 5, _io != nullptr ? _io->slotSize() : 0);
  putLe16(p + 9, OTA_MAX_LITERAL);
  putLe32(p + 11, feature_bits);
  const size_t vlen = strlen(_version);
  memcpy(p + OTA_INFO_RUNNING_VER_OFF, _version, vlen > 31 ? 31 : vlen);
  if (_io != nullptr) {
    ensureRunningSha();
    memcpy(p + OTA_INFO_RUNNING_SHA_OFF, _running_sha, 32);
  }
}

size_t OtaUpdate::buildInfoReport(uint8_t* out) {
  writeIdentity(out + 3, features());
  return finishReport(out, OTA_OP_INFO_REPORT, OTA_INFO_BODY);
}

size_t OtaUpdate::buildStatusReport(uint8_t* out) {
  uint8_t* p = out + 3;
  memset(p, 0, OTA_STATUS_BODY_FIXED);   // the TLV block is empty today
  writeIdentity(p, features());
  putLe32(p + OTA_STATUS_SESSION_OFF, _session_id);
  p[OTA_STATUS_STATE_OFF] =
      _io == nullptr ? OTA_STATE_UNSUPPORTED : (uint8_t)_state;
  p[OTA_STATUS_ERR_OFF] = _err;
  putLe32(p + OTA_STATUS_SIZE_OFF, _size);
  putLe32(p + OTA_STATUS_WRITTEN_OFF, _written);
  putLe16(p + OTA_STATUS_EXPECT_OFF, _expect);
#if defined(OTA_HAS_UZLIB_INFLATER)
  // 4 KiB-window DEFLATE only (see OTA_CODEC_DEFLATE_4K): deliberately
  // not the 32 KiB bit, so an older app keeps sending raw literals to
  // these nodes instead of streams this ring would have to refuse.
  p[OTA_STATUS_CODECS_OFF] =
      _io == nullptr ? 0 : (OTA_CODEC_LZ124 | OTA_CODEC_DEFLATE_4K);
#else
  p[OTA_STATUS_CODECS_OFF] =
      _io == nullptr ? 0 : (OTA_CODEC_DEFLATE | OTA_CODEC_LZ124);
#endif
  putLe16(p + OTA_STATUS_EXT_LEN_OFF, 0);
  return finishReport(out, OTA_OP_STATUS_REPORT, OTA_STATUS_BODY_FIXED);
}

uint32_t OtaUpdate::ensureRunningLength() {
  if (_running_len_valid) return _running_len;
  _running_len_valid = true;
  // The digest of the hashed bytes is the length the app sees in its .bin.
  // ensureRunningSha() computes both in one pass over flash.
  ensureRunningSha();
  return _running_len;
}

size_t OtaUpdate::buildHashReport(bool staged, uint8_t report_op,
                                  const uint8_t* body, uint16_t body_len, uint8_t* out) {
  if (body == nullptr || body_len < 1 || out == nullptr) return 0;
  const uint8_t count = body[0];
  // Reject malformed queries before touching the reply buffer.
  if (count == 0 ? body_len != 1
                  : count > OTA_HASH_MAX_RANGES || body_len != (uint16_t)(1 + 8 * count)) {
    return 0;
  }
  // Only bytes that exist can be hashed: the running image's length, or the
  // staged slot's written prefix (the rest of the slot is erase-filled).
  const uint32_t available = staged ? _written : ensureRunningLength();
  uint8_t* p = out + 3;
  memset(p, 0, OTA_HASH_RANGE_BODY(OTA_HASH_MAX_RANGES));
  putLe32(p, available);
  p[4] = count;

  if (count == 0) {
    // Metadata query: fixed segment table (six slots, unused ones zero) plus
    // the whole-image hash. One round trip gives the app everything it needs
    // to align segments and detect an identical image. Only the running image
    // has a segment table; staged bytes are a prefix that may not hold a whole
    // image header yet.
    uint8_t seg_count = 0;
    if (!staged && _io != nullptr && available > 0) {
      uint8_t h[24];
      if (slotRead(_io, false, 0, h, sizeof(h)) && h[0] == 0xE9 && h[1] >= 1 && h[1] <= 16) {
        uint32_t off = sizeof(h);
        for (uint8_t i = 0; i < h[1] && seg_count < OTA_HASH_MAX_SEGS; i++) {
          uint8_t seg[8];
          if (!slotRead(_io, false, off, seg, sizeof(seg))) break;
          const uint32_t len = le32(seg + 4);
          const uint32_t payload_off = off + 8;
          if ((uint64_t)payload_off + len > available) break;
          uint8_t* s = &p[6 + seg_count * 8];
          putLe32(s, payload_off);
          putLe32(s + 4, len);
          seg_count++;
          off = payload_off + len;
          off = (off + 3) & ~3u;
          if (off >= available) break;
        }
      }
    }
    p[5] = seg_count;             // p[4] stays count == 0 (metadata marker)
    uint8_t* sha = p + 6 + OTA_HASH_MAX_SEGS * 8;
    if (staged) {
      // A zeroed hash means the staged bytes could not be read (or none yet).
      uint8_t staged_hash[OTA_HASH_LEN] = {0};
      if (_io != nullptr && available > 0 &&
          hashSlot(_io, true, 0, available, staged_hash)) {
        memcpy(sha, staged_hash, OTA_HASH_LEN);
      }
    } else {
      ensureRunningSha();
      memcpy(sha, _running_sha, OTA_HASH_LEN);
    }
    return finishReport(out, report_op, OTA_HASH_META_BODY);
  }

  for (uint8_t i = 0; i < count; i++) {
    const uint8_t* r = body + 1 + i * 8;
    const uint32_t off = le32(r);
    const uint32_t len = le32(r + 4);
    uint8_t* dst = &p[5 + i * (4 + 1 + OTA_HASH_LEN)];
    putLe32(dst, off);
    uint8_t status = 0;
    if (_io == nullptr || available == 0) {
      status = 3;                         // no readable image
    } else if ((off & (OTA_HASH_ALIGN - 1)) != 0 ||
               (len != 0 && ((len & (OTA_HASH_ALIGN - 1)) != 0 ||
                              len > OTA_HASH_MAX_RANGE))) {
      status = 3;                         // alignment / length rejected
    } else {
      uint32_t n = len;
      if (len == 0 && off <= available) n = available - off;
      if (off > available || n > available - off) {
        status = 1;                       // out of bounds
      } else if (!hashSlot(_io, staged, off, n, dst + 5)) {
        status = 2;                       // flash read failed
      }
    }
    dst[4] = status;
  }
  return finishReport(out, report_op, OTA_HASH_RANGE_BODY(count));
}

size_t OtaUpdate::buildBlockHashReport(const uint8_t* body, uint16_t body_len, uint8_t* out) {
  return buildHashReport(false, OTA_OP_BLOCK_HASH_REPORT, body, body_len, out);
}

size_t OtaUpdate::buildStagedHashReport(const uint8_t* body, uint16_t body_len, uint8_t* out) {
  return buildHashReport(true, OTA_OP_STAGED_HASH_REPORT, body, body_len, out);
}

size_t OtaUpdate::buildFindReport(const uint8_t* body, uint16_t body_len, uint8_t* out) {
  if (body == nullptr || body_len < 13 || _io == nullptr) return 0;
  const uint32_t len = le32(body);
  const uint32_t start = le32(body + 4);
  const uint32_t end = le32(body + 8);
  const uint8_t count = body[12];
  const uint32_t running_len = ensureRunningLength();
  if (count == 0 || count > OTA_FIND_MAX_BLOCKS) return 0;
  if (body_len < (uint16_t)(13 + 8 * count)) return 0;
  if (len == 0 || len % OTA_HASH_ALIGN != 0 || len > OTA_HASH_MAX_RANGE ||
      start % OTA_HASH_ALIGN != 0 || end % OTA_HASH_ALIGN != 0 ||
      start > end || end > running_len) return 0;

  uint64_t want[OTA_FIND_MAX_BLOCKS];
  for (uint8_t i = 0; i < count; i++) {
    const uint8_t* p = body + 13 + i * 8;
    want[i] = (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
  }

  // Each block gets a fixed 1+hits*4 record in the reply buffer; the scan
  // fills the offsets in place and a final pass compacts away unused slots.
  // No separate hit-count, hit-offset or report buffers are needed.
  constexpr size_t record = 1 + OTA_FIND_HITS_PER * 4;
  uint8_t* slot = out + 4;
  memset(slot, 0, count * record);
  uint8_t remaining = count;

  // Same polynomial as the app's delta matcher. Slide once across the window
  // and compare every fingerprint at each offset; this keeps a 12-block query
  // to one flash scan.
  static const uint64_t kPrime = 0x00000100000001B3ull;
  // One esp_partition_read per 4-byte step costs ~60 ms/KB on ESP32 and made
  // a 128 KB query miss the client's 10 s timeout. Refill a read-ahead buffer
  // in bulk; the rolling window itself stays circular in RAM.
  constexpr uint32_t kReadChunk = 1024;    // multiple of OTA_HASH_ALIGN
  uint8_t* buf = (uint8_t*)malloc(len);
  uint8_t* ahead = (uint8_t*)malloc(kReadChunk);
  if (buf == nullptr || ahead == nullptr) {
    free(buf); free(ahead); return 0;
  }
  if (!slotRead(_io, false, start, buf, len)) {
    free(buf); free(ahead); return 0;
  }
  uint64_t h = 0;
  for (uint32_t i = 0; i < len; i++) h = h * kPrime + buf[i];
  uint64_t pow = 1, base = kPrime;
  for (uint32_t e = len - 1; e; e >>= 1) {   // P^(len-1), mod 2^64
    if (e & 1) pow *= base;
    base *= base;
  }

  // Circular window: each step overwrites the four oldest bytes, so sliding
  // costs four writes instead of shifting the whole block. Incoming bytes are
  // served from the read-ahead buffer, refilled a chunk at a time.
  uint32_t head = 0;
  uint32_t aheadPos = 0, aheadLen = 0;
  uint32_t nextRead = start + len;
  uint32_t next_service = start + 64u * 1024u;
  for (uint32_t off = start; off + len <= end && remaining > 0;
       off += OTA_HASH_ALIGN) {
    if (off >= next_service) {
      otaServiceWatchdog();
      next_service = off + 64u * 1024u;
    }
    for (uint8_t i = 0; i < count; i++) {
      uint8_t* rec = slot + i * record;
      if (h != want[i] || rec[0] >= OTA_FIND_HITS_PER) continue;
      putLe32(rec + 1 + 4 * rec[0], off);
      if (++rec[0] == OTA_FIND_HITS_PER) remaining--;
    }
    if (remaining == 0 || off + OTA_HASH_ALIGN + len > end) break;
    bool refilled = true;
    for (uint8_t k = 0; k < OTA_HASH_ALIGN; k++) {
      if (aheadPos == aheadLen) {
        uint32_t avail = end - nextRead;
        if (avail < OTA_HASH_ALIGN) { refilled = false; break; }
        uint32_t want = avail > kReadChunk ? kReadChunk : avail;
        if (!slotRead(_io, false, nextRead, ahead, want)) {
          refilled = false; break;
        }
        aheadLen = want;
        aheadPos = 0;
        nextRead += want;
      }
      uint8_t b = ahead[aheadPos++];
      h = (h - (uint64_t)buf[head] * pow) * kPrime + b;
      buf[head] = b;
      if (++head == len) head = 0;
    }
    if (!refilled) break;
  }
  free(buf); free(ahead);

  uint8_t* w = out + 4;
  for (uint8_t i = 0; i < count; i++) {
    const uint8_t* r = slot + i * record;
    const uint8_t hits = r[0];   // the memmove below can overwrite r[0]
    *w++ = hits;
    memmove(w, r + 1, 4 * hits);  // w never runs past r: in-place compaction
    w += 4 * hits;
  }
  out[3] = count;
  frameHeader(out, OTA_OP_BLOCK_FIND_REPORT);
  return sealFrame(out, (size_t)(w - out));
}

size_t OtaUpdate::onFrame(const uint8_t* frame, size_t n, uint8_t* report_out, size_t report_cap) {
  if (frame == nullptr || n < 5) return 0;   // magic(2) + op(1) + crc(2); ops carry a seq
  if (frame[0] != OTA_MAGIC0 || frame[1] != OTA_MAGIC1) return 0;
  if (crc16_ccitt(frame, n - 2) != le16(frame + n - 2)) return 0;   // bad CRC: drop

  const uint8_t op = frame[2];

  // OP_INFO/OP_STATUS/OP_PING are the read-only handshake and diagnostics:
  // answered in every state, no arm required, tolerant of a body. None of them
  // touches flash or the session.
  if (op == OTA_OP_INFO) {
    if (report_out == nullptr || report_cap < OTA_INFO_REPORT_LEN) return 0;
    return buildInfoReport(report_out);
  }
  if (op == OTA_OP_STATUS) {
    if (report_out == nullptr || report_cap < OTA_STATUS_REPORT_MAX) return 0;
    return buildStatusReport(report_out);
  }
  if (op == OTA_OP_PING) {
    const size_t body_len = n - 5;   // n >= 5 is guaranteed above; minus CRC
    if (body_len < 1 || body_len > OTA_PING_MAX) return 0;
    if (report_out == nullptr || report_cap < 3 + body_len + 2) return 0;
    memcpy(report_out + 3, frame + 3, body_len);
    return finishReport(report_out, OTA_OP_PING_REPORT, body_len);
  }

  if (_io == nullptr) return 0;   // not an ESP32 (or slot lookup failed): inert

  // Read-only hash oracles: answered in every state, never write flash. The
  // two ops share one encoder and differ only in which slot they read.
  if (op == OTA_OP_BLOCK_HASH || op == OTA_OP_STAGED_HASH) {
    if (report_out == nullptr || report_cap < OTA_HASH_REPORT_MAX) return 0;
    return op == OTA_OP_STAGED_HASH
        ? buildStagedHashReport(frame + 3, (uint16_t)(n - 5), report_out)
        : buildBlockHashReport(frame + 3, (uint16_t)(n - 5), report_out);
  }
  if (op == OTA_OP_BLOCK_FIND) {
    if (report_out == nullptr || report_cap < OTA_FIND_REPORT_MAX) return 0;
    return buildFindReport(frame + 3, (uint16_t)(n - 5), report_out);
  }

  // Ops that never arrive as a request, plus anything we do not implement:
  // dropped silently so a future app can add ops without breaking this node.
  if (op == OTA_OP_NOP || op == OTA_OP_REPORT || op == OTA_OP_INFO_REPORT ||
      op == OTA_OP_STAGED_HASH_REPORT || op == OTA_OP_STATUS_REPORT ||
      op == OTA_OP_PING_REPORT || op == OTA_OP_SACK_REPORT) return 0;

  // A local download owns this session. Refuse every stream op, including
  // OP_START, so a pending LoRa arm cannot overwrite the image being written.
  if (_local_source) return 0;

  if (op == OTA_OP_ASK) {
    if (!stagingArmed()) return 0;
    if (n != 5) return 0;   // OP_ASK carries no body
    if (report_out == nullptr || report_cap < 7) return 0;
    sendReport(report_out);
    return 7;
  }
#if OTA_SACK_DEPTH > 0
  if (op == OTA_OP_ASK_SACK) {
    if (!stagingArmed()) return 0;
    if (n != 5) return 0;   // OP_ASK_SACK carries no body
    if (report_out == nullptr || report_cap < OTA_SACK_REPORT_LEN) return 0;
    return buildSackReport(report_out);
  }
#endif

  // An op frame carries a seq word; anything shorter cannot be one and is
  // dropped rather than read past its end.
  if (n < OTA_FRAME_OVERHEAD) return 0;
  const uint16_t seq = le16(frame + 3);
  const uint8_t* body = frame + 5;
  const uint16_t body_len = (uint16_t)(n - OTA_FRAME_OVERHEAD);

  switch (op) {
    case OTA_OP_START:
      if (seq != 0) return 0;          // OP_START is always seq 0
      handleStart(body, body_len);
      return 0;
    default:
      break;
  }
  // Only a live staging session takes ops: a verified (Ready) image is never
  // written to again, so a stray op or a retransmitted OP_END is a no-op
  // rather than something that could scrap a finished transfer.
  if (_state != State::Staging) return 0;
  if (seq != _expect) {
    // Ahead of a gap: hold it if selective ack is built in, else drop it. A
    // seq at or behind _expect is a duplicate of an applied op.
    holdOp(seq, op, body, body_len);
    return 0;
  }

  applyInOrder(body, body_len, op);
  return 0;
}

void OtaUpdate::applyInOrder(const uint8_t* body, uint16_t body_len, uint8_t op) {
  applyOp(body, body_len, op);
  if (_state != State::Error) _expect++;   // Ready (OP_END) and Staging both advance
#if OTA_SACK_DEPTH > 0
  // Drain what this op unblocked. Each held op goes through the same applyOp
  // path in seq order, so the flash sees exactly the in-order stream. A failed
  // op (Error) or the verified end (Ready) stops the drain; resetSession()
  // has then emptied the buffer or the session takes no more ops.
  while (_state == State::Staging) {
    HeldOp& h = _held[_expect % OTA_SACK_DEPTH];
    if (!h.used || h.seq != _expect) break;
    h.used = false;   // freed before use: applyOp may reset the session
    applyOp(h.body, h.len, h.op);
    if (_state != State::Error) _expect++;
  }
#endif
}

bool OtaUpdate::holdOp(uint16_t seq, uint8_t op, const uint8_t* body, uint16_t body_len) {
#if OTA_SACK_DEPTH > 0
  const uint16_t ahead = (uint16_t)(seq - _expect);   // wraps for seqs behind _expect
  if (ahead == 0 || ahead > OTA_SACK_DEPTH) return false;
  // Only the stream ops the in-order path knows; anything else would abort the
  // session there, and must not be kept around to do it later. The compressed
  // ops are held only where an inflater exists to apply them.
  if (op != OTA_OP_COPY && op != OTA_OP_LITERAL && op != OTA_OP_END) {
#ifdef OTA_HAS_INFLATER
    if (op != OTA_OP_LITERAL_Z && op != OTA_OP_STREAM_CHUNK) return false;
#else
    return false;
#endif
  }
  if (body_len > sizeof(_held[0].body)) return false;
  // A re-send of a seq already held overwrites it (last wins): a held op has
  // applied nothing yet, so the newest copy is the sender's current intent.
  HeldOp& h = _held[seq % OTA_SACK_DEPTH];
  h.used = true;
  h.op = op;
  h.seq = seq;
  h.len = body_len;
  memcpy(h.body, body, body_len);
  return true;
#else
  (void)seq; (void)op; (void)body; (void)body_len;
  return false;
#endif
}

void OtaUpdate::clearHeld() {
#if OTA_SACK_DEPTH > 0
  for (auto& h : _held) h.used = false;
#endif
}

size_t OtaUpdate::buildSackReport(uint8_t* out) {
  uint8_t* p = out + 3;
  putLe16(p, _expect);
  uint32_t held = 0;
#if OTA_SACK_DEPTH > 0
  for (uint16_t i = 0; i < OTA_SACK_DEPTH; i++) {
    const uint16_t seq = (uint16_t)(_expect + 1 + i);
    const HeldOp& h = _held[seq % OTA_SACK_DEPTH];
    if (h.used && h.seq == seq) held |= (uint32_t)1 << i;
  }
#endif
  putLe32(p + 2, held);
  p[6] = (uint8_t)OTA_SACK_DEPTH;
  return finishReport(out, OTA_OP_SACK_REPORT, 7);
}

void OtaUpdate::handleStart(const uint8_t* body, uint16_t len) {
  // A busy session keeps its place: a stray OP_START never disturbs a
  // transfer that is in progress or already verified.
  if (_state == State::Staging || _state == State::Ready) return;
  // From here the session is Idle or Error; a refusal records why and leaves
  // the state alone (the operator sees `err=` until the next successful arm).
  if (len != OTA_OP_START_MIN) { _err = OTA_ERR_BOUNDS; return; }
  uint32_t size = le32(body);
  const uint8_t* sha = body + 4;
  uint32_t target_id = le32(body + 36);
  const uint8_t* token = body + 40;
  if (target_id != ownTargetId()) { _err = OTA_ERR_TARGET; return; }

  // The armed contract decides: single-use, time-boxed, bound to {size, sha256}
  if (!_pending.valid) { _err = OTA_ERR_TOKEN; return; }
  if ((uint32_t)(millis() - _pending.expires_at) < 0x80000000u) {   // expired
    clearPending();
    _err = OTA_ERR_TOKEN;
    return;
  }
  if (_pending.size != size || memcmp(_pending.sha, sha, 32) != 0 ||
      memcmp(_pending.token, token, 4) != 0) {
    _err = OTA_ERR_TOKEN;   // stranger: leave the pending arm intact
    return;
  }
  clearPending();           // consumed by this arm
  resetSession();           // a failed (Error) session is replaced; Idle is a no-op
  armSession(size, sha);
}

void OtaUpdate::applyOp(const uint8_t* body, uint16_t body_len, uint8_t op) {
  switch (op) {
    case OTA_OP_COPY:
      if (_inflater != nullptr || _stream_open) { abortStaging(OTA_ERR_COMPRESS); return; }
      if (body_len != 6) { abortStaging(OTA_ERR_BOUNDS); return; }
      applyCopy(le32(body), le16(body + 4));
      return;
    case OTA_OP_LITERAL: {
      if (_inflater != nullptr || _stream_open) { abortStaging(OTA_ERR_COMPRESS); return; }
      if (body_len < 2) { abortStaging(OTA_ERR_BOUNDS); return; }
      uint16_t dlen = le16(body);
      if (body_len != (uint16_t)(2 + dlen)) { abortStaging(OTA_ERR_BOUNDS); return; }
      applyLiteral(body + 2, dlen);
      return;
    }
    case OTA_OP_LITERAL_Z:
      applyLiteralZ(body, body_len);
      return;
    case OTA_OP_STREAM_CHUNK:
      applyStreamChunk(body, body_len);
      return;
    case OTA_OP_END:
      if (_inflater != nullptr || _stream_open) { abortStaging(OTA_ERR_COMPRESS); return; }
      if (body_len != 0) { abortStaging(OTA_ERR_BOUNDS); return; }
      if (_written != _size) { abortStaging(OTA_ERR_BOUNDS); return; }
      {
        uint8_t sha[32];
        if (!hashSlot(_io, /*staged=*/true, 0, _size, sha) || memcmp(sha, _expected_sha, 32) != 0) {
          abortStaging(OTA_ERR_SHA);
          return;
        }
        otaServiceWatchdog();
        if (!_io->endWrite()) { abortStaging(OTA_ERR_END); return; }
      }
      _state = State::Ready;
      clearHeld();   // ops held past END have no session left to drain into
      return;
    default:
      abortStaging(OTA_ERR_BOUNDS);   // unknown op in the stream
      return;
  }
}

void OtaUpdate::applyCopy(uint32_t base_off, uint16_t len) {
  if ((uint64_t)base_off + len > _io->sourceSize() || (uint64_t)_written + len > _size) {
    abortStaging(OTA_ERR_BOUNDS);
    return;
  }
  uint8_t buf[256];
  uint32_t off = 0;
  while (off < len) {
    size_t n = (size_t)(len - off) < sizeof(buf) ? (size_t)(len - off) : sizeof(buf);
    if (!_io->readSource(base_off + off, buf, n)) { abortStaging(OTA_ERR_IO); return; }
    if (!_io->append(buf, n)) { abortStaging(OTA_ERR_IO); return; }
    off += (uint32_t)n;
  }
  _written += len;
}

void OtaUpdate::applyLiteral(const uint8_t* data, uint16_t len) {
  if ((uint64_t)_written + len > _size) { abortStaging(OTA_ERR_BOUNDS); return; }
  if (!_io->append(data, len)) { abortStaging(OTA_ERR_IO); return; }
  _written += len;
}

void OtaUpdate::closeInflater() {
  zFree(static_cast<ZInflater*>(_inflater));
  _inflater = nullptr;
  _zin_comp_total = 0;
  _zin_orig_total = 0;
  _zin_comp_left = 0;
}

bool OtaUpdate::zEmit(void* ctx, const uint8_t* data, size_t len) {
  auto* self = static_cast<OtaUpdate*>(ctx);
  if ((uint64_t)self->_written + len > self->_size) return false;
  if (!self->_io->append(data, len)) return false;
  self->_written += len;
  return true;
}

void OtaUpdate::applyLiteralZ(const uint8_t* body, uint16_t body_len) {
#ifndef OTA_HAS_INFLATER
  (void)body; (void)body_len;
  abortStaging(OTA_ERR_COMPRESS);   // no inflater on this build: refuse fast
  return;
#else
  if (_stream_open) { abortStaging(OTA_ERR_COMPRESS); return; }
  if (body_len < 8) { abortStaging(OTA_ERR_BOUNDS); return; }
  const uint32_t orig_len = le32(body);
  const uint16_t comp_total = le16(body + 4);
  const uint8_t flags = body[6];
  const uint16_t dlen = body_len - 7;
  // Codec 0 is raw DEFLATE, the only one implemented. A future app may propose
  // another id; this firmware refuses it instead of mis-decoding the stream.
  if (((flags & OTA_LZ_CODEC_MASK) >> OTA_LZ_CODEC_SHIFT) != 0) {
    abortStaging(OTA_ERR_COMPRESS);
    return;
  }
  if (dlen == 0 || dlen > OTA_LZ_MAX_DATA) {
    abortStaging(OTA_ERR_BOUNDS);
    return;
  }
  if ((flags & OTA_LZ_START) != 0 && (uint64_t)_written + orig_len > _size) {
    abortStaging(OTA_ERR_BOUNDS);
    return;
  }

  if (flags & OTA_LZ_START) {
    closeInflater();
    _inflater = zInit();
    if (_inflater == nullptr) { abortStaging(OTA_ERR_COMPRESS); return; }
    _zin_comp_total = comp_total;
    _zin_orig_total = orig_len;
    _zin_comp_left = comp_total;
    _zin_stream_start = _written;
  } else if (_inflater == nullptr || comp_total != _zin_comp_total ||
             orig_len != _zin_orig_total) {
    abortStaging(OTA_ERR_COMPRESS);
    return;
  }
  if (dlen > _zin_comp_left) { abortStaging(OTA_ERR_BOUNDS); return; }

  auto* z = static_cast<ZInflater*>(_inflater);
  if (!zFeed(z, body + 7, dlen, z->scratch, 32768,
             (flags & OTA_LZ_END) == 0 && dlen < _zin_comp_left,
             zEmit, this)) {
    abortStaging(OTA_ERR_COMPRESS);
    return;
  }
  _zin_comp_left -= dlen;
  if ((flags & OTA_LZ_END) != 0) {
    if (!z->done || _zin_comp_left != 0 ||
        _written - _zin_stream_start != _zin_orig_total) {
      abortStaging(OTA_ERR_COMPRESS);
      return;
    }
    closeInflater();
  }
#endif  // OTA_HAS_INFLATER
}

void OtaUpdate::closeStream() {
  _stream_open = false;
  _stream_comp_got = 0;
  _stream_comp_total = 0;
  _stream_orig_total = 0;
}

struct StreamEmitCtx {
  uint8_t* buf;
  uint32_t cap;
  uint32_t len;
};

bool OtaUpdate::streamEmit(void* ctx, const uint8_t* data, size_t len) {
  auto* e = static_cast<StreamEmitCtx*>(ctx);
  if (len > e->cap - e->len) return false;
  memcpy(e->buf + e->len, data, len);
  e->len += (uint32_t)len;
  return true;
}

void OtaUpdate::applyStreamChunk(const uint8_t* body, uint16_t body_len) {
#ifndef OTA_HAS_INFLATER
  (void)body; (void)body_len;
  abortStaging(OTA_ERR_COMPRESS);   // no inflater: refuse before buffering
  return;
#else
  if (_inflater != nullptr) { abortStaging(OTA_ERR_COMPRESS); return; }
  if (body_len < 8) { abortStaging(OTA_ERR_BOUNDS); return; }
  const uint32_t orig_len = le32(body);
  const uint16_t comp_total = le16(body + 4);
  const uint8_t flags = body[6];
  const uint16_t dlen = body_len - 7;
  // Same chunk contract as OP_LITERAL_Z: codec 0 (raw DEFLATE) only, data
  // within the per-chunk cap, totals consistent across the block's chunks.
  if (((flags & OTA_LZ_CODEC_MASK) >> OTA_LZ_CODEC_SHIFT) != 0) {
    abortStaging(OTA_ERR_COMPRESS);
    return;
  }
  if (dlen == 0 || dlen > OTA_LZ_MAX_DATA) {
    abortStaging(OTA_ERR_BOUNDS);
    return;
  }
  if (flags & OTA_LZ_START) {
    if (_stream_open) { abortStaging(OTA_ERR_COMPRESS); return; }
    if (orig_len == 0 || orig_len > OTA_STREAM_BLOCK_MAX ||
        comp_total == 0 || comp_total > OTA_STREAM_COMP_CAP) {
      abortStaging(OTA_ERR_BOUNDS);
      return;
    }
    if (_stream_buf == nullptr) {
      _stream_buf = (uint8_t*)malloc(OTA_STREAM_COMP_CAP);
      _stream_plain = (uint8_t*)malloc(OTA_STREAM_BLOCK_MAX);
      if (_stream_buf == nullptr || _stream_plain == nullptr) {
        free(_stream_buf);
        free(_stream_plain);
        _stream_buf = nullptr;
        _stream_plain = nullptr;
        abortStaging(OTA_ERR_COMPRESS);
        return;
      }
    }
    _stream_open = true;
    _stream_comp_got = 0;
    _stream_comp_total = comp_total;
    _stream_orig_total = orig_len;
  } else if (!_stream_open || comp_total != _stream_comp_total ||
             orig_len != _stream_orig_total) {
    abortStaging(OTA_ERR_COMPRESS);
    return;
  }
  if (dlen > _stream_comp_total - _stream_comp_got) {
    abortStaging(OTA_ERR_BOUNDS);
    return;
  }
  memcpy(_stream_buf + _stream_comp_got, body + 7, dlen);
  _stream_comp_got += dlen;
  if ((flags & OTA_LZ_END) == 0) return;
  if (_stream_comp_got != _stream_comp_total) {
    abortStaging(OTA_ERR_COMPRESS);
    return;
  }
  // Block complete: inflate into RAM, then apply its tokens. Nothing has
  // been written for this block yet, so a bad block scraps cleanly.
  auto* z = zInit();
  if (z == nullptr) { abortStaging(OTA_ERR_COMPRESS); return; }
  StreamEmitCtx ctx{_stream_plain, OTA_STREAM_BLOCK_MAX, 0};
  const bool fed = zFeed(z, _stream_buf, _stream_comp_got, z->scratch, 32768,
                        false, streamEmit, &ctx);
  const bool done = z->done;
  zFree(z);
  if (!fed || !done || ctx.len != _stream_orig_total) {
    abortStaging(OTA_ERR_COMPRESS);
    return;
  }
  closeStream();  // the block is consumed; its tokens apply below
  applyStreamBlock(_stream_plain, ctx.len);
#endif  // OTA_HAS_INFLATER
}

void OtaUpdate::applyStreamBlock(const uint8_t* plain, uint32_t len) {
  uint32_t at = 0;
  uint32_t next_service = _written + 64u * 1024u;
  while (at < len) {
    if (_state != State::Staging) return;  // a token aborted the apply
    const uint8_t tok = plain[at];
    if (tok == OTA_TOK_COPY) {
      if (len - at < 7) { abortStaging(OTA_ERR_BOUNDS); return; }
      applyCopy(le32(plain + at + 1), le16(plain + at + 5));
      at += 7;
    } else if (tok == OTA_TOK_PATCH) {
      if (len - at < 8) { abortStaging(OTA_ERR_BOUNDS); return; }
      const uint32_t off = le32(plain + at + 1);
      const uint16_t tlen = le16(plain + at + 5);
      const uint8_t rc = plain[at + 7];
      const uint32_t consumed =
          applyPatch(off, tlen, plain + at + 8, len - at - 8, rc);
      if (_state != State::Staging) return;
      at += 8 + consumed;
    } else if (tok == OTA_TOK_LIT) {
      if (len - at < 3) { abortStaging(OTA_ERR_BOUNDS); return; }
      const uint16_t tlen = le16(plain + at + 1);
      if (tlen == 0 || len - at < 3u + tlen) {
        abortStaging(OTA_ERR_BOUNDS);
        return;
      }
      applyLiteral(plain + at + 3, tlen);
      at += 3 + tlen;
    } else {
      abortStaging(OTA_ERR_BOUNDS);  // unknown token in the stream
      return;
    }
    if (_written >= next_service) {
      otaServiceWatchdog();
      next_service = _written + 64u * 1024u;
    }
  }
}

uint32_t OtaUpdate::applyPatch(uint32_t base_off, uint16_t len,
                               const uint8_t* runs, uint32_t runs_avail,
                               uint8_t run_count) {
  if ((uint64_t)base_off + len > _io->sourceSize() ||
      (uint64_t)_written + len > _size) {
    abortStaging(OTA_ERR_BOUNDS);
    return 0;
  }
  // Validate every run before writing any of the token: runs are sorted by
  // pos, non-overlapping, inside the token, and their bytes are present.
  uint32_t at = 0;
  uint32_t prev_end = 0;
  for (uint32_t i = 0; i < run_count; i++) {
    if (runs_avail - at < 4) { abortStaging(OTA_ERR_BOUNDS); return 0; }
    const uint16_t pos = le16(runs + at);
    const uint16_t rlen = le16(runs + at + 2);
    if (rlen == 0 || pos < prev_end || (uint32_t)pos + rlen > len ||
        runs_avail - at < 4u + rlen) {
      abortStaging(OTA_ERR_BOUNDS);
      return 0;
    }
    prev_end = pos + rlen;
    at += 4 + rlen;
  }
  // Apply: base segments between runs, run bytes in place.
  uint32_t cursor = 0;
  at = 0;
  for (uint32_t i = 0; i < run_count; i++) {
    const uint16_t pos = le16(runs + at);
    const uint16_t rlen = le16(runs + at + 2);
    if (pos > cursor) applyCopy(base_off + cursor, pos - cursor);
    if (_state != State::Staging) return 0;
    applyLiteral(runs + at + 4, rlen);
    if (_state != State::Staging) return 0;
    cursor = pos + rlen;
    at += 4 + rlen;
  }
  if (cursor < len) applyCopy(base_off + cursor, len - cursor);
  return at;
}

void OtaUpdate::sendReport(uint8_t* out) {
  frameHeader(out, OTA_OP_REPORT);
  putLe16(out + 3, _expect);
  sealFrame(out, 5);
}

bool OtaUpdate::sendHealthProbe() {
  uint8_t p[OTA_HEALTH_LEN];
  frameHeader(p, OTA_OP_NOP);
  putLe16(p + 3, _health_nonce);
  sealFrame(p, OTA_HEALTH_LEN - 2);
  return _send != nullptr && _send(_send_ctx, p, sizeof(p));
}

// ------------------------------------------------------------------ /ota_pend

#define OTA_PEND_MAGIC   "OTAP"
// magic(4) attempts(1) nonce(2) crc16(2)
#define OTA_PEND_SIZE    9

bool OtaUpdate::writePend() {
  if (_fs == nullptr || _rng == nullptr) return false;   // no nonce, no marker
  uint8_t nb[2];
  _rng->random(nb, 2);
  uint16_t nonce = (uint16_t)nb[0] | ((uint16_t)nb[1] << 8);
  if (!writePendRecord(0 /* attempts */, nonce)) return false;
  // Read the marker back before the reboot: a write that silently landed
  // nothing is the one failure that would strand a fresh image with no
  // verdict owed.
  uint16_t back;
  return readPend(&back, nullptr) && back == nonce;
}

// Write the whole marker record (magic, attempts, nonce, CRC). A short write
// removes it: a torn marker is not a verdict.
bool OtaUpdate::writePendRecord(uint8_t attempts, uint16_t nonce) {
  uint8_t rec[OTA_PEND_SIZE];
  memcpy(rec, OTA_PEND_MAGIC, 4);
  rec[4] = attempts;
  rec[5] = (uint8_t)(nonce & 0xFF);
  rec[6] = (uint8_t)(nonce >> 8);
  uint16_t crc = crc16_ccitt(rec, OTA_PEND_SIZE - 2);
  rec[7] = (uint8_t)(crc & 0xFF);
  rec[8] = (uint8_t)(crc >> 8);

  File f = fsOpenWrite(_fs, OTA_PEND_FILE);
  if (!f) return false;
  size_t n = f.write(rec, sizeof(rec));
  f.flush();
  f.close();
  if (n != sizeof(rec)) {
    _fs->remove(OTA_PEND_FILE);
    return false;
  }
  return true;
}

bool OtaUpdate::readPend(uint16_t* nonce, uint8_t* attempts) {
  if (_fs == nullptr || !_fs->exists(OTA_PEND_FILE)) return false;
  File f = fsOpenRead(_fs, OTA_PEND_FILE);
  if (!f) return false;
  uint8_t rec[OTA_PEND_SIZE];
  const size_t n = f.read(rec, sizeof(rec));
  f.close();
  if (n != OTA_PEND_SIZE) return false;
  if (memcmp(rec, OTA_PEND_MAGIC, 4) != 0) return false;
  const uint16_t stored = (uint16_t)rec[7] | ((uint16_t)rec[8] << 8);
  if (crc16_ccitt(rec, OTA_PEND_SIZE - 2) != stored) return false;
  if (nonce != nullptr) *nonce = (uint16_t)rec[5] | ((uint16_t)rec[6] << 8);
  if (attempts != nullptr) *attempts = rec[4];
  return true;
}

/// Record one more boot of the freshly-applied image. Returns the attempt
/// number, or 0 when the marker is unreadable (nothing is owed then).
uint8_t OtaUpdate::bumpPendAttempts() {
  uint16_t nonce;
  uint8_t attempts;
  if (!readPend(&nonce, &attempts)) return 0;
  attempts++;
  if (!writePendRecord(attempts, nonce)) otaLog("OTA boot verdict: marker rewrite failed");
  return attempts;
}

/// Boot-time verdict, called before the radio or the mesh are started.
///
/// The probe needs a working radio, so an image that hangs or crashes before
/// `loop()` reaches the probe can never fail it — and because the marker
/// persists, every boot would retry the same image, forever. Counting the
/// attempts here (no radio, no mesh) turns that boot loop into a rollback
/// after OTA_HEALTH_MAX_ATTEMPTS boots.
void OtaUpdate::earlyBootCheck(FILESYSTEM* fs, mesh::MainBoard* board) {
  if (fs == nullptr || board == nullptr) return;
  if (_fs == nullptr) _fs = fs;
  _board = board;
#if defined(ESP32)
  if (_io == nullptr) _io = new Esp32SlotIo();
#elif defined(NRF52_OTA_QSPI)
  if (_io == nullptr) _io = new QspiSlotIo();
#elif defined(NRF52_OTA)
  if (_io == nullptr) _io = new NrfSlotIo();
#endif
  uint8_t attempts = bumpPendAttempts();
  if (attempts == 0) return;                     // nothing owed
  // Remember the verdict so a fatal start-up failure can act on it without
  // waiting for loop(): begin() has not run yet.
  adoptPendVerdict();
  // Visible on the console: a boot verdict is rare, and when a fresh image is
  // being judged this is the only progress the operator can see.
  {
    char line[64];
    snprintf(line, sizeof(line), "OTA boot verdict: attempt %u of %u",
             (unsigned)attempts, (unsigned)OTA_HEALTH_MAX_ATTEMPTS);
    otaLog(line);
  }
  if (attempts > OTA_HEALTH_MAX_ATTEMPTS) {
    rollbackToPrevious("health attempts exhausted");
  }
}

/// The radio did not initialise. On a freshly-applied image that is a failed
/// verdict, so flip back now: `halt()` would strand the node until someone
/// power-cycled it OTA_HEALTH_MAX_ATTEMPTS times.
bool OtaUpdate::radioInitFailed() {
  if (!_health_pending) return false;
  rollbackToPrevious("radio init failed");
  return true;
}

void OtaUpdate::deletePend() {
  if (_fs != nullptr && _fs->exists(OTA_PEND_FILE)) _fs->remove(OTA_PEND_FILE);
}

void OtaUpdate::rollbackToPrevious(const char* why) {
  MESH_DEBUG_PRINTLN("ota: %s; rolling back", why);
  {
    char line[80];
    snprintf(line, sizeof(line), "OTA rollback: %s", why);
    otaLog(line);
  }
  deletePend();                       // old image must not re-trigger a flip
  _health_pending = false;
  if (!flipToPreviousAndReboot(_io, _board)) otaLog("OTA rollback: boot flip failed");
}

// --------------------------------------------------------------------- CLI

void OtaUpdate::ensureRunningSha() {
  if (_running_sha_valid) return;
  _running_sha_valid = true;
  memset(_running_sha, 0, sizeof(_running_sha));
  if (_io != nullptr) hashRunningImage(_io, _running_sha, &_running_len);   // zeros: unknown
}

void OtaUpdate::formatStatus(char* reply, size_t reply_size) {
  if (_io == nullptr) {
    snprintf(reply, reply_size, "running=%s sha=0000000000000000 state=unsupported size=0 off=0 err=0",
             _version);
    return;
  }
  ensureRunningSha();
  const char* state_name = _state == State::Staging ? "staging"
      : _state == State::Ready ? "ready"
      : _state == State::Error ? "error" : "idle";
  snprintf(reply, reply_size,
           "running=%s sha=%02x%02x%02x%02x%02x%02x%02x%02x"
           " state=%s size=%lu off=%lu err=%u",
           _version, _running_sha[0], _running_sha[1], _running_sha[2], _running_sha[3],
           _running_sha[4], _running_sha[5], _running_sha[6], _running_sha[7],
           state_name, (unsigned long)_size, (unsigned long)_written, (unsigned)_err);
}

// The contract both staging sources must satisfy, kept in one place. The
// online caller passes no reply buffer and needs a real error code instead.
static void stageErr(uint8_t* out, uint8_t code) {
  if (out != nullptr) *out = code;
}

bool OtaUpdate::checkStageRequest(uint32_t size, const uint8_t sha[32],
                                  const char* ver, char* reply, uint8_t* err_out) {
  if (_io == nullptr) {
    stageErr(err_out, OTA_ERR_SLOT);
    cliSay(reply, cliErrUnsupported);
    return false;
  }
  if (_gate != nullptr && _gate->isSuspended()) {
    stageErr(err_out, OTA_ERR_BATTERY);
    cliSay(reply, cliErrBattery);
    return false;
  }
  if (size == 0 || size > 0x7FFFFFFFu) {
    stageErr(err_out, OTA_ERR_SLOT);
    cliSay(reply, cliErrRange);
    return false;
  }
  if (size > _io->slotSize()) {
    stageErr(err_out, OTA_ERR_SLOT);
    if (reply != nullptr) {
      strcpy(reply, cliErrRange);
    }
    return false;
  }
  if (sha == nullptr) {
    stageErr(err_out, OTA_ERR_SHA);
    cliSay(reply, cliErrSha);
    return false;
  }
  if (ver == nullptr || ver[0] == 0 || strlen(ver) > 63) {
    stageErr(err_out, OTA_ERR_BOUNDS);
    cliSay(reply, cliErrRange);
    return false;
  }
  return true;
}

bool OtaUpdate::stageCommand(const char* size_tok, const char* sha_tok, const char* ver_tok, char* reply) {
  long size;
  if (!parseIntRange(size_tok, 1, 0x7FFFFFFFL, &size)) {
    cliSay(reply, cliErrRange);
    return false;
  }
  uint8_t sha[32];
  if (sha_tok == nullptr || strlen(sha_tok) != 64 || !mesh::Utils::fromHex(sha, 32, sha_tok)) {
    cliSay(reply, cliErrSha);
    return false;
  }
  if (!checkStageRequest((uint32_t)size, sha, ver_tok, reply, nullptr)) return false;
  if (_rng == nullptr) {
    cliSay(reply, cliErrFailed);
    return false;
  }
  if (_local_source) {
    cliSay(reply, cliErrBusy);
    return false;
  }

  _pending.size = (uint32_t)size;
  memcpy(_pending.sha, sha, sizeof(sha));
  _rng->random(_pending.token, sizeof(_pending.token));
  _pending.expires_at = millis() + OTA_PENDING_TTL_MS;
  _pending.valid = true;
  // Arming a new image is the start of a new attempt: drop a failed session so
  // the operator (and the app) never has to `ota abort` an old error away. A
  // live transfer is left untouched.
  if (_state == State::Error) resetSession();
  snprintf(reply, CLI_REPLY_MAX, "OK - staging armed (size=%ld) token=%02x%02x%02x%02x",
           size, _pending.token[0], _pending.token[1], _pending.token[2], _pending.token[3]);
  return true;
}

bool OtaUpdate::beginLocalStage(uint32_t size, const uint8_t sha[32],
                                const char* ver, char* reply) {
  // A LoRa arm from an earlier `ota stage` must not survive into this session.
  clearPending();
  if (_local_source) {
    _err = OTA_ERR_BOUNDS;
    cliSay(reply, cliErrBusy);
    return false;
  }
  if (_state == State::Staging || _state == State::Ready) {
    _err = OTA_ERR_BOUNDS;
    cliSay(reply, cliErrBusy);
    return false;
  }
  uint8_t err = OTA_ERR_NONE;
  if (!checkStageRequest(size, sha, ver, reply, &err)) { _err = err; return false; }
  if (_state == State::Error) resetSession();
  armSession(size, sha);
  if (_state != State::Staging) return false;   // armSession recorded the reason
  _local_source = true;
  if (reply != nullptr) {
    snprintf(reply, CLI_REPLY_MAX, "OK - online stage armed (size=%lu)", (unsigned long)size);
  }
  return true;
}

bool OtaUpdate::appendLocalStage(const uint8_t* data, size_t len) {
  if (!_local_source || _state != State::Staging) {
    _err = OTA_ERR_BOUNDS;
    return false;
  }
  if (len == 0) return true;
  if ((uint64_t)_written + len > _size) { abortStaging(OTA_ERR_BOUNDS); return false; }
  if (!_io->append(data, len)) { abortStaging(OTA_ERR_IO); return false; }
  _written += (uint32_t)len;
  return true;
}

bool OtaUpdate::finishLocalStage(char* reply) {
  if (!_local_source || _state != State::Staging) return false;
  if (_written != _size) { abortStaging(OTA_ERR_BOUNDS); return false; }
  uint8_t digest[32];
  if (!hashSlot(_io, /*staged=*/true, 0, _size, digest) ||
      memcmp(digest, _expected_sha, 32) != 0) {
    abortStaging(OTA_ERR_SHA);
    return false;
  }
  otaServiceWatchdog();
  if (!_io->endWrite()) { abortStaging(OTA_ERR_END); return false; }
  _state = State::Ready;
  if (reply != nullptr) {
    snprintf(reply, CLI_REPLY_MAX, "OK - online image staged (size=%lu)", (unsigned long)_size);
  }
  return true;
}

void OtaUpdate::cancelLocalStage() {
  clearPending();
  if (!_local_source) return;
  resetSession();
}

void OtaUpdate::noteOnlineError(uint8_t err, char* reply) {
  clearPending();
  resetSession();
  _state = State::Error;
  _err = err;
  if (reply != nullptr) {
    strcpy(reply, cliErrFailed);
  }
}

bool OtaUpdate::applyCommand(char* reply) {
  if (_state != State::Ready) {
    cliSay(reply, cliErrState);
    return false;
  }
  if (!writePend()) {
    cliSay(reply, cliErrFailed);
    return false;
  }
  ensureRunningSha();
  if (!flipToStagedAndReboot(_io, _board, _size, _expected_sha, _running_len, _running_sha)) {
    deletePend();   // nothing booted: the marker would only owe a phantom verdict
    cliSay(reply, cliErrFailed);
    return false;
  }
  cliSay(reply, "OK - applied; rebooting");
  return true;
}

bool OtaUpdate::abortCommand(char* reply) {
  cancelLocalStage();
  resetSession();
  clearPending();
  cliSay(reply, "OK - aborted");
  return true;
}

bool OtaUpdate::rollbackCommand(char* reply) {
  // A swap job written mid staging would try to swap the running image with
  // a partial image. From Ready the staged slot holds the new image, so
  // rollback there would promote it instead of reverting. Abort first.
  if (_state == State::Staging || _state == State::Ready) {
    cliSay(reply, cliErrBusy);
    return false;
  }
  deletePend();                       // no health check pending on the other image
  if (!flipToPreviousAndReboot(_io, _board)) {
    cliSay(reply, cliErrFailed);
    return false;
  }
  cliSay(reply, "OK - rolling back; rebooting");
  return true;
}

void otaCLI(OtaUpdate& ota, const char* sub, char* reply) {
  char scratch[MAX_PACKET_PAYLOAD + 1];
  if (!cliPrepare(sub, scratch, sizeof(scratch), reply)) return;
  CliCursor args(scratch);
  char* cmd = args.next();

  if (cmd == nullptr) {
    ota.formatStatus(reply, CLI_REPLY_MAX);
    return;
  }
  if (strcmp(cmd, "status") == 0) {
    if (!args.noExtra(reply, cliErrUsage)) return;
    ota.formatStatus(reply, CLI_REPLY_MAX);
    return;
  }
  if (strcmp(cmd, "stage") == 0) {
    char* size_tok = args.next();
    char* sha_tok = args.next();
    char* ver_tok = args.next();
    if (size_tok == nullptr || sha_tok == nullptr || ver_tok == nullptr || args.next() != nullptr) {
      cliSay(reply, cliErrUsage);
      return;
    }
    ota.stageCommand(size_tok, sha_tok, ver_tok, reply);
    return;
  }
  if (strcmp(cmd, "apply") == 0) {
    if (args.noExtra(reply, cliErrUsage)) ota.applyCommand(reply);
    return;
  }
  if (strcmp(cmd, "abort") == 0) {
    if (args.noExtra(reply, cliErrUsage)) ota.abortCommand(reply);
    return;
  }
  if (strcmp(cmd, "rollback") == 0) {
    if (args.noExtra(reply, cliErrUsage)) ota.rollbackCommand(reply);
    return;
  }
  cliSay(reply, cliErrUsage);
}
