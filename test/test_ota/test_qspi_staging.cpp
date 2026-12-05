// Host tests for the pure QSPI staging arithmetic in QspiStaging.h. The
// firmware adapter (QspiSlotIo in OtaUpdate.cpp) adds the staged-region base
// and the nrfx transfers; this fake enforces the QSPI rules (word-aligned
// buffers and lengths, 256-byte transfers, erase before program) so an
// unaligned or unerased transfer fails here instead of on hardware.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <random>
#include <vector>

#include "QspiStaging.h"

namespace {

constexpr uint32_t kPage = nrf_ota::kPageSize;

struct FakeQspi {
  std::vector<uint8_t> mem;
  uint32_t capacity;  // logical staged region; the backing store is page-aligned
  uint32_t writes = 0;
  uint32_t erases = 0;

  explicit FakeQspi(uint32_t bytes)
      : mem(((bytes + kPage - 1) / kPage) * kPage, 0xFF), capacity(bytes) {}

  bool erasePage(uint32_t off) {
    if (off % kPage != 0 || static_cast<uint64_t>(off) + kPage > mem.size()) return false;
    erases++;
    std::fill(mem.begin() + off, mem.begin() + off + kPage, 0xFF);
    return true;
  }
  bool write(uint32_t off, const uint8_t* buf, uint32_t len) {
    if (off % 4 != 0 || len == 0 || len % 4 != 0 || len > 256) return false;
    if (static_cast<uint64_t>(off) + len > mem.size()) return false;
    for (uint32_t i = 0; i < len; i++) {
      if (mem[off + i] != 0xFF) return false;  // NOR can only clear bits
    }
    writes++;
    std::memcpy(&mem[off], buf, len);
    return true;
  }
  bool read(uint32_t off, uint8_t* out, uint32_t len) {
    if (off % 4 != 0 || len == 0 || len % 4 != 0 || len > 256) return false;
    if (static_cast<uint64_t>(off) + len > mem.size()) return false;
    std::memcpy(out, &mem[off], len);
    return true;
  }
};

std::vector<uint8_t> makeImage(size_t size, uint32_t seed) {
  std::vector<uint8_t> image(size);
  std::mt19937 rng(seed);
  for (auto& b : image) b = static_cast<uint8_t>(rng());
  return image;
}

// Stage an image in random chunks, checking ranged reads against the source
// after every append, then read the whole image back after end(). Returns false
// on the first failed transfer or mismatch.
bool stageAndCheck(nrf_ota::QspiStaging<FakeQspi>& staging, const std::vector<uint8_t>& image,
                   std::mt19937& rng, size_t max_chunk) {
  if (!staging.begin(static_cast<uint32_t>(image.size()))) return false;
  size_t written = 0;
  while (written < image.size()) {
    size_t n = 1 + rng() % max_chunk;
    if (n > image.size() - written) n = image.size() - written;
    if (!staging.append(&image[written], n)) return false;
    written += n;

    // Interspersed ranged reads, including the flushed/tail boundary.
    for (int i = 0; i < 3; i++) {
      const size_t off = rng() % written;
      const size_t len = 1 + rng() % (written - off);
      std::vector<uint8_t> got(len);
      if (!staging.read(static_cast<uint32_t>(off), got.data(), len)) return false;
      if (std::memcmp(got.data(), &image[off], len) != 0) return false;
    }
  }
  if (!staging.end()) return false;
  std::vector<uint8_t> got(image.size());
  if (!staging.read(0, got.data(), got.size())) return false;
  return std::memcmp(got.data(), image.data(), image.size()) == 0;
}

}  // namespace

TEST(QspiStaging, RoundTripsEveryLength) {
  FakeQspi flash(3 * kPage);
  nrf_ota::QspiStaging<FakeQspi> staging(flash, flash.capacity);
  for (size_t len = 1; len <= 300; len++) {
    auto image = makeImage(len, static_cast<uint32_t>(len));
    std::mt19937 rng(static_cast<uint32_t>(len));
    ASSERT_TRUE(stageAndCheck(staging, image, rng, 17)) << "len=" << len;
  }
}

TEST(QspiStaging, ReadsTheUnflushedTail) {
  FakeQspi flash(2 * kPage);
  nrf_ota::QspiStaging<FakeQspi> staging(flash, flash.capacity);
  const uint8_t first[3] = {0x11, 0x22, 0x33};
  const uint8_t fourth = 0x44;
  ASSERT_TRUE(staging.begin(4));
  ASSERT_TRUE(staging.append(first, sizeof(first)));

  uint8_t got[4] = {};
  ASSERT_TRUE(staging.read(0, got, 3));
  EXPECT_EQ(0, std::memcmp(got, first, 3));

  ASSERT_TRUE(staging.append(&fourth, 1));
  ASSERT_TRUE(staging.read(0, got, 4));
  EXPECT_EQ(0, std::memcmp(got, "\x11\x22\x33\x44", 4));

  ASSERT_TRUE(staging.end());
  ASSERT_TRUE(staging.read(0, got, 4));
  EXPECT_EQ(0, std::memcmp(got, "\x11\x22\x33\x44", 4));
}

TEST(QspiStaging, RejectsReadsPastTheWrittenPrefix) {
  FakeQspi flash(2 * kPage);
  nrf_ota::QspiStaging<FakeQspi> staging(flash, flash.capacity);
  const uint8_t five[5] = {1, 2, 3, 4, 5};
  ASSERT_TRUE(staging.begin(8));
  ASSERT_TRUE(staging.append(five, sizeof(five)));

  uint8_t got[8] = {};
  EXPECT_TRUE(staging.read(0, got, 5));   // whole written prefix
  EXPECT_TRUE(staging.read(1, got, 4));   // crosses from flushed into the tail
  EXPECT_TRUE(staging.read(4, got, 1));   // tail only
  EXPECT_FALSE(staging.read(0, got, 6));  // one byte past the prefix
  EXPECT_FALSE(staging.read(4, got, 2));  // starts in the tail, runs past it
}

