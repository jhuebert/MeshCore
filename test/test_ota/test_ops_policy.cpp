// test_ops_policy.cpp: host tests for the shared OTA ops batch shape and
// the BLE GATT chunk framing. Built by [env:native_ota]; the ESP32 HTTP and
// nRF52 BLE adapters are not compiled here.

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "BleOtaOpsPolicy.h"
#include "OtaOpsPolicy.h"

using OtaOpsPolicy::encodeFrame;
using OtaOpsPolicy::hexDecode;
using OtaOpsPolicy::nextExpectedFromReport;
using OtaOpsPolicy::nextFrame;

TEST(OtaOpsPolicy, HexRoundTrip) {
  const uint8_t bytes[] = {0x00, 0xFF, 0x4F, 0x54, 0x0A};
  const char* hex = "00ff4f540a";
  uint8_t out[5];
  size_t n = 0;
  EXPECT_TRUE(hexDecode(hex, 10, out, sizeof(out), &n));
  EXPECT_EQ(n, 5u);
  for (size_t i = 0; i < 5; i++) EXPECT_EQ(out[i], bytes[i]);
}

TEST(OtaOpsPolicy, HexRejectsBadInput) {
  uint8_t out[4];
  size_t n = 99;
  EXPECT_FALSE(hexDecode("00f", 3, out, sizeof(out), &n));
  EXPECT_FALSE(hexDecode("zz", 2, out, sizeof(out), &n));
  EXPECT_FALSE(hexDecode("000102030405", 12, out, sizeof(out), &n));
  EXPECT_EQ(n, 0u);
}

TEST(OtaOpsPolicy, HexEncodeRoundTrip) {
  const uint8_t bytes[] = {0x00, 0xFF, 0x4F, 0x54, 0x0A};
  char hex[11];
  EXPECT_TRUE(OtaOpsPolicy::hexEncode(bytes, sizeof(bytes), hex, sizeof(hex)));
  EXPECT_STREQ(hex, "00ff4f540a");
  EXPECT_FALSE(OtaOpsPolicy::hexEncode(bytes, sizeof(bytes), hex, 10));
  uint8_t decoded[5];
  size_t n = 0;
  EXPECT_TRUE(hexDecode(hex, 10, decoded, sizeof(decoded), &n));
  EXPECT_EQ(n, 5u);
  for (size_t i = 0; i < 5; i++) EXPECT_EQ(decoded[i], bytes[i]);
}

TEST(OtaOpsPolicy, BatchEncodeAndSplit) {
  uint8_t batch[32];
  const uint8_t f1[] = {0x4F, 0x54, 0x01, 0x00, 0x00};
  const uint8_t f2[] = {0x4F, 0x54, 0x04, 0x01, 0x00, 0x00, 0x00};
  size_t off = encodeFrame(batch, 0, f1, sizeof(f1));
  off = encodeFrame(batch, off, f2, sizeof(f2));
  size_t fo = 0, fl = 0, next = 0;
  EXPECT_TRUE(nextFrame(batch, off, 0, &fo, &fl, &next));
  EXPECT_EQ(fo, 2u);
  EXPECT_EQ(fl, sizeof(f1));
  EXPECT_EQ(next, 2 + sizeof(f1));
  EXPECT_TRUE(nextFrame(batch, off, next, &fo, &fl, &next));
  EXPECT_EQ(fl, sizeof(f2));
  EXPECT_EQ(next, off);
  // Truncated batch is refused whole.
  EXPECT_FALSE(nextFrame(batch, off, off, &fo, &fl, &next));
}

TEST(OtaOpsPolicy, ReportNextExpected) {
  const uint8_t report[] = {0x4F, 0x54, 0x06, 0x2C, 0x01, 0x00, 0x00};
  EXPECT_EQ(nextExpectedFromReport(report, sizeof(report)), 300);
  EXPECT_EQ(nextExpectedFromReport(report, 6), -1);
}

TEST(BleOtaOpsPolicy, ChunkCapacityHonoursHeaderAndMtu) {
  EXPECT_EQ(BleOtaOpsPolicy::requestChunkCapacity(23), 17u);
  EXPECT_EQ(BleOtaOpsPolicy::requestChunkCapacity(247), 241u);
  EXPECT_EQ(BleOtaOpsPolicy::responseChunkCapacity(23), 18u);
  EXPECT_EQ(BleOtaOpsPolicy::responseChunkCapacity(247), 242u);
  EXPECT_EQ(BleOtaOpsPolicy::requestChunkCapacity(6), 0u);
  EXPECT_EQ(BleOtaOpsPolicy::responseChunkCapacity(5), 0u);
}

