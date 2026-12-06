// NativeShim.h — host-test support for the repeater packet filter, force-
// included by [env:native_packet_filter] in platformio.ini.
//
// PacketFilter (and the core helpers it pulls in) use the Arduino-flavoured
// FILESYSTEM/File typedefs and ltoa(); neither exists on the host. This shim
// provides minimal in-memory stand-ins so the filter code builds unmodified.
//
// Must be force-included (-include) BEFORE any filter/core header, because
// PacketFilter.h declares FILESYSTEM* parameters.

#pragma once

#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "Stream.h"

char* ltoa(long value, char* str, int base);   // Arduino libc extra; defined in NativeTestStubs.cpp

// In-memory stand-in for the Arduino File class (only the operations
// FilterRules::load()/save() use). Writes go straight to the owning NativeFS
// entry so saved data is visible to later exists()/open() calls.
// Also a Stream so ConfigSerializer (loadSerial/saveSerial) can use it on host.
class NativeFile : public Stream {
public:
  std::vector<uint8_t>* backing = nullptr;
  size_t pos = 0;
  bool valid = false;
  bool fs_fail_write = false;   // set from the owning store's fail_write
  size_t truncate_to = SIZE_MAX;   // cut the file short on close: power loss

  operator bool() const { return valid; }

  size_t read(uint8_t* buf, size_t len) {
    if (backing == nullptr || pos >= backing->size() || len == 0) return 0;
    size_t n = len < (backing->size() - pos) ? len : (backing->size() - pos);
    memcpy(buf, backing->data() + pos, n);
    pos += n;
    return n;
  }

  size_t write(const uint8_t* buf, size_t len) override {
    if (backing == nullptr || fs_fail_write) return 0;
    backing->insert(backing->end(), buf, buf + len);
    pos = backing->size();
    return len;
  }
  size_t write(uint8_t b) override { return write(&b, 1); }

  // Stream interface (used by ConfigSerializer on host).
  int available() override {
    if (backing == nullptr || pos >= backing->size()) return 0;
    return (int)(backing->size() - pos);
  }
  int peek() override {
    if (backing == nullptr || pos >= backing->size()) return -1;
    return (int)(*backing)[pos];
  }
  int read() override {
    if (backing == nullptr || pos >= backing->size()) return -1;
    return (int)(*backing)[pos++];
  }
  // Print numeric formatting (mock Print returns 0; we need real decimals).
  size_t print(unsigned char v, int r) override {
    char buf[16]; snprintf(buf, sizeof(buf), "%u", (unsigned)v); return Print::print(buf);
  }
  size_t print(int v, int r) override {
    char buf[16]; snprintf(buf, sizeof(buf), "%d", v); return Print::print(buf);
  }
  size_t print(unsigned int v, int r) override {
    char buf[16]; snprintf(buf, sizeof(buf), "%u", v); return Print::print(buf);
  }
  size_t print(long v, int r) override {
    char buf[16]; snprintf(buf, sizeof(buf), "%ld", v); return Print::print(buf);
  }
  size_t print(unsigned long v, int r) override {
    char buf[16]; snprintf(buf, sizeof(buf), "%lu", v); return Print::print(buf);
  }
  size_t print(long long v, int r) override {
    char buf[24]; snprintf(buf, sizeof(buf), "%lld", v); return Print::print(buf);
  }
  size_t print(unsigned long long v, int r) override {
    char buf[24]; snprintf(buf, sizeof(buf), "%llu", v); return Print::print(buf);
  }
  size_t print(double v, int p) override {
    char buf[32]; snprintf(buf, sizeof(buf), "%.*f", p, v); return Print::print(buf);
  }

  void flush() override {}
  void close() {
    if (truncate_to != SIZE_MAX && backing != nullptr && backing->size() > truncate_to) {
      backing->resize(truncate_to);
    }
  }
};

// In-memory stand-in for the Arduino FS class (exists/remove/mkdir/open).
class NativeFS {
public:
  std::map<std::string, std::vector<uint8_t>> files;

  bool exists(const char* path) { return files.count(path) > 0; }
  bool remove(const char* path) { return files.erase(path) > 0; }
  void mkdir(const char*) {}

  bool fail_open = false;
  bool fail_write = false;
  size_t write_open_attempts = 0;
  size_t truncate_to = SIZE_MAX;

  NativeFile open(const char* path) {
    NativeFile f;
    auto it = files.find(path);
    if (it != files.end()) { f.backing = &it->second; f.valid = true; }
    return f;
  }
  NativeFile open(const char* path, const char* mode) {
    if (mode != nullptr && mode[0] == 'w') {
      write_open_attempts++;
      if (fail_open) return NativeFile();
      files[path].clear();
      NativeFile f;
      f.backing = &files[path];
      f.valid = true;
      f.fs_fail_write = fail_write;
      f.truncate_to = truncate_to;
      return f;
    }
    return open(path);
  }
  bool rename(const char* from, const char* to) {
    auto it = files.find(from);
    if (it == files.end()) return false;
    files[to] = it->second;
    files.erase(it);
    return true;
  }
  NativeFile open(const char* path, const char* mode, bool truncate) {
    write_open_attempts++;
    if (fail_open) return NativeFile();
    files[path].clear();
    NativeFile f;
    f.backing = &files[path];
    f.valid = true;
    f.fs_fail_write = fail_write;
    f.truncate_to = truncate_to;
    return f;
  }
};

using FILESYSTEM = NativeFS;
using File = NativeFile;