TEST(QspiStaging, EndPadsTheFinalWordWithFF) {
  FakeQspi flash(kPage);
  nrf_ota::QspiStaging<FakeQspi> staging(flash, flash.capacity);
  const uint8_t three[3] = {0xAA, 0xBB, 0xCC};
  ASSERT_TRUE(staging.begin(3));
  ASSERT_TRUE(staging.append(three, sizeof(three)));
  ASSERT_TRUE(staging.end());
  EXPECT_EQ(0xAA, flash.mem[0]);
  EXPECT_EQ(0xBB, flash.mem[1]);
  EXPECT_EQ(0xCC, flash.mem[2]);
  EXPECT_EQ(0xFF, flash.mem[3]);
}

TEST(QspiStaging, RejectsOversizeAndZero) {
  FakeQspi flash(3 * kPage + 16);
  const uint32_t capacity = static_cast<uint32_t>(flash.capacity);
  nrf_ota::QspiStaging<FakeQspi> staging(flash, capacity);
  EXPECT_FALSE(staging.begin(0));
  EXPECT_FALSE(staging.begin(capacity + 1));
  ASSERT_TRUE(staging.begin(capacity));
  std::vector<uint8_t> image(capacity, 0x5A);
  ASSERT_TRUE(staging.append(image.data(), image.size()));
  EXPECT_FALSE(staging.append(image.data(), 1));
}

TEST(QspiStaging, ErasesOnlyThePagesItTouches) {
  FakeQspi flash(4 * kPage);
  nrf_ota::QspiStaging<FakeQspi> staging(flash, flash.capacity);
  ASSERT_TRUE(staging.begin(4 * kPage));
  const uint8_t ten[10] = {};
  ASSERT_TRUE(staging.append(ten, sizeof(ten)));
  EXPECT_EQ(1u, flash.erases);  // only the first page so far
  std::vector<uint8_t> more(5000, 0x77);
  ASSERT_TRUE(staging.append(more.data(), more.size()));
  EXPECT_EQ(2u, flash.erases);
}

TEST(QspiStaging, AbortResetsTheSession) {
  FakeQspi flash(3 * kPage);
  nrf_ota::QspiStaging<FakeQspi> staging(flash, flash.capacity);

  auto first = makeImage(700, 1);
  std::mt19937 rng(1);
  ASSERT_TRUE(stageAndCheck(staging, first, rng, 31));

  staging.abort();
  auto second = makeImage(1200, 2);
  std::mt19937 rng2(2);
  ASSERT_TRUE(stageAndCheck(staging, second, rng2, 700));
}

TEST(QspiStaging, RejectsAppendBeforeBegin) {
  FakeQspi flash(kPage);
  nrf_ota::QspiStaging<FakeQspi> staging(flash, flash.capacity);
  const uint8_t byte = 1;
  EXPECT_TRUE(staging.append(&byte, 0));
  EXPECT_FALSE(staging.append(&byte, 1));
  EXPECT_FALSE(staging.end());
}

TEST(QspiStaging, ReadsAStagedRegionWhileIdle) {
  // The app may hash a previously staged image before arming a new session.
  FakeQspi flash(2 * kPage);
  for (uint32_t i = 0; i < 8; i++) flash.mem[i] = static_cast<uint8_t>(i + 1);
  nrf_ota::QspiStaging<FakeQspi> staging(flash, flash.capacity);

  uint8_t got[8] = {};
  ASSERT_TRUE(staging.read(0, got, sizeof(got)));
  EXPECT_EQ(0, std::memcmp(got, "\x01\x02\x03\x04\x05\x06\x07\x08", sizeof(got)));
  EXPECT_TRUE(staging.read(3, got, 5));
  EXPECT_FALSE(staging.read(0, got, flash.capacity + 1));
}

TEST(QspiStaging, BoundarySizesRoundTrip) {
  // The real staged region is page-aligned; keep the fake a multiple of 4 so
  // the final 0xFF padding stays inside it, as it does on hardware.
  FakeQspi flash(4 * kPage + 8);
  nrf_ota::QspiStaging<FakeQspi> staging(flash, flash.capacity);
  const uint32_t capacity = static_cast<uint32_t>(flash.capacity);
  for (uint32_t size : {1u, 3u, 4u, 5u, kPage - 1, kPage, kPage + 1, 2 * kPage, 3 * kPage,
                        capacity - 1, capacity}) {
    auto image = makeImage(size, size);
    std::mt19937 rng(size);
    ASSERT_TRUE(stageAndCheck(staging, image, rng, 700)) << "size=" << size;
  }
}

TEST(QspiStaging, RandomImagesRoundTrip) {
  constexpr uint32_t capacity = 3 * kPage + 36;  // multiple of 4, like the real region
  std::mt19937 rng(12345);
  for (int trial = 0; trial < 400; trial++) {
    FakeQspi flash(capacity);
    nrf_ota::QspiStaging<FakeQspi> staging(flash, capacity);
    const size_t size = 1 + rng() % capacity;
    auto image = makeImage(size, static_cast<uint32_t>(trial));
    ASSERT_TRUE(stageAndCheck(staging, image, rng, 700)) << "trial=" << trial;
  }
}
