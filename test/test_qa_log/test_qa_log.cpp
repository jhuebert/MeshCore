// Behavior-level tests for the opt-in diagnostics log. Reached through the
// same qaLog* helpers and qa CLI a WITH_QA_LOG firmware build uses.

#include <gtest/gtest.h>

#include <Arduino.h>

#include <cstdio>
#include <cstring>
#include <string>

#include "CliUtil.h"
#include "QaLog.h"
#include "QaLogConfig.h"

namespace {

std::string readAll(const char* command) {
  char reply[CLI_REPLY_MAX];
  reply[0] = 0;
  EXPECT_TRUE(qaCli(command, reply));
  return std::string(reply);
}

std::string wholeLog() {
  std::string out;
  size_t ofs = 0;
  for (int i = 0; i < 200; i++) {
    char cmd[40];
    snprintf(cmd, sizeof(cmd), "qa log %u", (unsigned)ofs);
    std::string reply = readAll(cmd);
    size_t pos = reply.find(' ');
    if (pos == std::string::npos) break;
    size_t chunk_start = reply.find(' ', pos + 1);
    if (chunk_start == std::string::npos) break;
    size_t next_pos = reply.find(" next=", chunk_start + 1);
    size_t chunk_len = next_pos == std::string::npos
                     ? reply.size() - chunk_start - 1
                     : next_pos - chunk_start - 1;
    out.append(reply, chunk_start + 1, chunk_len);
    if (next_pos == std::string::npos) break;
    unsigned long long next = strtoull(reply.c_str() + next_pos + 6, nullptr, 10);
    if (next <= ofs) break;
    ofs = (size_t)next;
  }
  return out;
}

TEST(QaLog, BootLineRecordsVersion) {
  NativeFS fs;
  qaLogInit(&fs, "v1.2.3");
  std::string log = wholeLog();
  EXPECT_NE(log.find("tag=BOOT"), std::string::npos);
  EXPECT_NE(log.find("ver=v1.2.3"), std::string::npos);
}

TEST(QaLog, CliLogsVerbOnly) {
  NativeFS fs;
  qaLogInit(&fs, "v1.2.3");
  qaLogCli("filter", "filter add text=secretPSK1234");
  std::string log = wholeLog();
  EXPECT_NE(log.find("tag=CLI tag=filter verb=filter"), std::string::npos);
  EXPECT_EQ(log.find("secretPSK1234"), std::string::npos);
}

TEST(QaLog, PersistenceAndStateLines) {
  NativeFS fs;
  qaLogInit(&fs, "v1.2.3");
  qaLogPersist("battery", "save", true);
  qaLogState("fleet", "enabled", "on");
  std::string log = wholeLog();
  EXPECT_NE(log.find("tag=PERSIST tag=battery"), std::string::npos);
  EXPECT_NE(log.find("op=save ok=1"), std::string::npos);
  EXPECT_NE(log.find("tag=STATE tag=fleet"), std::string::npos);
  EXPECT_NE(log.find("enabled=on"), std::string::npos);
}

TEST(QaLog, ChunkedReadAndClear) {
  NativeFS fs;
  qaLogInit(&fs, "v1.2.3");
  for (int i = 0; i < 8; i++) qaLogState("test", "n", "12345678901234567890");
  std::string first = readAll("qa log");
  EXPECT_NE(first.find("ofs=0 tot="), std::string::npos);
  EXPECT_NE(first.find(" next="), std::string::npos);
  EXPECT_LE(first.size(), (size_t)CLI_REPLY_MAX - 1);
  EXPECT_EQ(readAll("qa clear"), "qa cleared 1");
  EXPECT_EQ(readAll("qa log"), "qa log empty");
}

TEST(QaLog, OffsetIsClamped) {
  NativeFS fs;
  qaLogInit(&fs, "v1.2.3");
  EXPECT_NE(readAll("qa log 999999").find("ofs=0 tot="), std::string::npos);
  EXPECT_EQ(readAll("qa log bad"), "Err - qa log offset must be a number");
  EXPECT_EQ(readAll("qa bogus"), "Err - qa log [<ofs>] | qa clear | qa status");
}

TEST(QaLog, CapResetsFile) {
  NativeFS fs;
  qaLogInit(&fs, "v1.2.3");
  for (int i = 0; i < 600; i++) qaLogState("test", "fill", "12345678901234567890");
  std::string status = readAll("qa status");
  unsigned long bytes = strtoul(strstr(status.c_str(), "bytes=") + 6, nullptr, 10);
  unsigned long cap = strtoul(strstr(status.c_str(), "cap=") + 4, nullptr, 10);
  EXPECT_EQ(cap, (unsigned long)QA_LOG_MAX_BYTES);
  EXPECT_LT(bytes, cap);
  EXPECT_NE(wholeLog().find("tag=STATE"), std::string::npos);
}

}   // namespace

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
