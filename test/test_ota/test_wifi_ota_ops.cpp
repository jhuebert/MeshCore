// test_wifi_ota_ops.cpp — host tests for the WiFi ops batch shape.
// Built by [env:native_ota]; the ESP32 HTTP adapter is not compiled here.

#include <gtest/gtest.h>

#include "WifiOtaOpsPolicy.h"

using WifiOtaOpsPolicy::encodeFrame;
using WifiOtaOpsPolicy::hexDecode;
using WifiOtaOpsPolicy::nextExpectedFromReport;
using WifiOtaOpsPolicy::nextFrame;

TEST(WifiOtaOpsPolicy, HexRoundTrip) {
  const uint8_t bytes[] = {0x00, 0xFF, 0x4F, 0x54, 0x0A};
  const char* hex = "00ff4f540a";
  uint8_t out[5];
  size_t n = 0;
  EXPECT_TRUE(hexDecode(hex, 10, out, sizeof(out), &n));
  EXPECT_EQ(n, 5u);
  for (size_t i = 0; i < 5; i++) EXPECT_EQ(out[i], bytes[i]);
}

TEST(WifiOtaOpsPolicy, HexRejectsBadInput) {
  uint8_t out[4];
  size_t n = 99;
  EXPECT_FALSE(hexDecode("00f", 3, out, sizeof(out), &n));
  EXPECT_FALSE(hexDecode("zz", 2, out, sizeof(out), &n));
  EXPECT_FALSE(hexDecode("000102030405", 12, out, sizeof(out), &n));
  EXPECT_EQ(n, 0u);
}

TEST(WifiOtaOpsPolicy, BatchEncodeAndSplit) {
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

TEST(WifiOtaOpsPolicy, ReportNextExpected) {
  const uint8_t report[] = {0x4F, 0x54, 0x06, 0x2C, 0x01, 0x00, 0x00};
  EXPECT_EQ(nextExpectedFromReport(report, sizeof(report)), 300);
  EXPECT_EQ(nextExpectedFromReport(report, 6), -1);
}
