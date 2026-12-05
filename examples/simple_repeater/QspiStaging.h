// QspiStaging.h - pure QSPI staging arithmetic for the nRF52 OTA engine.
//
// The QSPI peripheral transfers only from a word-aligned RAM buffer, and NOR
// flash must be erased before a page is programmed. This class owns the bounce
// buffer, the unflushed tail and the lazy page erase; the Device adapter adds
// the staged-region base and performs the transfers. Arduino-free so
// test/test_ota drives it with a RAM-backed fake; QspiSlotIo in OtaUpdate.cpp
// is the firmware adapter.
#ifndef _QSPI_STAGING_H
#define _QSPI_STAGING_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "NrfOtaLayout.h"  // kPageSize: the one flash page constant

namespace nrf_ota {

template <typename Device>
class QspiStaging {
 public:
  static constexpr uint32_t kBounce = 256;

  // The capacity is the fixed size of the staged region, so it is known before
  // any session: a read of the staged area is valid while idle (the app may
  // hash a previously staged image).
  QspiStaging(Device& device, uint32_t capacity) : _device(device), _capacity(capacity) {}

  bool begin(uint32_t image_size) {
    if (image_size == 0 || image_size > _capacity) return false;
    _flushed = 0;
    _tail_len = 0;
    _erased_up_to = 0;
    _begun = true;
    return true;
  }

  bool append(const uint8_t* data, size_t len) {
    if (!_begun) return len == 0;
    if (len == 0) return true;
    if ((uint64_t)_flushed + _tail_len + len > _capacity) return false;
    if (_tail_len > 0) {
      while (_tail_len < 4 && len > 0) {
        _tail[_tail_len++] = *data++;
        len--;
      }
      if (_tail_len < 4) return true;
      memcpy(_bounce, _tail, 4);
      // A failed flush leaves the session unusable. The caller aborts on any
      // append failure, so there is no half-written tail to retry.
      if (!writeWords(_flushed, 4)) {
        _tail_len = 0;
        return false;
      }
      _flushed += 4;
      _tail_len = 0;
    }
    while (len >= 4) {
      uint32_t n = len < kBounce ? (uint32_t)len : kBounce;
      n &= ~3u;
      memcpy(_bounce, data, n);
      if (!writeWords(_flushed, n)) return false;
      _flushed += n;
      data += n;
      len -= n;
    }
    while (len > 0) {
      _tail[_tail_len++] = *data++;
      len--;
    }
    return true;
  }

  // Reads may not look past the written prefix while a tail is pending: the
  // unflushed bytes live in _tail and are readable only up to _flushed +
  // _tail_len. Callers bound their reads to the bytes they appended, so a
  // request past that is a caller bug and returns false.
  bool read(uint32_t off, uint8_t* out, size_t len) {
    if ((uint64_t)off + len > _capacity) return false;
    if (_begun && _tail_len > 0 && (uint64_t)off + len > _flushed) {
      const uint32_t end = _flushed + _tail_len;
      if ((uint64_t)off + len > end) return false;
      if (off < _flushed) {
        const size_t head = _flushed - off;
        if (!readAligned(off, out, head)) return false;
        out += head;
        len -= head;
        off = _flushed;
      }
      memcpy(out, _tail + (off - _flushed), len);
      return true;
    }
    return readAligned(off, out, len);
  }

  bool end() {
    if (!_begun) return false;
    if (_tail_len > 0) {
      memset(_bounce, 0xFF, 4);
      memcpy(_bounce, _tail, _tail_len);
      if (!writeWords(_flushed, 4)) return false;
      _flushed += 4;
      _tail_len = 0;
    }
    _begun = false;
    return true;
  }

  void abort() {
    _flushed = 0;
    _tail_len = 0;
    _erased_up_to = 0;
    _begun = false;
  }

 private:
  // Erase lazily on append: pre-erasing the whole image would block the mesh
  // for tens of seconds, and an aborted session must not have already erased
  // the backup.
  bool eraseTo(uint32_t end) {
    if (end <= _erased_up_to) return true;
    for (uint32_t s = _erased_up_to & ~(kPageSize - 1); s < end; s += kPageSize) {
      if (!_device.erasePage(s)) return false;
    }
    _erased_up_to = (end + kPageSize - 1) & ~(kPageSize - 1);
    return true;
  }

  bool writeWords(uint32_t off, uint32_t len) {
    if (!eraseTo(off + len)) return false;
    return _device.write(off, _bounce, len);
  }

  bool readAligned(uint32_t off, uint8_t* out, size_t len) {
    while (len > 0) {
      const uint32_t aligned = off & ~3u;
      const uint32_t skip = off - aligned;
      uint32_t n = (uint32_t)len + skip;
      if (n > kBounce) n = kBounce;
      const uint32_t transfer = (n + 3) & ~3u;
      if (!_device.read(aligned, _bounce, transfer)) return false;
      const uint32_t take = n - skip;
      memcpy(out, _bounce + skip, take);
      out += take;
      off += take;
      len -= take;
    }
    return true;
  }

  Device& _device;
  alignas(4) uint8_t _bounce[kBounce];
  uint8_t _tail[4];
  uint8_t _tail_len = 0;
  uint32_t _flushed = 0;  // bytes written to QSPI; always a multiple of 4
  uint32_t _erased_up_to = 0;
  const uint32_t _capacity;
  bool _begun = false;
};

}  // namespace nrf_ota

#endif  // _QSPI_STAGING_H