TEST(BleOtaOpsPolicy, RequestHeaderRoundTrip) {
  const uint8_t frame[] = {BleOtaOpsPolicy::kCmdCli, 7,
                           BleOtaOpsPolicy::kFlagStart | BleOtaOpsPolicy::kFlagEnd,
                           's', 't', 'a', 't', 'u', 's'};
  BleOtaOpsPolicy::ChunkHeader h;
  ASSERT_TRUE(BleOtaOpsPolicy::parseRequestChunk(frame, sizeof(frame), &h));
  EXPECT_EQ(h.cmd, BleOtaOpsPolicy::kCmdCli);
  EXPECT_EQ(h.seq, 7u);
  EXPECT_EQ(h.flags, 3u);
  EXPECT_FALSE(BleOtaOpsPolicy::parseRequestChunk(frame, 2, &h));
  uint8_t bad[3] = {99, 0, 3};
  EXPECT_FALSE(BleOtaOpsPolicy::parseRequestChunk(bad, sizeof(bad), &h));
  bad[0] = BleOtaOpsPolicy::kCmdOps;
  bad[2] = 0x04;
  EXPECT_FALSE(BleOtaOpsPolicy::parseRequestChunk(bad, sizeof(bad), &h));
  bad[2] = 0;
  EXPECT_TRUE(BleOtaOpsPolicy::parseRequestChunk(bad, sizeof(bad), &h));
  bad[0] = BleOtaOpsPolicy::kCmdQuery;
  EXPECT_TRUE(BleOtaOpsPolicy::parseRequestChunk(bad, sizeof(bad), &h));
  EXPECT_EQ(h.cmd, BleOtaOpsPolicy::kCmdQuery);
}

TEST(BleOtaOpsPolicy, BuildChunks) {
  const uint8_t payload[] = {0x4F, 0x54, 0x05, 0x00, 0x00};
  uint8_t out[16];
  size_t n = BleOtaOpsPolicy::buildRequestChunk(out, sizeof(out),
                                                BleOtaOpsPolicy::kCmdOps, 9, 1,
                                                payload, sizeof(payload));
  ASSERT_EQ(n, 3u + sizeof(payload));
  EXPECT_EQ(out[0], BleOtaOpsPolicy::kCmdOps);
  EXPECT_EQ(out[1], 9u);
  EXPECT_EQ(out[2], 1u);
  for (size_t i = 0; i < sizeof(payload); i++) EXPECT_EQ(out[3 + i], payload[i]);

  n = BleOtaOpsPolicy::buildResponseChunk(out, sizeof(out), 9, 2, payload,
                                          sizeof(payload));
  ASSERT_EQ(n, 2u + sizeof(payload));
  EXPECT_EQ(out[0], 9u);
  EXPECT_EQ(out[1], 2u);
  EXPECT_EQ(out[2], payload[0]);
  EXPECT_EQ(BleOtaOpsPolicy::buildResponseChunk(out, 4, 9, 3, payload,
                                                sizeof(payload)),
            0u);
  EXPECT_EQ(BleOtaOpsPolicy::buildRequestChunk(out, sizeof(out),
                                               BleOtaOpsPolicy::kCmdOps, 1, 0x04,
                                               payload, sizeof(payload)),
            0u);
}

TEST(BleOtaOpsPolicy, SplitsChunkToCapacity) {
  const size_t cap = BleOtaOpsPolicy::responseChunkCapacity(23);
  std::vector<uint8_t> msg(50, 0xA5);
  uint8_t chunk[64];
  size_t off = 0;
  int chunks = 0;
  while (off < msg.size()) {
    size_t take = BleOtaOpsPolicy::nextChunkLen(msg.size() - off, cap);
    uint8_t flags = BleOtaOpsPolicy::chunkFlags(off == 0,
                                                off + take == msg.size());
    size_t n = BleOtaOpsPolicy::buildResponseChunk(
        chunk, sizeof(chunk), 4, flags, msg.data() + off, take);
    ASSERT_EQ(n, 2u + take);
    uint8_t seq = 0, got_flags = 0;
    ASSERT_TRUE(BleOtaOpsPolicy::parseResponseChunk(chunk, n, &seq, &got_flags));
    EXPECT_EQ(seq, 4u);
    if (chunks == 0) EXPECT_EQ(got_flags & BleOtaOpsPolicy::kFlagStart,
                               BleOtaOpsPolicy::kFlagStart);
    if (off + take == msg.size()) {
      EXPECT_EQ(got_flags & BleOtaOpsPolicy::kFlagEnd,
                BleOtaOpsPolicy::kFlagEnd);
    }
    off += take;
    chunks++;
  }
  EXPECT_EQ(chunks, 3);
}
