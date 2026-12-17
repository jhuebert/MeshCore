// test_ota.cpp — native unit tests for the LoRa OTA session engine
// (examples/simple_repeater/OtaUpdate*). Built by [env:native_ota] in
// platformio.ini; see that env for the shim and flag notes. Flash sits behind
// OtaSlotIo, so the whole engine runs here against a RAM-backed fake; /ota_pend
// uses the in-memory NativeFS shim; the ESP32-only partition glue
// (Esp32SlotIo) is exercised on-device, not here.

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

#include <zlib.h>

#include <Arduino.h>      // g_mock_millis (NativeShim.h is force-included first)
#include <SHA256.h>       // test mock (deterministic, non-cryptographic)
#include <Utils.h>        // mesh::Utils::sha256 for expected digests (mock)
#include "OtaUpdate.h"
#include "OtaOpsCore.h"
#include "BatteryGate.h"
#include "NrfOtaLayout.h"

#ifdef OTA_HOST_UZLIB
// native_ota_uzlib: compile the vendored decoder into this TU (the test
// builder's src filter does not collect the .c file), and stub the two
// checksum helpers its unused chksum wrapper references (firmware links
// discard that wrapper; only the inflate entry points are used).
#include "tinflate.c"
#undef readSource
#undef destSize
#undef destStart
extern "C" uint32_t uzlib_adler32(const void*, unsigned int, uint32_t prev) { return prev; }
extern "C" uint32_t uzlib_crc32(const void*, unsigned int, uint32_t prev) { return prev; }
#endif

// --------------------------------------------------------------- fakes

struct MockBoard : public mesh::MainBoard {
  uint16_t mV = 4200;
  int reboots = 0;
  uint16_t getBattMilliVolts() override { return mV; }
  const char* getManufacturerName() const override { return "mock-board"; }
  void reboot() override { reboots++; }
  uint8_t getStartupReason() const override { return 0; }
};

// Deterministic byte source for arm tokens (the tests read tokens back out of
// the CLI reply, they never predict them).
struct MockRng : mesh::RNG {
  uint8_t counter = 0;
  void random(uint8_t* dest, size_t sz) override {
    for (size_t i = 0; i < sz; i++) dest[i] = (uint8_t)(0x41 + counter++ * 37 + 11);
  }
};

struct FakeSlotIo : OtaSlotIo {
  uint32_t slot_size = 0x200000;
  std::vector<uint8_t> source;   // running-slot contents
  std::vector<uint8_t> staged;   // image bytes written so far
  uint32_t image_size = 0;
  size_t source_read_bytes = 0;
  bool begin_ok = true, write_ok = true, end_ok = true, read_ok = true;
  bool set_boot_ok = true;
  bool aborted = false, set_boot_called = false;

  FakeSlotIo() : source(0x200000, 0) {}

  uint32_t slotSize() const override { return slot_size; }
  uint32_t sourceSize() const override { return (uint32_t)source.size(); }
  bool beginWrite(uint32_t sz) override {
    if (!begin_ok) return false;
    aborted = false;
    staged.clear();
    image_size = sz;
    return true;
  }
  bool append(const uint8_t* d, size_t n) override {
    if (!write_ok) return false;
    if ((uint64_t)staged.size() + n > image_size) return false;
    staged.insert(staged.end(), d, d + n);
    return true;
  }
  bool readSource(uint32_t off, uint8_t* out, size_t n) override {
    if (!read_ok) return false;
    if ((uint64_t)off + n > source.size()) return false;
    memcpy(out, source.data() + off, n);
    source_read_bytes += n;
    return true;
  }
  bool readStaged(uint32_t off, uint8_t* out, size_t n) override {
    if (!read_ok) return false;
    if ((uint64_t)off + n > staged.size()) return false;
    memcpy(out, staged.data() + off, n);
    return true;
  }
  bool endWrite() override {
    if (!end_ok) return false;
    return true;
  }
  void abortWrite() override {
    aborted = true;
  }
  bool setInactiveAsBoot() override {
    set_boot_called = true;
    return set_boot_ok;
  }
};

struct SentFrame {
  std::vector<uint8_t> payload;
};

static bool captureSend(void* ctx, const uint8_t* payload, size_t len) {
  auto* vec = static_cast<std::vector<SentFrame>*>(ctx);
  SentFrame f;
  f.payload.assign(payload, payload + len);
  vec->push_back(std::move(f));
  return true;
}

static mesh::Packet makePacket(const std::vector<uint8_t>& payload) {
  mesh::Packet pkt;
  pkt.header = (PAYLOAD_TYPE_RAW_CUSTOM << PH_TYPE_SHIFT) | ROUTE_TYPE_DIRECT;
  pkt.path_len = 0;
  pkt.payload_len = (uint16_t)payload.size();
  memcpy(pkt.payload, payload.data(), payload.size());
  return pkt;
}

static std::vector<uint8_t> frame(uint8_t op, uint16_t seq, const std::vector<uint8_t>& body) {
  std::vector<uint8_t> p = {OTA_MAGIC0, OTA_MAGIC1, op, (uint8_t)(seq & 0xFF), (uint8_t)(seq >> 8)};
  p.insert(p.end(), body.begin(), body.end());
  uint16_t crc = crc16_ccitt(p.data(), p.size());
  p.push_back((uint8_t)(crc & 0xFF));
  p.push_back((uint8_t)(crc >> 8));
  return p;
}

static std::vector<uint8_t> askFrame() {
  std::vector<uint8_t> p = {OTA_MAGIC0, OTA_MAGIC1, OTA_OP_ASK};
  uint16_t crc = crc16_ccitt(p.data(), p.size());
  p.push_back((uint8_t)(crc & 0xFF));
  p.push_back((uint8_t)(crc >> 8));
  return p;
}

static std::vector<uint8_t> bodyFrame(uint8_t op, const std::vector<uint8_t>& body) {
  std::vector<uint8_t> p = {OTA_MAGIC0, OTA_MAGIC1, op};
  p.insert(p.end(), body.begin(), body.end());
  uint16_t crc = crc16_ccitt(p.data(), p.size());
  p.push_back((uint8_t)(crc & 0xFF));
  p.push_back((uint8_t)(crc >> 8));
  return p;
}

static std::vector<uint8_t> infoFrame() { return bodyFrame(OTA_OP_INFO, {}); }

static void mockSha256(const std::vector<uint8_t>& data, uint8_t out[32]) {
  SHA256 sha;
  sha.update(data.data(), data.size());
  sha.finalize(out, 32);
}

static uint32_t le32From(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t testTargetId() {
  const char* env = "native_test";
  uint8_t hash[4];
  mesh::Utils::sha256(hash, 4, (const uint8_t*)env, (int)strlen(env));
  return le32From(hash);
}

// OP_START body: size sha256 target token
static std::vector<uint8_t> makeStartBody(uint32_t size, const uint8_t sha[32],
                                          uint32_t target, const uint8_t token[4]) {
  std::vector<uint8_t> b(4 + 32 + 4 + 4);
  for (int i = 0; i < 4; i++) b[i] = (uint8_t)(size >> (8 * i));
  memcpy(b.data() + 4, sha, 32);
  for (int i = 0; i < 4; i++) b[36 + i] = (uint8_t)(target >> (8 * i));
  memcpy(b.data() + 40, token, 4);
  return b;
}

// token as the raw 4 bytes the CLI printed (hex pairs in order) — exactly
// what handleStart() memcmp's against the pending arm
static std::vector<uint8_t> armTokenOf(const std::string& reply) {
  size_t i = reply.find("token=");
  std::vector<uint8_t> token(4);
  for (int k = 0; k < 4; k++) {
    char pair[3] = {reply[i + 6 + k * 2], reply[i + 6 + k * 2 + 1], 0};
    token[k] = (uint8_t)strtoul(pair, nullptr, 16);
  }
  return token;
}

class OtaTest : public ::testing::Test {
protected:
  NativeFS fs;
  MockBoard board;
  MockRng rng;
  BatteryGate gate;
  FakeSlotIo slot;
  OtaUpdate ota;
  std::vector<SentFrame> sent;

  void SetUp() override {
    g_mock_millis = 0;
    gate.begin(&fs);
    ota.setSlotIo(&slot);
    ota.setSender(captureSend, &sent);
    ota.begin(&fs, &gate, &board, "test-fw-1.0.0", &rng);
  }

  // Feed one frame to the engine, exactly as handleRequest() does from an
  // admin client's REQ. Returns the OP_REPORT/INFO_REPORT frame the op asks
  // for (or an empty vector).
  std::vector<uint8_t> feed(const std::vector<uint8_t>& f) {
    std::vector<uint8_t> report(OTA_REPORT_MAX, 0);
    size_t n = ota.onFrame(f.data(), f.size(), report.data(), report.size());
    report.resize(n);
    return report;
  }

  static std::vector<uint8_t> testImage(size_t n = 520) {
    std::vector<uint8_t> img(n);
    for (size_t i = 0; i < n; i++) img[i] = (uint8_t)((i * 37 + 11) & 0xFF);
    return img;
  }

  // Run the CLI arm (as an operator would, over an authenticated channel),
  // returning the reply with the token.
  std::string stage(const std::vector<uint8_t>& image, const char* ver = "1.2.3") {
    uint8_t sha[32];
    mockSha256(image, sha);
    char sha_hex[65];
    for (int i = 0; i < 32; i++) snprintf(sha_hex + i * 2, 3, "%02x", sha[i]);
    char size_str[24];
    snprintf(size_str, sizeof size_str, "%zu", image.size());
    char reply[160];
    ota.stageCommand(size_str, sha_hex, ver, reply);
    return std::string(reply);
  }

  // Full arm flow: CLI stage, then OP_START with the returned token.
  void arm(const std::vector<uint8_t>& image, uint32_t target = 0, uint8_t token_flip = 0) {
    if (target == 0) target = testTargetId();
    uint8_t sha[32];
    mockSha256(image, sha);
    std::string reply = stage(image);
    auto token = armTokenOf(reply);
    token[0] ^= token_flip;   // flip a byte to model a stolen/damaged token
    auto body = makeStartBody((uint32_t)image.size(), sha, target, token.data());
    auto pkt = frame(OTA_OP_START, 0, body);
    feed(pkt);
  }

  void sendLiteral(uint16_t seq, const std::vector<uint8_t>& data) {
    std::vector<uint8_t> body(2 + data.size());
    body[0] = (uint8_t)(data.size() & 0xFF);
    body[1] = (uint8_t)(data.size() >> 8);
    memcpy(body.data() + 2, data.data(), data.size());
    auto pkt = frame(OTA_OP_LITERAL, seq, body);
    feed(pkt);
  }

  void sendCopy(uint16_t seq, uint32_t base_off, uint16_t len) {
    std::vector<uint8_t> body(6);
    for (int i = 0; i < 4; i++) body[i] = (uint8_t)(base_off >> (8 * i));
    body[4] = (uint8_t)(len & 0xFF);
    body[5] = (uint8_t)(len >> 8);
    auto pkt = frame(OTA_OP_COPY, seq, body);
    feed(pkt);
  }

  // Feed one whole delta-stream block (deflated + chunked at
  // OTA_LZ_MAX_DATA) starting at [seq]; returns the next seq.
  uint16_t sendStreamBlock(const std::vector<uint8_t>& plain, uint16_t seq);

  void sendEnd(uint16_t seq) {
    auto pkt = frame(OTA_OP_END, seq, {});
    feed(pkt);
  }

  std::vector<uint8_t> sendAsk() {
    return feed(askFrame());
  }

  std::string statusLine() {
    char reply[192];
    ota.formatStatus(reply, sizeof(reply));
    return std::string(reply);
  }

  // Stage and apply [image] as the operator would: the image lands in
  // slot.staged and the boot-health marker is left behind for the next boot.
  // One literal covers it (the test images are tiny).
  void applyImage(const std::vector<uint8_t>& image) {
    arm(image);
    sendLiteral(1, image);
    sendEnd(2);
    ASSERT_EQ(ota.state(), OtaUpdate::State::Ready);
    char reply[160];
    ASSERT_TRUE(ota.applyCommand(reply));
  }

  // The reboot after an apply: a fresh engine over the same filesystem, whose
  // running slot is exactly what the update wrote.
  void bootFresh(OtaUpdate& fresh, FakeSlotIo& io, MockBoard& b) {
    io.source = slot.staged;
    fresh.setSlotIo(&io);
    fresh.begin(&fs, &gate, &b, "test-fw-2.0.0", &rng);
  }

  // Force the battery gate to suspend through its normal sampling path.
  void suspendBattery() {
    gate.setThresholds(3400, 3600);
    board.mV = 3000;
    gate.loop(&fs, board);   // first sample (immediate)
    g_mock_millis += 30000;
    gate.loop(&fs, board);
    g_mock_millis += 30000;
    gate.loop(&fs, board);
    ASSERT_TRUE(gate.isSuspended());
  }
};

// ============================================================
// FRAME VALIDATION
// ============================================================

TEST_F(OtaTest, RejectsBadCrc) {
  uint8_t sha[32] = {0};
  const uint8_t token[4] = {1, 2, 3, 4};
  auto pkt = frame(OTA_OP_START, 0, makeStartBody(4, sha, testTargetId(), token));
  pkt[10] ^= 0x01;   // corrupt a body byte
  feed(pkt);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
}

TEST_F(OtaTest, RejectsBadMagic) {
  uint8_t sha[32] = {0};
  const uint8_t token[4] = {1, 2, 3, 4};
  auto p = frame(OTA_OP_START, 0, makeStartBody(4, sha, 0, token));
  p[0] = 'X';
  auto pkt = p;
  feed(pkt);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
}

TEST_F(OtaTest, RejectsTruncatedFrame) {
  std::vector<uint8_t> p = {OTA_MAGIC0, OTA_MAGIC1, OTA_OP_START};
  auto pkt = p;
  EXPECT_NO_FATAL_FAILURE(feed(pkt));
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
}

TEST_F(OtaTest, RejectsWrongTarget) {
  auto image = testImage();
  arm(image, 0xDEADBEEF);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
  EXPECT_NE(statusLine().find("err=1"), std::string::npos);
}

TEST_F(OtaTest, IdleNodeIgnoresOps) {
  sendLiteral(1, {1, 2, 3, 4});
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
}

// ============================================================
// ARM TOKEN — the operator contract gate
// ============================================================

TEST_F(OtaTest, ArmWithoutPendingRejected) {
  auto image = testImage();
  uint8_t sha[32];
  mockSha256(image, sha);
  const uint8_t token[4] = {0x12, 0x34, 0x56, 0x78};   // never armed by an operator
  auto body = makeStartBody((uint32_t)image.size(), sha, testTargetId(), token);
  auto pkt = frame(OTA_OP_START, 0, body);   // no `ota stage` first
  feed(pkt);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
  EXPECT_NE(statusLine().find("err=7"), std::string::npos);
}

TEST_F(OtaTest, ArmWithWrongTokenRejectedPendingUntouched) {
  auto image = testImage();
  arm(image, 0, /*token_flip=*/0x01);   // flip a token byte
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
  EXPECT_NE(statusLine().find("err=7"), std::string::npos);
  arm(image);   // pending arm survived the bad attempt
  EXPECT_EQ(ota.state(), OtaUpdate::State::Staging);
}

TEST_F(OtaTest, OverheardTokenCannotSubstituteImage) {
  auto genuine = testImage();
  auto attacker = testImage(512);
  attacker[0] ^= 0xFF;
  std::string reply = stage(genuine);         // operator arms ONLY for `genuine`
  auto token = armTokenOf(reply);
  uint8_t asha[32];
  mockSha256(attacker, asha);
  auto body = makeStartBody((uint32_t)attacker.size(), asha, testTargetId(), token.data());
  auto pkt = frame(OTA_OP_START, 0, body);   // attacker with the overheard token
  feed(pkt);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
  EXPECT_NE(statusLine().find("err=7"), std::string::npos);
  arm(genuine);   // genuine flow still works on the same pending arm
  EXPECT_EQ(ota.state(), OtaUpdate::State::Staging);
}

TEST_F(OtaTest, ArmConsumesPendingArmStaleTokenIsUnusable) {
  auto image = testImage();
  uint8_t sha[32];
  mockSha256(image, sha);
  std::string reply = stage(image);   // one pending arm
  auto token = armTokenOf(reply);
  auto pkt = frame(OTA_OP_START, 0,
      makeStartBody((uint32_t)image.size(), sha, testTargetId(), token.data()));
  feed(pkt);                  // consumed by this arm
  ASSERT_EQ(ota.state(), OtaUpdate::State::Staging);

  // an exact replay is refused (busy); and the stale arm is not usable after an abort either
  pkt = frame(OTA_OP_START, 0,
      makeStartBody((uint32_t)image.size(), sha, testTargetId(), token.data()));
  feed(pkt);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Staging);

  char r[160];
  ota.abortCommand(r);
  pkt = frame(OTA_OP_START, 0,
      makeStartBody((uint32_t)image.size(), sha, testTargetId(), token.data()));
  feed(pkt);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);   // stale token arms nothing
  EXPECT_NE(statusLine().find("err=7"), std::string::npos);
}

TEST_F(OtaTest, PendingArmExpires) {
  auto image = testImage();
  uint8_t sha[32];
  mockSha256(image, sha);
  std::string reply = stage(image);
  auto token = armTokenOf(reply);
  g_mock_millis += OTA_PENDING_TTL_MS + 1;
  auto body = makeStartBody((uint32_t)image.size(), sha, testTargetId(), token.data());
  auto pkt = frame(OTA_OP_START, 0, body);
  feed(pkt);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
  EXPECT_NE(statusLine().find("err=7"), std::string::npos);
}

TEST_F(OtaTest, SecondStageReplacesFirstToken) {
  auto genuine = testImage(16);
  std::string reply_a = stage(genuine);
  auto image2 = testImage(24);
  std::string reply_b = stage(image2);
  auto token_a = armTokenOf(reply_a);
  uint8_t sha2[32];
  mockSha256(image2, sha2);
  auto body = makeStartBody((uint32_t)image2.size(), sha2, testTargetId(), token_a.data());
  auto pkt = frame(OTA_OP_START, 0, body);   // old token, new contract
  feed(pkt);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
  EXPECT_NE(statusLine().find("err=7"), std::string::npos);
  // new token works
  auto token_b = armTokenOf(reply_b);
  body = makeStartBody((uint32_t)image2.size(), sha2, testTargetId(), token_b.data());
  pkt = frame(OTA_OP_START, 0, body);
  feed(pkt);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Staging);
}

TEST_F(OtaTest, AbortClearsPendingArm) {
  auto image = testImage();
  uint8_t sha[32];
  mockSha256(image, sha);
  std::string reply = stage(image);
  auto token = armTokenOf(reply);
  char r[160];
  EXPECT_TRUE(ota.abortCommand(r));
  auto body = makeStartBody((uint32_t)image.size(), sha, testTargetId(), token.data());
  auto pkt = frame(OTA_OP_START, 0, body);
  feed(pkt);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
  EXPECT_NE(statusLine().find("err=7"), std::string::npos);
}

TEST_F(OtaTest, ArmWhileBatterySuspendedRefused) {
  auto image = testImage();
  uint8_t sha[32];
  mockSha256(image, sha);
  std::string reply = stage(image);   // accepted while the battery is fine
  auto token = armTokenOf(reply);
  suspendBattery();                   // gate engages before the app's OP_START arrives
  auto body = makeStartBody((uint32_t)image.size(), sha, testTargetId(), token.data());
  auto pkt = frame(OTA_OP_START, 0, body);
  feed(pkt);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
  EXPECT_NE(statusLine().find("err=2"), std::string::npos);
}

TEST_F(OtaTest, ArmWithNullRngRefused) {
  // a board without an RNG can be attacked the same way as any other
  // uninitialised path: refuse rather than arm
  FakeSlotIo naked_slot;
  MockBoard naked_board;
  BatteryGate naked_gate;
  naked_gate.begin(&fs);
  OtaUpdate naked;   // outlives the slot io / board / gate (reverse declaration)
  naked.setSlotIo(&naked_slot);
  naked.begin(&fs, &naked_gate, &naked_board, "test-fw-1.0.0", nullptr);
  char reply[160];
  auto image = testImage();
  uint8_t sha[32];
  mockSha256(image, sha);
  char sha_hex[65];
  for (int i = 0; i < 32; i++) snprintf(sha_hex + i * 2, 3, "%02x", sha[i]);
  EXPECT_FALSE(naked.stageCommand("8", sha_hex, "1.2.3", reply));
  EXPECT_TRUE(strstr(reply, "Err - failed") != nullptr);
}

TEST_F(OtaTest, StageCliRejectsZeroSize) {
  char reply[160];
  uint8_t sha[32] = {0};
  char sha_hex[65];
  for (int i = 0; i < 32; i++) snprintf(sha_hex + i * 2, 3, "%02x", sha[i]);
  EXPECT_FALSE(ota.stageCommand("0", sha_hex, "1.2.3", reply));
  EXPECT_NE(std::string(reply).find("Err - range"), std::string::npos);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
}

TEST_F(OtaTest, StageCliRefusesAnImageTheSlotCannotHold) {
  char reply[160];
  uint8_t sha[32] = {0};
  char sha_hex[65];
  for (int i = 0; i < 32; i++) snprintf(sha_hex + i * 2, 3, "%02x", sha[i]);
  char size_str[24];
  snprintf(size_str, sizeof size_str, "%lu", (unsigned long)slot.slot_size + 1);
  EXPECT_FALSE(ota.stageCommand(size_str, sha_hex, "1.2.3", reply));
  EXPECT_NE(std::string(reply).find("Err - range"), std::string::npos);
}

// The session is the last word on whether the slot can hold the image: an
// armed size that no longer fits is refused at OP_START (err=3, slot).
TEST_F(OtaTest, StartRefusesASizeTheSlotCannotHold) {
  auto image = testImage(64);
  auto token = armTokenOf(stage(image));
  slot.slot_size = 32;                     // the slot cannot hold 64 bytes
  uint8_t sha[32];
  mockSha256(image, sha);
  auto body = makeStartBody((uint32_t)image.size(), sha, testTargetId(), token.data());
  feed(frame(OTA_OP_START, 0, body));
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
  EXPECT_NE(statusLine().find("err=3"), std::string::npos);
}

TEST_F(OtaTest, RejectsStartWithNonZeroSeq) {
  auto image = testImage();
  uint8_t sha[32];
  mockSha256(image, sha);
  std::string reply = stage(image);
  auto token = armTokenOf(reply);
  auto body = makeStartBody((uint32_t)image.size(), sha, testTargetId(), token.data());
  auto pkt = frame(OTA_OP_START, 5, body);
  feed(pkt);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
}

TEST_F(OtaTest, RejectsSecondStartWhileArmed) {
  auto image = testImage();
  arm(image);
  arm(image);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Staging);
}

TEST_F(OtaTest, AskGetsReportResponse) {
  auto image = testImage();
  arm(image);
  ASSERT_EQ(ota.state(), OtaUpdate::State::Staging);
  auto report = sendAsk();
  ASSERT_EQ(report.size(), 7u);
  EXPECT_EQ(report[0], OTA_MAGIC0);
  EXPECT_EQ(report[1], OTA_MAGIC1);
  EXPECT_EQ(report[2], OTA_OP_REPORT);
  EXPECT_EQ(report[3] | (report[4] << 8), 1);               // next_expected
}

TEST_F(OtaTest, AskWithStrayBodyGetsNoReply) {
  auto image = testImage();
  arm(image);
  ASSERT_EQ(ota.state(), OtaUpdate::State::Staging);
  // OP_ASK carries no body; a stray byte is not an ask.
  std::vector<uint8_t> p = {OTA_MAGIC0, OTA_MAGIC1, OTA_OP_ASK, 0x00};
  uint16_t crc = crc16_ccitt(p.data(), p.size());
  p.push_back((uint8_t)(crc & 0xFF));
  p.push_back((uint8_t)(crc >> 8));
  auto report = feed(p);
  EXPECT_TRUE(report.empty());
}

// ============================================================
// OP_INFO — the negotiation handshake (answered in any state)
// ============================================================

TEST_F(OtaTest, InfoReportAnswersWhenIdle) {
  auto report = feed(infoFrame());
  ASSERT_EQ(report.size(), OTA_INFO_REPORT_LEN);
  EXPECT_EQ(report[0], OTA_MAGIC0);
  EXPECT_EQ(report[1], OTA_MAGIC1);
  EXPECT_EQ(report[2], OTA_OP_INFO_REPORT);
  // frame CRC is valid
  uint16_t stored = (uint16_t)report[report.size() - 2] | ((uint16_t)report[report.size() - 1] << 8);
  EXPECT_EQ(crc16_ccitt(report.data(), report.size() - 2), stored);
  const uint8_t* body = report.data() + 3;
  EXPECT_EQ(body[0], OTA_WIRE_VERSION);
  EXPECT_EQ(le32From(body + 1), testTargetId());
  EXPECT_EQ(le32From(body + 5), 0x200000u);                       // FakeSlotIo slot size
  EXPECT_EQ(body[9] | (body[10] << 8), (uint16_t)OTA_MAX_LITERAL);
  EXPECT_EQ(le32From(body + 11),
            (uint32_t)(OTA_FEAT_DELTA | OTA_FEAT_APPLY | OTA_FEAT_BLOCK_HASH |
                       OTA_FEAT_STAGED_HASH | OTA_FEAT_STATUS | OTA_FEAT_PING |
                       (OTA_SACK_DEPTH > 0 ? OTA_FEAT_SACK : 0) |
                       OTA_FEAT_STREAM));
  // The fake slot holds no ESP image, so the running sha is reported as
  // unknown (all zeros) rather than as a hash of erase fill.
  for (size_t k = 0; k < 32; k++) EXPECT_EQ(body[OTA_INFO_RUNNING_SHA_OFF + k], 0u);
  EXPECT_STREQ((const char*)(body + OTA_INFO_RUNNING_VER_OFF), "test-fw-1.0.0");
}

// A synthetic ESP app image: 24-byte header (magic, segment count, chip id,
// hash_appended), one 400-byte segment, the checksum byte, padding to 16 and,
// when `with_digest`, the appended SHA-256 that esptool writes by default.
static std::vector<uint8_t> syntheticImage(bool with_digest, uint8_t fill = 0x5A) {
  const size_t seg_len = 400;
  std::vector<uint8_t> img(24 + 8 + seg_len, 0);
  img[0] = 0xE9;
  img[1] = 1;
  img[0x0c] = 9;                          // chip id: ESP32-S3
  img[0x17] = with_digest ? 1 : 0;         // hash_appended
  img[24 + 4] = (uint8_t)(seg_len & 0xFF);
  img[24 + 5] = (uint8_t)((seg_len >> 8) & 0xFF);
  img[24 + 6] = (uint8_t)((seg_len >> 16) & 0xFF);
  for (size_t k = 0; k < seg_len; k++) img[24 + 8 + k] = (uint8_t)(fill + k);
  img.resize((img.size() + 1 + 15) & ~(size_t)15);   // + checksum, padded to 16
  if (with_digest) {
    uint8_t digest[32];
    mockSha256(img, digest);
    img.insert(img.end(), digest, digest + 32);
  }
  return img;
}

TEST_F(OtaTest, ProcessQueryAnswersReadOnlyOpsOnly) {
  uint8_t report[OTA_REPORT_MAX];
  auto info = infoFrame();
  size_t n = OtaOpsCore::processQuery(&ota, info.data(), info.size(), report,
                                     sizeof(report));
  ASSERT_EQ(n, OTA_INFO_REPORT_LEN);
  EXPECT_EQ(report[0], OTA_MAGIC0);
  EXPECT_EQ(report[2], OTA_OP_INFO_REPORT);

  auto status = bodyFrame(OTA_OP_STATUS, {});
  n = OtaOpsCore::processQuery(&ota, status.data(), status.size(), report,
                               sizeof(report));
  ASSERT_EQ(n, OTA_STATUS_REPORT_LEN);
  EXPECT_EQ(report[2], OTA_OP_STATUS_REPORT);
  auto ping = bodyFrame(OTA_OP_PING, {0x11, 0x22});
  n = OtaOpsCore::processQuery(&ota, ping.data(), ping.size(), report,
                               sizeof(report));
  ASSERT_EQ(n, 3u + 2u + 2u);
  EXPECT_EQ(report[2], OTA_OP_PING_REPORT);
  auto block = bodyFrame(OTA_OP_BLOCK_HASH, {0});
  n = OtaOpsCore::processQuery(&ota, block.data(), block.size(), report,
                               sizeof(report));
  ASSERT_EQ(n, OTA_HASH_META_LEN);
  EXPECT_EQ(report[2], OTA_OP_BLOCK_HASH_REPORT);
  auto staged = bodyFrame(OTA_OP_STAGED_HASH, {0});
  n = OtaOpsCore::processQuery(&ota, staged.data(), staged.size(), report,
                               sizeof(report));
  ASSERT_EQ(n, OTA_HASH_META_LEN);
  EXPECT_EQ(report[2], OTA_OP_STAGED_HASH_REPORT);

  // Staging and stream control ops are never accepted as raw queries, even
  // with a valid frame CRC.
  auto start = frame(OTA_OP_START, 0, {});
  EXPECT_EQ(OtaOpsCore::processQuery(&ota, start.data(), start.size(), report,
                                     sizeof(report)),
            0u);
  auto ask = askFrame();
  EXPECT_EQ(OtaOpsCore::processQuery(&ota, ask.data(), ask.size(), report,
                                     sizeof(report)),
            0u);
  // A malformed frame is refused without touching the session.
  uint8_t bad[] = {OTA_MAGIC0, OTA_MAGIC1, OTA_OP_INFO, 0, 0};
  EXPECT_EQ(OtaOpsCore::processQuery(&ota, bad, sizeof(bad), report,
                                     sizeof(report)),
            0u);
}

TEST_F(OtaTest, InfoReportHashesTheRunningImageBytes) {
  auto image = syntheticImage(/*with_digest=*/true);
  std::copy(image.begin(), image.end(), slot.source.begin());
  auto report = feed(infoFrame());
  ASSERT_EQ(report.size(), OTA_INFO_REPORT_LEN);
  uint8_t expect[32];
  mockSha256(image, expect);   // the whole .bin, digest included
  EXPECT_EQ(memcmp(report.data() + 3 + OTA_INFO_RUNNING_SHA_OFF, expect, 32), 0);
  // One pass over the image plus the appended digest check; reading the image
  // twice for the digest verification would double source_read_bytes.
  EXPECT_EQ(slot.source_read_bytes, image.size() + 32u);
}

TEST_F(OtaTest, InfoReportHashesImageWithoutAppendedDigest) {
  auto image = syntheticImage(/*with_digest=*/false);
  std::copy(image.begin(), image.end(), slot.source.begin());
  auto report = feed(infoFrame());
  ASSERT_EQ(report.size(), OTA_INFO_REPORT_LEN);
  uint8_t expect[32];
  mockSha256(image, expect);   // ends at the padded checksum
  EXPECT_EQ(memcmp(report.data() + 3 + OTA_INFO_RUNNING_SHA_OFF, expect, 32), 0);
}

// ============================================================
// OP_BLOCK_HASH — the read-only diff oracle
// ============================================================

static std::vector<uint8_t> hashFrame(
    const std::vector<std::pair<uint32_t, uint32_t>>& ranges) {
  std::vector<uint8_t> body;
  body.push_back((uint8_t)ranges.size());
  for (const auto& r : ranges) {
    for (int i = 0; i < 4; i++) body.push_back((uint8_t)(r.first >> (8 * i)));
    for (int i = 0; i < 4; i++) body.push_back((uint8_t)(r.second >> (8 * i)));
  }
  return bodyFrame(OTA_OP_BLOCK_HASH, body);
}

static uint8_t hashStatus(const std::vector<uint8_t>& report, size_t i) {
  return report[3 + 5 + i * (4 + 1 + OTA_HASH_LEN) + 4];
}

static const uint8_t* hashDigest(const std::vector<uint8_t>& report, size_t i) {
  return report.data() + 3 + 5 + i * (4 + 1 + OTA_HASH_LEN) + 5;
}

static std::vector<uint8_t> rawDeflate(const std::vector<uint8_t>& data) {
  z_stream z;
  memset(&z, 0, sizeof(z));
#ifdef OTA_HOST_UZLIB
  const int wbits = -12;   // the uzlib ring is 4 KiB; encode for it
#else
  const int wbits = -15;
#endif
  deflateInit2(&z, 9, Z_DEFLATED, wbits, 9, Z_DEFAULT_STRATEGY);
  z.next_in = const_cast<Bytef*>(data.data());
  z.avail_in = data.size();
  std::vector<uint8_t> out(data.size() + 1024);
  z.next_out = out.data();
  z.avail_out = out.size();
  deflate(&z, Z_FINISH);
  size_t n = out.size() - z.avail_out;
  deflateEnd(&z);
  out.resize(n);
  return out;
}

static std::vector<uint8_t> literalZBody(uint32_t orig_len, uint16_t comp_total,
                                         uint8_t flags,
                                         const std::vector<uint8_t>& chunk) {
  std::vector<uint8_t> body;
  for (int i = 0; i < 4; i++) body.push_back((uint8_t)(orig_len >> (8 * i)));
  body.push_back((uint8_t)(comp_total & 0xFF));
  body.push_back((uint8_t)(comp_total >> 8));
  body.push_back(flags);
  body.insert(body.end(), chunk.begin(), chunk.end());
  return body;
}

uint16_t OtaTest::sendStreamBlock(const std::vector<uint8_t>& plain, uint16_t seq) {
  auto comp = rawDeflate(plain);
  size_t at = 0;
  while (at < comp.size()) {
    size_t n = comp.size() - at;
    if (n > OTA_LZ_MAX_DATA) n = OTA_LZ_MAX_DATA;
    uint8_t flags = (at == 0 ? OTA_LZ_START : 0) |
                    (at + n == comp.size() ? OTA_LZ_END : 0);
    std::vector<uint8_t> chunk(comp.begin() + at, comp.begin() + at + n);
    feed(frame(OTA_OP_STREAM_CHUNK, seq++,
               literalZBody((uint32_t)plain.size(), (uint16_t)comp.size(), flags,
                            chunk)));
    at += n;
  }
  return seq;
}

static void tokLe16(std::vector<uint8_t>& v, uint16_t x) {
  v.push_back((uint8_t)(x & 0xFF));
  v.push_back((uint8_t)(x >> 8));
}

static void tokLe32(std::vector<uint8_t>& v, uint32_t x) {
  for (int i = 0; i < 4; i++) v.push_back((uint8_t)(x >> (8 * i)));
}

static std::vector<uint8_t> streamCopyTok(uint32_t off, uint16_t len) {
  std::vector<uint8_t> v = {OTA_TOK_COPY};
  tokLe32(v, off);
  tokLe16(v, len);
  return v;
}

static std::vector<uint8_t> streamLitTok(const std::vector<uint8_t>& data) {
  std::vector<uint8_t> v = {OTA_TOK_LIT};
  tokLe16(v, (uint16_t)data.size());
  v.insert(v.end(), data.begin(), data.end());
  return v;
}

static std::vector<uint8_t> streamPatchTok(
    uint32_t off, uint16_t len,
    const std::vector<std::pair<uint16_t, std::vector<uint8_t>>>& runs) {
  std::vector<uint8_t> v = {OTA_TOK_PATCH};
  tokLe32(v, off);
  tokLe16(v, len);
  v.push_back((uint8_t)runs.size());
  for (const auto& r : runs) {
    tokLe16(v, r.first);
    tokLe16(v, (uint16_t)r.second.size());
    v.insert(v.end(), r.second.begin(), r.second.end());
  }
  return v;
}

static void appendTok(std::vector<uint8_t>& dst, const std::vector<uint8_t>& tok) {
  dst.insert(dst.end(), tok.begin(), tok.end());
}

TEST_F(OtaTest, CompressedLiteralOpsRebuildTheImage) {
  // A pseudo-random image whose deflate stream is larger than one op frame.
  std::vector<uint8_t> image(8192);
  uint32_t x = 0x12345678;
  for (size_t i = 0; i < image.size(); i++) {
    x = x * 1664525u + 1013904223u;
    image[i] = (uint8_t)(x >> 24);
  }
  auto comp = rawDeflate(image);
  ASSERT_GT(comp.size(), (size_t)OTA_LZ_MAX_DATA);

  uint16_t seq = 1;
  size_t at = 0;
  while (at < comp.size()) {
    size_t n = comp.size() - at;
    if (n > OTA_LZ_MAX_DATA) n = OTA_LZ_MAX_DATA;
    uint8_t flags = (at == 0 ? OTA_LZ_START : 0) |
                    (at + n == comp.size() ? OTA_LZ_END : 0);
    std::vector<uint8_t> chunk(comp.begin() + at, comp.begin() + at + n);
    feed(frame(OTA_OP_LITERAL_Z, seq++,
               literalZBody(image.size(), comp.size(), flags, chunk)));
    at += n;
  }
  // The ops above were sent without an arm; verify the framing is inert, then
  // run the same stream inside a real staged session.
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);

  arm(image);
  seq = 1;
  at = 0;
  while (at < comp.size()) {
    size_t n = comp.size() - at;
    if (n > OTA_LZ_MAX_DATA) n = OTA_LZ_MAX_DATA;
    uint8_t flags = (at == 0 ? OTA_LZ_START : 0) |
                    (at + n == comp.size() ? OTA_LZ_END : 0);
    std::vector<uint8_t> chunk(comp.begin() + at, comp.begin() + at + n);
    feed(frame(OTA_OP_LITERAL_Z, seq++,
               literalZBody(image.size(), comp.size(), flags, chunk)));
    at += n;
  }
  sendEnd(seq);
  ASSERT_EQ(ota.state(), OtaUpdate::State::Ready);
  EXPECT_EQ(slot.staged, image);
}

TEST_F(OtaTest, CompressedLiteralStreamWithMissingEndFailsStaging) {
  auto image = syntheticImage(/*with_digest=*/true);
  auto comp = rawDeflate(image);
  arm(image);
  std::vector<uint8_t> chunk(comp.begin(), comp.end());
  feed(frame(OTA_OP_LITERAL_Z, 1,
             literalZBody(image.size(), comp.size(), OTA_LZ_START, chunk)));
  // No END flag and then OP_END: the unfinished stream must be refused.
  sendEnd(2);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
}

TEST_F(OtaTest, CompressedLiteralOddChunkSizesRebuildImage) {
  // Chunk boundaries at hostile sizes (1 byte upward): the streaming
  // inflater must resume exactly, whatever the feeder chunking is. This
  // is the rollback path under the uzlib env.
  std::vector<uint8_t> image(8192);
  uint32_t x = 0x9E3779B9u;
  for (size_t i = 0; i < image.size(); i++) {
    x = x * 1664525u + 1013904223u;
    image[i] = (uint8_t)(x >> 24);
  }
  auto comp = rawDeflate(image);
  arm(image);
  static const size_t sizes[] = {1, 7, 13, 124, 3, 64, 124, 5};
  uint16_t seq = 1;
  size_t at = 0;
  for (size_t k = 0; at < comp.size(); k++) {
    size_t n = sizes[k % (sizeof(sizes) / sizeof(sizes[0]))];
    if (n > comp.size() - at) n = comp.size() - at;
    uint8_t flags = (at == 0 ? OTA_LZ_START : 0) |
                    (at + n == comp.size() ? OTA_LZ_END : 0);
    std::vector<uint8_t> chunk(comp.begin() + at, comp.begin() + at + n);
    feed(frame(OTA_OP_LITERAL_Z, seq++,
               literalZBody((uint32_t)image.size(), (uint16_t)comp.size(),
                            flags, chunk)));
    at += n;
  }
  sendEnd(seq);
  ASSERT_EQ(ota.state(), OtaUpdate::State::Ready);
  EXPECT_EQ(slot.staged, image);
}

TEST_F(OtaTest, CompressedLiteralWithInvalidDistanceCodeAborts) {
  // Hand-built dynamic-Huffman stream: literal 'A', a length-257 match,
  // then distance bits `1` + fifteen `0`s. The distance alphabet has a
  // single 1-bit code (`0`), so the decoder consumes 16 bits without a
  // match; tinf_decode_symbol reports TINF_DATA_ERROR (-3), which must
  // abort staging, never index dist_bits[-3] (UBSan bounds catches the
  // regression under native_ota_uzlib).
  auto image = testImage(64);
  arm(image);
  static const uint8_t crafted[] = {0x0d, 0xc0, 0x81, 0x00, 0x00, 0x00, 0x00, 0x80,
                                    0x20, 0xb6, 0xfc, 0xa5, 0x3e, 0x07, 0x00, 0x00};
  std::vector<uint8_t> chunk(crafted, crafted + sizeof(crafted));
  feed(frame(OTA_OP_LITERAL_Z, 1,
             literalZBody(10, (uint16_t)chunk.size(),
                          OTA_LZ_START | OTA_LZ_END, chunk)));
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
}

TEST_F(OtaTest, CopyInsideCompressedLiteralAborts) {
  auto image = testImage(128);
  auto comp = rawDeflate(image);
  ASSERT_GT(comp.size(), (size_t)2);
  arm(image);
  std::vector<uint8_t> chunk(comp.begin(), comp.begin() + comp.size() / 2);
  feed(frame(OTA_OP_LITERAL_Z, 1,
             literalZBody((uint32_t)image.size(), (uint16_t)comp.size(),
                          OTA_LZ_START, chunk)));
  sendCopy(2, 0, 1);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
}

TEST_F(OtaTest, StreamCopyAndLitTokensRebuildTheImage) {
  auto source = testImage(520);
  std::copy(source.begin(), source.end(), slot.source.begin());
  std::vector<uint8_t> middle = {'h', 'e', 'l', 'l', 'o', ' ', 's', 't', 'r', 'e', 'a', 'm'};
  std::vector<uint8_t> image(source.begin() + 10, source.begin() + 300);
  image.insert(image.end(), middle.begin(), middle.end());
  image.insert(image.end(), source.begin(), source.begin() + 100);
  arm(image);
  std::vector<uint8_t> plain;
  appendTok(plain, streamCopyTok(10, 290));
  appendTok(plain, streamLitTok(middle));
  appendTok(plain, streamCopyTok(0, 100));
  uint16_t seq = sendStreamBlock(plain, 1);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Staging);
  sendEnd(seq);
  ASSERT_EQ(ota.state(), OtaUpdate::State::Ready);
  EXPECT_EQ(slot.staged, image);
}

TEST_F(OtaTest, StreamPatchTokenOverlaysRunsOnBaseSlice) {
  auto source = testImage(520);
  std::copy(source.begin(), source.end(), slot.source.begin());
  std::vector<uint8_t> image(source.begin() + 200, source.begin() + 300);
  image[10] = 1; image[11] = 2; image[12] = 3; image[13] = 4;
  image[50] = 9; image[51] = 9;
  arm(image);
  std::vector<uint8_t> plain;
  appendTok(plain,
            streamPatchTok(200, 100,
                           {{10, {1, 2, 3, 4}}, {50, {9, 9}}}));
  uint16_t seq = sendStreamBlock(plain, 1);
  sendEnd(seq);
  ASSERT_EQ(ota.state(), OtaUpdate::State::Ready);
  EXPECT_EQ(slot.staged, image);
}

TEST_F(OtaTest, StreamUnknownAndTruncatedTokensAbort) {
  auto image = testImage(64);
  arm(image);
  sendStreamBlock({0x42, 1, 2, 3}, 1);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
}

TEST_F(OtaTest, StreamTruncatedCopyTokenAborts) {
  auto image = testImage(64);
  arm(image);
  sendStreamBlock({OTA_TOK_COPY, 1, 0}, 1);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
}

TEST_F(OtaTest, StreamCopyPastRunningImageAborts) {
  auto image = testImage(64);
  arm(image);
  std::vector<uint8_t> plain;
  appendTok(plain, streamCopyTok((uint32_t)slot.source.size() - 10, 64));
  sendStreamBlock(plain, 1);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
}

TEST_F(OtaTest, StreamPatchRunsOutOfOrderAbort) {
  auto source = testImage(520);
  std::copy(source.begin(), source.end(), slot.source.begin());
  auto image = testImage(64);
  arm(image);
  std::vector<uint8_t> plain;
  appendTok(plain,
            streamPatchTok(0, 100,
                           {{50, {9, 9}}, {10, {1, 2, 3, 4}}}));
  sendStreamBlock(plain, 1);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
}

TEST_F(OtaTest, StreamMidBlockAskAndResume) {
  // A block too big for one chunk: after the first chunk the node has
  // consumed the op but applied nothing; an ask reports the chunk seq and
  // the rest of the block still lands.
  std::vector<uint8_t> payload(3000);
  for (size_t i = 0; i < payload.size(); i++) payload[i] = (uint8_t)(i * 31 + 7);
  std::vector<uint8_t> plain;
  appendTok(plain, streamLitTok(payload));
  auto comp = rawDeflate(plain);
  ASSERT_GT(comp.size(), (size_t)OTA_LZ_MAX_DATA);
  arm(payload);
  std::vector<uint8_t> first(comp.begin(), comp.begin() + OTA_LZ_MAX_DATA);
  feed(frame(OTA_OP_STREAM_CHUNK, 1,
             literalZBody((uint32_t)plain.size(), (uint16_t)comp.size(),
                          OTA_LZ_START, first)));
  EXPECT_EQ(ota.state(), OtaUpdate::State::Staging);
  EXPECT_TRUE(slot.staged.empty());
  auto report = sendAsk();
  ASSERT_EQ(report.size(), 7u);
  EXPECT_EQ(report[3] | (report[4] << 8), 2);
  uint16_t seq = 2;
  size_t at = OTA_LZ_MAX_DATA;
  while (at < comp.size()) {
    size_t n = comp.size() - at;
    if (n > OTA_LZ_MAX_DATA) n = OTA_LZ_MAX_DATA;
    uint8_t flags = (at + n == comp.size() ? OTA_LZ_END : 0);
    std::vector<uint8_t> chunk(comp.begin() + at, comp.begin() + at + n);
    feed(frame(OTA_OP_STREAM_CHUNK, seq++,
               literalZBody((uint32_t)plain.size(), (uint16_t)comp.size(),
                            flags, chunk)));
    at += n;
  }
  sendEnd(seq);
  ASSERT_EQ(ota.state(), OtaUpdate::State::Ready);
  EXPECT_EQ(slot.staged, payload);
}

TEST_F(OtaTest, StreamPlainOverflowPastBlockCapAborts) {
  // The header claims a legal 4 KiB block but the DEFLATE stream
  // inflates past it: the emit cap refuses, staging aborts, and the
  // RAM buffer is never overrun.
  auto image = testImage(128);
  arm(image);
  std::vector<uint8_t> plain;
  appendTok(plain, streamLitTok(std::vector<uint8_t>(5000, 0x41)));
  auto comp = rawDeflate(plain);
  uint16_t seq = 1;
  size_t at = 0;
  while (at < comp.size()) {
    size_t n = comp.size() - at;
    if (n > OTA_LZ_MAX_DATA) n = OTA_LZ_MAX_DATA;
    uint8_t flags = (at == 0 ? OTA_LZ_START : 0) |
                    (at + n == comp.size() ? OTA_LZ_END : 0);
    std::vector<uint8_t> chunk(comp.begin() + at, comp.begin() + at + n);
    feed(frame(OTA_OP_STREAM_CHUNK, seq++,
               literalZBody(OTA_STREAM_BLOCK_MAX, (uint16_t)comp.size(),
                            flags, chunk)));
    at += n;
  }
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
}

TEST_F(OtaTest, StreamChunkThenPlainLiteralAborts) {
  auto image = testImage(128);
  arm(image);
  std::vector<uint8_t> plain;
  appendTok(plain, streamLitTok(std::vector<uint8_t>(64, 0x41)));
  auto comp = rawDeflate(plain);
  feed(frame(OTA_OP_STREAM_CHUNK, 1,
             literalZBody((uint32_t)plain.size(), (uint16_t)comp.size(),
                          OTA_LZ_START, comp)));
  sendLiteral(2, {1, 2, 3});
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
}

TEST_F(OtaTest, StreamOversizeBlockHeaderRefused) {
  auto image = testImage(64);
  arm(image);
  feed(frame(OTA_OP_STREAM_CHUNK, 1,
             literalZBody(OTA_STREAM_BLOCK_MAX + 1, 10, OTA_LZ_START,
                          std::vector<uint8_t>(10, 0x55))));
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
}

TEST_F(OtaTest, StreamBadDeflateAborts) {
  auto image = testImage(64);
  arm(image);
  std::vector<uint8_t> garbage(20, 0xA5);
  feed(frame(OTA_OP_STREAM_CHUNK, 1,
             literalZBody(100, (uint16_t)garbage.size(),
                          OTA_LZ_START | OTA_LZ_END, garbage)));
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
}

TEST_F(OtaTest, BlockHashMetadataReportsSizeSegmentsAndWholeHash) {
  auto image = syntheticImage(/*with_digest=*/true);
  std::copy(image.begin(), image.end(), slot.source.begin());
  auto report = feed(hashFrame({}));
  ASSERT_EQ(report.size(), OTA_HASH_META_LEN);
  EXPECT_EQ(report[2], OTA_OP_BLOCK_HASH_REPORT);
  const uint8_t* body = report.data() + 3;
  EXPECT_EQ(le32From(body), (uint32_t)image.size());
  EXPECT_EQ(body[4], 0u);                       // metadata marker
  ASSERT_EQ(body[5], 1u);                       // one program segment
  EXPECT_EQ(le32From(body + 6), 32u);           // payload starts after the header
  EXPECT_EQ(le32From(body + 10), 400u);         // its length
  uint8_t expect[32];
  mockSha256(image, expect);
  EXPECT_EQ(memcmp(body + 6 + OTA_HASH_MAX_SEGS * 8, expect, 32), 0);
}

TEST_F(OtaTest, BlockHashHashesRequestedRanges) {
  auto image = syntheticImage(/*with_digest=*/true);
  std::copy(image.begin(), image.end(), slot.source.begin());
  // Four hash calculations in one call — the whole point of the batch.
  auto report = feed(hashFrame({{0, 16}, {32, 400}, {0, 0}, {448, 32}}));
  ASSERT_EQ(report.size(), OTA_HASH_RANGE_LEN(4));
  for (int i = 0; i < 4; i++) {
    EXPECT_EQ(hashStatus(report, i), 0u) << "range " << i;
  }
  const size_t lengths[4] = {16, 400, image.size(), 32};
  const size_t offsets[4] = {0, 32, 0, 448};
  for (int i = 0; i < 4; i++) {
    uint8_t expect[32];
    mockSha256(std::vector<uint8_t>(image.begin() + offsets[i],
                                    image.begin() + offsets[i] + lengths[i]), expect);
    EXPECT_EQ(memcmp(hashDigest(report, i), expect, 32), 0) << "range " << i;
  }
}

TEST_F(OtaTest, BlockHashRejectsAliasedAndOversizedRanges) {
  auto image = syntheticImage(/*with_digest=*/true);
  std::copy(image.begin(), image.end(), slot.source.begin());
  auto report = feed(hashFrame({{1, 16},        // misaligned
                                {0, image.size() + 16},  // out of bounds
                                {32, OTA_HASH_MAX_RANGE + 4},  // too long
                                {image.size(), 0}}));    // empty tail: hashed
  ASSERT_EQ(report.size(), OTA_HASH_RANGE_LEN(4));
  EXPECT_EQ(hashStatus(report, 0), 3u);
  EXPECT_EQ(hashStatus(report, 1), 1u);
  EXPECT_EQ(hashStatus(report, 2), 3u);
  EXPECT_EQ(hashStatus(report, 3), 0u);
}

TEST_F(OtaTest, BlockHashIsReadOnlyInEverySessionState) {
  auto image = syntheticImage(/*with_digest=*/true);
  std::copy(image.begin(), image.end(), slot.source.begin());
  auto metadata = hashFrame({});
  ASSERT_EQ(feed(metadata).size(), OTA_HASH_META_LEN);   // Idle
  ASSERT_EQ(ota.state(), OtaUpdate::State::Idle);

  arm(image);
  ASSERT_EQ(feed(metadata).size(), OTA_HASH_META_LEN);   // Staging
  EXPECT_EQ(ota.state(), OtaUpdate::State::Staging);
  EXPECT_EQ(slot.staged.size(), 0u);                     // no writes by the oracle

  sendLiteral(1, image);
  sendEnd(2);
  ASSERT_EQ(ota.state(), OtaUpdate::State::Ready);
  ASSERT_EQ(feed(metadata).size(), OTA_HASH_META_LEN);   // Ready
  EXPECT_EQ(ota.state(), OtaUpdate::State::Ready);
}

TEST_F(OtaTest, BlockHashWorksAfterAFailedStaging) {
  auto image = syntheticImage(/*with_digest=*/true);
  std::copy(image.begin(), image.end(), slot.source.begin());
  arm(image);
  sendCopy(1, 0xFFFFFF00u, 16);                  // out of bounds → Error
  ASSERT_EQ(ota.state(), OtaUpdate::State::Error);
  ASSERT_EQ(feed(hashFrame({{0, 16}})).size(), OTA_HASH_RANGE_LEN(1));
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
}

static uint64_t rollingTest(const std::vector<uint8_t>& d, size_t at, size_t len) {
  uint64_t h = 0;
  for (size_t i = 0; i < len; i++) h = h * 0x00000100000001B3ull + d[at + i];
  return h;
}

static std::vector<uint8_t> findFrame(uint32_t len, uint32_t start, uint32_t end,
                                      const std::vector<uint64_t>& wants) {
  std::vector<uint8_t> body;
  for (int i = 0; i < 4; i++) body.push_back((uint8_t)(len >> (8 * i)));
  for (int i = 0; i < 4; i++) body.push_back((uint8_t)(start >> (8 * i)));
  for (int i = 0; i < 4; i++) body.push_back((uint8_t)(end >> (8 * i)));
  body.push_back((uint8_t)wants.size());
  for (auto w : wants) {
    for (int i = 0; i < 8; i++) body.push_back((uint8_t)(w >> (8 * i)));
  }
  return bodyFrame(OTA_OP_BLOCK_FIND, body);
}

static std::vector<int> findHits(const std::vector<uint8_t>& report, size_t i) {
  size_t at = 4;
  for (size_t k = 0; k < i; k++) {
    uint8_t n = report[at++];
    at += n * 4;
  }
  std::vector<int> out;
  uint8_t n = report[at++];
  for (uint8_t k = 0; k < n; k++) {
    out.push_back((int)le32From(report.data() + at));
    at += 4;
  }
  return out;
}

TEST_F(OtaTest, BlockFindLocatesShiftedBlocksInOneScan) {
  auto image = syntheticImage(/*with_digest=*/true);
  std::copy(image.begin(), image.end(), slot.source.begin());
  const uint64_t want = rollingTest(image, 32, 16);
  const uint64_t bogus = want ^ 0x12345678ull;
  auto report = feed(findFrame(16, 0, (uint32_t)image.size(),
                               {bogus, want, want + 1}));
  ASSERT_FALSE(report.empty());
  ASSERT_EQ(report[2], OTA_OP_BLOCK_FIND_REPORT);
  EXPECT_TRUE(findHits(report, 0).empty());
  auto hits = findHits(report, 1);
  ASSERT_FALSE(hits.empty());
  EXPECT_TRUE(std::find(hits.begin(), hits.end(), 32) != hits.end());
  EXPECT_TRUE(findHits(report, 2).empty());
}

TEST_F(OtaTest, BlockFindRejectsBadRangesWithoutDisturbingStaging) {
  auto image = syntheticImage(/*with_digest=*/true);
  std::copy(image.begin(), image.end(), slot.source.begin());
  arm(image);
  const uint64_t want = rollingTest(image, 32, 16);
  // Misaligned start, end past the image, and zero length all produce no reply.
  EXPECT_TRUE(feed(findFrame(16, 1, (uint32_t)image.size(), {want})).empty());
  EXPECT_TRUE(feed(findFrame(16, 0, (uint32_t)image.size() + 4, {want})).empty());
  EXPECT_TRUE(feed(findFrame(0, 0, (uint32_t)image.size(), {want})).empty());
  EXPECT_EQ(ota.state(), OtaUpdate::State::Staging);
}

TEST_F(OtaTest, BlockFindSpanningManyReadChunksFindsEveryFingerprint) {
  // The bulk read-ahead refills every 1 KB; make the scan cross dozens of
  // chunks so an off-by-one in the refill path cannot hide in a small image.
  const uint32_t seg_len = 64 * 1024;
  std::vector<uint8_t> img(24 + 8 + seg_len, 0);
  img[0] = 0xE9;
  img[1] = 1;
  img[0x0c] = 9;
  img[0x17] = 1;                            // hash_appended
  img[24 + 4] = (uint8_t)(seg_len & 0xFF);
  img[24 + 5] = (uint8_t)((seg_len >> 8) & 0xFF);
  img[24 + 6] = (uint8_t)((seg_len >> 16) & 0xFF);
  uint32_t rng = 0x12345678;
  for (uint32_t k = 0; k < seg_len; k++) {
    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
    img[24 + 8 + k] = (uint8_t)rng;
  }
  img.resize((img.size() + 1 + 15) & ~(size_t)15);
  uint8_t digest[32];
  mockSha256(img, digest);
  img.insert(img.end(), digest, digest + 32);
  std::copy(img.begin(), img.end(), slot.source.begin());

  const uint32_t offsets[] = {0, 4096, 12288, 32768, 57344};
  std::vector<uint64_t> wants;
  for (auto o : offsets) wants.push_back(rollingTest(img, o, 32));
  auto report = feed(findFrame(32, 0, (uint32_t)img.size(), wants));
  ASSERT_FALSE(report.empty());
  ASSERT_EQ(report[2], OTA_OP_BLOCK_FIND_REPORT);
  for (size_t i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
    auto hits = findHits(report, i);
    EXPECT_TRUE(std::find(hits.begin(), hits.end(), (int)offsets[i]) != hits.end())
        << "fingerprint at " << offsets[i] << " not found";
  }
}

TEST_F(OtaTest, BlockHashWithoutAnImageReportsZeroSize) {
  // FakeSlotIo starts as erase fill, which is not an ESP app image.
  auto report = feed(hashFrame({}));
  ASSERT_EQ(report.size(), OTA_HASH_META_LEN);
  EXPECT_EQ(le32From(report.data() + 3), 0u);
  EXPECT_EQ(report[3 + 5], 0u);                  // no segments
  auto range = feed(hashFrame({{0, 16}}));
  ASSERT_EQ(range.size(), OTA_HASH_RANGE_LEN(1));
  EXPECT_EQ(hashStatus(range, 0), 3u);
}

TEST_F(OtaTest, StatusShaMatchesTheInfoReport) {
  auto image = syntheticImage(/*with_digest=*/true);
  std::copy(image.begin(), image.end(), slot.source.begin());
  auto report = feed(infoFrame());
  ASSERT_EQ(report.size(), OTA_INFO_REPORT_LEN);
  char expect_sha16[17];
  for (int k = 0; k < 8; k++)
    snprintf(expect_sha16 + k * 2, 3, "%02x", report[3 + OTA_INFO_RUNNING_SHA_OFF + k]);
  char reply[160];
  ota.formatStatus(reply, sizeof(reply));
  EXPECT_NE(strstr(reply, (std::string("sha=") + expect_sha16).c_str()), nullptr);
}

TEST_F(OtaTest, StatusShaIsZeroWhenTheSlotHoldsNoImage) {
  char reply[160];
  ota.formatStatus(reply, sizeof(reply));
  EXPECT_NE(strstr(reply, "sha=0000000000000000"), nullptr);
}

TEST_F(OtaTest, InfoReportAdvertisesTheReachableMaxLiteral) {
  // The largest OP_LITERAL that fits one MAX_PACKET_PAYLOAD request: the REQ
  // envelope (type + frame length), the op frame overhead and the literal's
  // own length prefix all come out of the datagram.
  EXPECT_EQ((size_t)OTA_MAX_LITERAL + 2 + OTA_FRAME_OVERHEAD + 2, (size_t)MAX_PACKET_PAYLOAD);
  auto report = feed(infoFrame());
  ASSERT_EQ(report.size(), OTA_INFO_REPORT_LEN);
  EXPECT_EQ(report[3 + 9] | (report[3 + 10] << 8), (uint16_t)OTA_MAX_LITERAL);
}

TEST_F(OtaTest, InfoReportAnswersDuringStaging) {
  auto image = testImage();
  arm(image);
  ASSERT_EQ(ota.state(), OtaUpdate::State::Staging);
  auto report = feed(infoFrame());
  ASSERT_EQ(report.size(), OTA_INFO_REPORT_LEN);
  EXPECT_EQ(report[2], OTA_OP_INFO_REPORT);
}

TEST_F(OtaTest, InfoReportAnswersAfterStagingError) {
  auto image = testImage(16);
  arm(image);
  sendLiteral(1, std::vector<uint8_t>(16, 0xFF));   // wrong bytes for the contract
  sendEnd(2);                                       // sha mismatch → err=4
  ASSERT_EQ(ota.state(), OtaUpdate::State::Error);
  auto report = feed(infoFrame());
  ASSERT_EQ(report.size(), OTA_INFO_REPORT_LEN);
  EXPECT_EQ(report[2], OTA_OP_INFO_REPORT);
}

TEST_F(OtaTest, InfoReportToleratesStrayBody) {
  auto report = feed(bodyFrame(OTA_OP_INFO, {0xDE, 0xAD, 0xBE, 0xEF}));
  ASSERT_EQ(report.size(), OTA_INFO_REPORT_LEN);
  EXPECT_EQ(report[2], OTA_OP_INFO_REPORT);
}

TEST_F(OtaTest, InfoReportOnUnwiredEngineAnswersWithZeros) {
  OtaUpdate fresh;   // never wired: no fs, slot io, rng, or firmware version
  std::vector<uint8_t> f = infoFrame();
  std::vector<uint8_t> report(OTA_REPORT_MAX, 0);
  size_t n = fresh.onFrame(f.data(), f.size(), report.data(), report.size());
  report.resize(n);
  ASSERT_EQ(report.size(), OTA_INFO_REPORT_LEN);
  const uint8_t* body = report.data() + 3;
  EXPECT_EQ(body[0], OTA_WIRE_VERSION);
  EXPECT_EQ(le32From(body + 1), testTargetId());   // OTA_PIO_ENV is fixed at compile time
  EXPECT_EQ(le32From(body + 5), 0u);    // no slot size without a slot io
  EXPECT_EQ(le32From(body + 11), 0u);   // no features without flash
  for (size_t i = OTA_INFO_RUNNING_VER_OFF; i < OTA_INFO_BODY; i++) {
    EXPECT_EQ(body[i], 0u);             // running version and sha are zero
  }
}

// ============================================================
// IN-ORDER OP APPLICATION
// ============================================================

TEST_F(OtaTest, AppliesLiteralsInOrder) {
  auto image = testImage(16);
  arm(image);
  std::vector<uint8_t> half1(image.begin(), image.begin() + 8);
  std::vector<uint8_t> half2(image.begin() + 8, image.end());
  sendLiteral(1, half1);
  sendLiteral(2, half2);
  EXPECT_NE(statusLine().find("off=16"), std::string::npos);
}

TEST_F(OtaTest, OutOfOrderOpsWaitForTheGap) {
  auto image = testImage(16);
  arm(image);
  std::vector<uint8_t> half2(image.begin() + 8, image.end());
  sendLiteral(2, half2);   // gap: seq 1 never arrived; nothing is written yet
  EXPECT_NE(statusLine().find("off=0"), std::string::npos);
  std::vector<uint8_t> half1(image.begin(), image.begin() + 8);
  sendLiteral(1, half1);
#if OTA_SACK_DEPTH > 0
  // Selective ack held seq 2 and applies it as soon as seq 1 lands.
  EXPECT_NE(statusLine().find("off=16"), std::string::npos);
#else
  EXPECT_NE(statusLine().find("off=8"), std::string::npos);   // seq 2 was dropped
#endif
}

TEST_F(OtaTest, GapReportedThenResentFromGap) {
  auto image = testImage(32);
  arm(image);
  std::vector<uint8_t> part(image.begin(), image.begin() + 8);
  sendLiteral(1, part);
  sendLiteral(4, part);   // dropped: seq 2 and 3 never arrived
  auto report = sendAsk();
  ASSERT_EQ(report.size(), 7u);
  EXPECT_EQ(report[2], OTA_OP_REPORT);
  EXPECT_EQ(report[3] | (report[4] << 8), 2);               // next_expected
  sendLiteral(2, part);
  sendLiteral(3, part);
  sendLiteral(4, part);
  EXPECT_NE(statusLine().find("off=32"), std::string::npos);
}

TEST_F(OtaTest, DuplicateOpIsIgnored) {
  auto image = testImage(16);
  arm(image);
  std::vector<uint8_t> half1(image.begin(), image.begin() + 8);
  sendLiteral(1, half1);
  sendLiteral(1, half1);   // duplicate
  EXPECT_NE(statusLine().find("off=8"), std::string::npos);
}

TEST_F(OtaTest, AskWhenIdleGetsNoReply) {
  auto report = sendAsk();
  EXPECT_TRUE(report.empty());
}

// ============================================================
// OP_COPY / OP_LITERAL — staging the image
// ============================================================

TEST_F(OtaTest, CopyOpStagesBytesFromSource) {
  std::vector<uint8_t> src(0x2000);
  for (size_t i = 0; i < src.size(); i++) src[i] = (uint8_t)((i * 13 + 5) & 0xFF);
  slot.source = src;
  std::vector<uint8_t> image;
  image.insert(image.end(), src.begin(), src.begin() + 150);
  image.insert(image.end(), {0xDE, 0xAD, 0xBE, 0xEF});
  image.insert(image.end(), src.begin() + 300, src.begin() + 306);

  arm(image);
  sendCopy(1, 0, 150);
  sendLiteral(2, {0xDE, 0xAD, 0xBE, 0xEF});
  sendCopy(3, 300, 6);
  sendEnd(4);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Ready);
  EXPECT_EQ(slot.staged, image);
}

TEST_F(OtaTest, CopyOutOfBoundsIsRejected) {
  auto image = testImage(8);
  arm(image);
  sendCopy(1, (uint32_t)slot.source.size() - 2, 4);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
  EXPECT_NE(statusLine().find("err=6"), std::string::npos);
}

TEST_F(OtaTest, LiteralOverflowIsRejected) {
  auto image = testImage(8);
  arm(image);
  sendLiteral(1, std::vector<uint8_t>(9, 0xAA));   // image only holds 8
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
}

TEST_F(OtaTest, LiteralWithTrailingJunkIsRejected) {
  auto image = testImage(4);
  arm(image);
  std::vector<uint8_t> body(2 + 4 + 1, 0);   // len says 4, buffer has 5
  body[0] = 4;
  auto pkt = frame(OTA_OP_LITERAL, 1, body);
  feed(pkt);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
}

// ============================================================
// OP_END — verify then ready
// ============================================================

TEST_F(OtaTest, EndWithWrongShaIsRejected) {
  auto image = testImage(16);
  arm(image);
  sendLiteral(1, std::vector<uint8_t>(16, 0xFF));   // wrong content for the armed contract
  sendEnd(2);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
  EXPECT_NE(statusLine().find("err=4"), std::string::npos);
  EXPECT_TRUE(slot.aborted);
}

TEST_F(OtaTest, EndBeforeImageCompleteIsRejected) {
  auto image = testImage(16);
  arm(image);
  sendLiteral(1, std::vector<uint8_t>(8, 0));
  sendEnd(2);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
}

TEST_F(OtaTest, EndWhenFlashReadFailsScrapsStaging) {
  auto image = testImage(16);
  arm(image);
  sendLiteral(1, image);
  slot.read_ok = false;   // flash read failure at verify time
  sendEnd(2);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
  EXPECT_NE(statusLine().find("err=4"), std::string::npos);
  EXPECT_TRUE(slot.aborted);
}

TEST_F(OtaTest, CopyWhenSourceReadFailsAborts) {
  auto image = testImage(16);
  arm(image);
  slot.read_ok = false;
  sendCopy(1, 0, 16);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
  EXPECT_NE(statusLine().find("err=5"), std::string::npos);
}

TEST_F(OtaTest, StartWhenSlotBeginFailsRefuses) {
  slot.begin_ok = false;
  auto image = testImage();
  arm(image);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
  EXPECT_NE(statusLine().find("err=5"), std::string::npos);
}

TEST_F(OtaTest, LiteralWhenFlashWriteFailsAborts) {
  auto image = testImage(16);
  arm(image);
  slot.write_ok = false;
  sendLiteral(1, std::vector<uint8_t>(4, 0));
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
  EXPECT_NE(statusLine().find("err=5"), std::string::npos);
}

TEST_F(OtaTest, EndWhenEndWriteFailsIsNotReady) {
  auto image = testImage(4);
  arm(image);
  sendLiteral(1, image);
  slot.end_ok = false;   // esp_ota_end() reports failure
  sendEnd(2);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
  EXPECT_NE(statusLine().find("err=8"), std::string::npos);
}

TEST_F(OtaTest, FullImageEndToEndReady) {
  auto image = testImage(24);
  arm(image);
  std::vector<uint8_t> half(image.begin(), image.begin() + 12);
  std::vector<uint8_t> half2(image.begin() + 12, image.end());
  sendLiteral(1, half);
  sendLiteral(2, half2);
  sendEnd(3);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Ready);
  EXPECT_EQ(slot.staged, image);
}

// ============================================================
// APPLY / ROLLBACK — the boot health marker
// ============================================================

// A retransmitted OP_END (whose reply was lost on the way back) must leave a
// verified session ready — not re-end it and scrap it.
TEST_F(OtaTest, DuplicateEndKeepsSessionReady) {
  auto image = testImage(16);
  arm(image);
  sendLiteral(1, image);
  sendEnd(2);
  ASSERT_EQ(ota.state(), OtaUpdate::State::Ready);
  // The report the app resumes from must already say "nothing left to send",
  // otherwise its recovery would resend OP_END and scrap the session.
  auto report = sendAsk();
  ASSERT_EQ(report.size(), 7u);
  EXPECT_EQ(report[3] | (report[4] << 8), 3);  // END was seq 2
  sendEnd(2);                                  // the app's retry of the same op
  EXPECT_EQ(ota.state(), OtaUpdate::State::Ready);
  EXPECT_FALSE(slot.aborted);
  char reply[160];
  EXPECT_TRUE(ota.applyCommand(reply));        // still applyable
}

// Nothing may write to a verified image: a stray op after OP_END is a no-op.
TEST_F(OtaTest, OpsAfterEndDoNotTouchTheVerifiedImage) {
  auto image = testImage(16);
  arm(image);
  sendLiteral(1, image);
  sendEnd(2);
  ASSERT_EQ(ota.state(), OtaUpdate::State::Ready);
  sendLiteral(3, std::vector<uint8_t>(4, 0xAA));   // next seq, after END
  EXPECT_EQ(ota.state(), OtaUpdate::State::Ready);
  EXPECT_EQ(slot.staged, image);
  EXPECT_FALSE(slot.aborted);
}

// A frame too short to carry a seq is dropped, not read past its end and not
// treated as a malformed op that scraps the transfer.
TEST_F(OtaTest, ShortOpFrameIsDroppedWithoutScrapping) {
  auto image = testImage(16);
  arm(image);
  std::vector<uint8_t> short_frame = {OTA_MAGIC0, OTA_MAGIC1, OTA_OP_END};
  uint16_t crc = crc16_ccitt(short_frame.data(), short_frame.size());
  short_frame.push_back((uint8_t)(crc & 0xFF));
  short_frame.push_back((uint8_t)(crc >> 8));
  feed(short_frame);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Staging);
  EXPECT_EQ(slot.staged.size(), 0u);
}

// A failed transfer must not need `ota abort` before the next attempt: a fresh
// arm replaces it, and `ota stage` alone clears the stale error.
TEST_F(OtaTest, ArmAfterAFailedSessionReplacesIt) {
  auto image = testImage(16);
  arm(image);
  sendLiteral(1, std::vector<uint8_t>(16, 0xFF));   // wrong bytes
  sendEnd(2);                                       // sha mismatch -> Error
  ASSERT_EQ(ota.state(), OtaUpdate::State::Error);

  arm(image);                                       // re-arm + OP_START
  EXPECT_EQ(ota.state(), OtaUpdate::State::Staging);
  EXPECT_NE(statusLine().find("err=0"), std::string::npos);
  sendLiteral(1, image);
  sendEnd(2);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Ready);
}

TEST_F(OtaTest, StageCommandClearsAFailedSession) {
  auto image = testImage(16);
  arm(image);
  sendLiteral(1, std::vector<uint8_t>(16, 0xFF));
  sendEnd(2);
  ASSERT_EQ(ota.state(), OtaUpdate::State::Error);
  stage(image);                                     // operator re-arms
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
}

// A failed boot-partition flip must not leave a marker behind: it would owe a
// verdict on the next boot for an image that never booted.
TEST_F(OtaTest, ApplyUnsetsTheMarkerWhenTheFlipFails) {
  auto image = testImage(16);
  arm(image);
  sendLiteral(1, image);
  sendEnd(2);
  ASSERT_EQ(ota.state(), OtaUpdate::State::Ready);
  slot.set_boot_ok = false;

  char reply[160];
  EXPECT_FALSE(ota.applyCommand(reply));
  EXPECT_FALSE(fs.exists(OTA_PEND_FILE));
  EXPECT_EQ(board.reboots, 0);
}

TEST_F(OtaTest, ApplyWhenNotReadyIsRefused) {
  char reply[160];
  EXPECT_FALSE(ota.applyCommand(reply));
  EXPECT_EQ(board.reboots, 0);
}

TEST_F(OtaTest, ApplyWritesPendingMarkerAndReboots) {
  auto image = testImage(16);
  arm(image);
  sendLiteral(1, image);
  sendEnd(2);
  ASSERT_EQ(ota.state(), OtaUpdate::State::Ready);

  char reply[160];
  EXPECT_TRUE(ota.applyCommand(reply));
  EXPECT_EQ(board.reboots, 1);
  EXPECT_TRUE(slot.set_boot_called);
  EXPECT_TRUE(fs.exists(OTA_PEND_FILE));
}

TEST_F(OtaTest, BootHealthPassClearsMarker) {
  // freshly-applied boot: apply, then boot a fresh engine over the same fs
  applyImage(testImage(16));

  FakeSlotIo new_slot;
  OtaUpdate fresh;
  bootFresh(fresh, new_slot, board);
  std::vector<SentFrame> fresh_sent;
  fresh.setSender(captureSend, &fresh_sent);
  fresh.loop();   // verify + probe

  ASSERT_EQ(fresh_sent.size(), 1u);
  EXPECT_EQ(fresh_sent[0].payload[2], OTA_OP_NOP);
  mesh::Packet health = makePacket(fresh_sent[0].payload);
  fresh.onTxResult(&health, true);
  EXPECT_FALSE(fs.exists(OTA_PEND_FILE));
}

TEST_F(OtaTest, BootHealthProbeFailureRollsBack) {
  applyImage(testImage(16));

  FakeSlotIo new_slot;
  MockBoard board2;
  OtaUpdate fresh;
  fresh.setSender(captureSend, &sent);
  bootFresh(fresh, new_slot, board2);
  fresh.loop();
  ASSERT_EQ(sent.size(), 1u);
  mesh::Packet health = makePacket(sent[0].payload);
  fresh.onTxResult(&health, false);   // TX timeout
  EXPECT_EQ(board2.reboots, 1);
  EXPECT_FALSE(fs.exists(OTA_PEND_FILE));
}

TEST_F(OtaTest, BootHealthProbeTimeoutRollsBack) {
  applyImage(testImage(16));

  FakeSlotIo new_slot;
  MockBoard board2;
  OtaUpdate fresh;
  bootFresh(fresh, new_slot, board2);
  std::vector<SentFrame> fresh_sent;
  fresh.setSender(captureSend, &fresh_sent);
  fresh.loop();                       // probe dispatched, never completed
  ASSERT_EQ(fresh_sent.size(), 1u);
  g_mock_millis += 20000;             // health deadline (15 s) expires with no TX result
  fresh.loop();
  EXPECT_EQ(board2.reboots, 1);
}

// An image that hangs or crashes before loop() can never fail the probe, so
// the attempt counter in the marker is what flips it back. Each boot of the
// new image bumps it; past the limit the node rolls back without needing a
// working radio.

TEST_F(OtaTest, EarlyBootCheckCountsAttemptsWithoutRollingBackYet) {
  applyImage(testImage(16));
  ASSERT_TRUE(fs.exists(OTA_PEND_FILE));

  FakeSlotIo new_slot;
  MockBoard board2;
  OtaUpdate fresh;
  bootFresh(fresh, new_slot, board2);
  fresh.earlyBootCheck(&fs, &board2);
  EXPECT_EQ(board2.reboots, 0);        // first boot of a new image: let it run
  EXPECT_TRUE(fs.exists(OTA_PEND_FILE));
}

TEST_F(OtaTest, EarlyBootCheckRollsBackAfterAttemptsExhausted) {
  applyImage(testImage(16));

  FakeSlotIo new_slot;
  MockBoard board2;
  OtaUpdate fresh;
  bootFresh(fresh, new_slot, board2);
  for (int i = 0; i < OTA_HEALTH_MAX_ATTEMPTS; i++) {
    fresh.earlyBootCheck(&fs, &board2);         // a boot that crashed before the probe
    EXPECT_EQ(board2.reboots, 0);
  }
  fresh.earlyBootCheck(&fs, &board2);           // one boot too many
  EXPECT_EQ(board2.reboots, 1);
  EXPECT_TRUE(slot.set_boot_called || new_slot.set_boot_called);
  EXPECT_FALSE(fs.exists(OTA_PEND_FILE)); // the old image must not re-trigger
}

TEST_F(OtaTest, EarlyBootCheckIsInertWithoutAMarker) {
  MockBoard board2;
  OtaUpdate fresh;
  fresh.setSlotIo(&slot);
  fresh.begin(&fs, &gate, &board2, "test-fw-2.0.0", &rng);
  fresh.earlyBootCheck(&fs, &board2);
  EXPECT_EQ(board2.reboots, 0);
}

// A freshly-applied image whose radio cannot start halts before loop(), so the
// probe never runs. It must flip back on that first boot instead of stranding
// the node until someone power-cycles it.
TEST_F(OtaTest, RadioInitFailureOnAFreshImageRollsBackImmediately) {
  applyImage(testImage(16));

  FakeSlotIo new_slot;
  MockBoard board2;
  OtaUpdate fresh;
  bootFresh(fresh, new_slot, board2);
  fresh.earlyBootCheck(&fs, &board2);
  EXPECT_EQ(board2.reboots, 0);        // counted, not yet a failure
  EXPECT_TRUE(fresh.radioInitFailed());
  EXPECT_EQ(board2.reboots, 1);        // flipped back without a power cycle
  EXPECT_TRUE(new_slot.set_boot_called);
  EXPECT_FALSE(fs.exists(OTA_PEND_FILE));
}

TEST_F(OtaTest, RadioInitFailureWithoutAFreshImageDoesNotRollBack) {
  MockBoard board2;
  OtaUpdate fresh;
  fresh.setSlotIo(&slot);
  fresh.begin(&fs, &gate, &board2, "test-fw-2.0.0", &rng);
  EXPECT_FALSE(fresh.radioInitFailed());   // nothing owed: ordinary boot
  EXPECT_EQ(board2.reboots, 0);
}

TEST_F(OtaTest, RollbackFromIdleFlipsPartitionAndReboots) {
  char reply[160];
  EXPECT_TRUE(ota.rollbackCommand(reply));
  EXPECT_EQ(board.reboots, 1);
  EXPECT_TRUE(slot.set_boot_called);
  EXPECT_FALSE(fs.exists(OTA_PEND_FILE));
}

// ============================================================
// CLI SURFACE
// ============================================================

TEST_F(OtaTest, AbortCommandClearsSession) {
  auto image = testImage(16);
  arm(image);
  char reply[160];
  EXPECT_TRUE(ota.abortCommand(reply));
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
}

TEST_F(OtaTest, StageCliRefusesNullSha) {
  char reply[160];
  EXPECT_FALSE(ota.stageCommand("8", nullptr, "1.2.3", reply));
  EXPECT_NE(std::string(reply).find("Err - sha"), std::string::npos);
}

TEST_F(OtaTest, StageCliRefusesLongVersion) {
  std::string longver(100, 'a');
  char reply[160];
  uint8_t sha[32] = {0};
  char sha_hex[65];
  for (int i = 0; i < 32; i++) snprintf(sha_hex + i * 2, 3, "%02x", sha[i]);
  EXPECT_FALSE(ota.stageCommand("8", sha_hex, longver.c_str(), reply));
  EXPECT_NE(std::string(reply).find("Err - range"), std::string::npos);
}

TEST_F(OtaTest, StageCliRefusesWhileBatterySuspended) {
  suspendBattery();
  char reply[160];
  auto image = testImage(8);
  uint8_t sha[32];
  mockSha256(image, sha);
  char sha_hex[65];
  for (int i = 0; i < 32; i++) snprintf(sha_hex + i * 2, 3, "%02x", sha[i]);
  otaCLI(ota, (std::string("stage 8 ") + sha_hex + " 1.2.3").c_str(), reply);
  EXPECT_NE(std::string(reply).find("Err - battery"), std::string::npos);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
}

TEST_F(OtaTest, StageCliReturnsTokenAndDoesNotArm) {
  auto image = testImage(8);
  std::string reply = stage(image);
  EXPECT_NE(reply.find("staging armed"), std::string::npos);
  EXPECT_NE(reply.find("token="), std::string::npos);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);   // pending arm, not a session
}

TEST_F(OtaTest, CliVerifyEndToEndStageThenStart) {
  auto image = testImage(8);
  stage(image);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
  arm(image);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Staging);
}

TEST_F(OtaTest, CliVerbRouting) {
  char reply[192];
  otaCLI(ota, "", reply);
  EXPECT_NE(std::string(reply).find("running=test-fw-1.0.0"), std::string::npos);
  otaCLI(ota, "bogus", reply);
  EXPECT_NE(std::string(reply).find("Err - usage"), std::string::npos);
  otaCLI(ota, "status", reply);
  EXPECT_NE(std::string(reply).find("state=idle"), std::string::npos);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
}

TEST_F(OtaTest, StatusLineIsBoundedAndComplete) {
  char reply[192];
  reply[0] = 0;
  ota.formatStatus(reply, 160);
  EXPECT_LT(strlen(reply), 157u);
  EXPECT_NE(strstr(reply, "running=test-fw-1.0.0"), nullptr);
  EXPECT_NE(strstr(reply, "sha="), nullptr);
  EXPECT_NE(strstr(reply, "state="), nullptr);
}

TEST_F(OtaTest, CorruptSegmentLengthReportsNoImageInsteadOfWrapping) {
  auto image = syntheticImage(true);
  image[24 + 4] = 0x00;
  image[24 + 5] = 0x00;
  image[24 + 6] = 0x00;
  image[24 + 7] = 0xFF;   // declares a ~4 GB segment
  std::copy(image.begin(), image.end(), slot.source.begin());
  auto report = feed(bodyFrame(OTA_OP_BLOCK_HASH, {0}));
  ASSERT_EQ(report.size(), OTA_HASH_META_LEN);
  EXPECT_EQ(le32From(report.data() + 3), 0u);   // unreadable image
}

// ------------------------------------------------------- capability API (v1+)

TEST_F(OtaTest, StatusReportAnswersWhenIdle) {
  auto report = feed(bodyFrame(OTA_OP_STATUS, {}));
  ASSERT_EQ(report.size(), OTA_STATUS_REPORT_LEN);
  EXPECT_EQ(report[2], OTA_OP_STATUS_REPORT);
  const uint8_t* b = report.data() + 3;
  uint16_t stored = (uint16_t)b[OTA_STATUS_BODY_FIXED] |
                    ((uint16_t)b[OTA_STATUS_BODY_FIXED + 1] << 8);
  EXPECT_EQ(crc16_ccitt(report.data(), report.size() - 2), stored);
  EXPECT_EQ(b[0], OTA_WIRE_VERSION);                       // identity block
  EXPECT_EQ(le32From(b + 1), testTargetId());
  EXPECT_EQ(le32From(b + 5), 0x200000u);
  EXPECT_EQ(le32From(b + 11),
            (uint32_t)(OTA_FEAT_DELTA | OTA_FEAT_APPLY | OTA_FEAT_BLOCK_HASH |
                       OTA_FEAT_STAGED_HASH | OTA_FEAT_STATUS | OTA_FEAT_PING |
                       (OTA_SACK_DEPTH > 0 ? OTA_FEAT_SACK : 0) |
                       OTA_FEAT_STREAM));
  EXPECT_STREQ((const char*)(b + OTA_INFO_RUNNING_VER_OFF), "test-fw-1.0.0");
  EXPECT_EQ(le32From(b + OTA_STATUS_SESSION_OFF), 0u);     // no session yet
  EXPECT_EQ(b[OTA_STATUS_STATE_OFF], OTA_STATE_IDLE);
  EXPECT_EQ(b[OTA_STATUS_ERR_OFF], 0u);
  EXPECT_EQ(le32From(b + OTA_STATUS_SIZE_OFF), 0u);
  EXPECT_EQ(le32From(b + OTA_STATUS_WRITTEN_OFF), 0u);
  EXPECT_EQ((uint16_t)(b[OTA_STATUS_EXPECT_OFF] | (b[OTA_STATUS_EXPECT_OFF + 1] << 8)), 1u);
#ifdef OTA_HOST_UZLIB
  EXPECT_EQ(b[OTA_STATUS_CODECS_OFF], OTA_CODEC_DEFLATE_4K | OTA_CODEC_LZ124);
#else
  EXPECT_EQ(b[OTA_STATUS_CODECS_OFF], OTA_CODEC_DEFLATE | OTA_CODEC_LZ124);
#endif
  EXPECT_EQ((uint16_t)(b[OTA_STATUS_EXT_LEN_OFF] | (b[OTA_STATUS_EXT_LEN_OFF + 1] << 8)), 0u);
}

TEST_F(OtaTest, StatusSessionIdIdentifiesAnArmAndSurvivesProgress) {
  auto image = testImage(16);
  arm(image);
  auto r1 = feed(bodyFrame(OTA_OP_STATUS, {}));
  const uint8_t* b1 = r1.data() + 3;
  const uint32_t session = le32From(b1 + OTA_STATUS_SESSION_OFF);
  EXPECT_NE(session, 0u);
  EXPECT_EQ(b1[OTA_STATUS_STATE_OFF], OTA_STATE_STAGING);
  EXPECT_EQ(le32From(b1 + OTA_STATUS_SIZE_OFF), image.size());

  std::vector<uint8_t> half(image.begin(), image.begin() + 8);
  sendLiteral(1, half);
  auto r2 = feed(bodyFrame(OTA_OP_STATUS, {}));
  const uint8_t* b2 = r2.data() + 3;
  EXPECT_EQ(le32From(b2 + OTA_STATUS_SESSION_OFF), session);  // same session
  EXPECT_EQ(le32From(b2 + OTA_STATUS_WRITTEN_OFF), 8u);
  EXPECT_EQ((uint16_t)(b2[OTA_STATUS_EXPECT_OFF] | (b2[OTA_STATUS_EXPECT_OFF + 1] << 8)), 2u);

  // Abandoning the session clears it; a fresh arm mints a different id.
  char reply[96];
  ASSERT_TRUE(ota.abortCommand(reply));
  auto r3 = feed(bodyFrame(OTA_OP_STATUS, {}));
  EXPECT_EQ(le32From(r3.data() + 3 + OTA_STATUS_SESSION_OFF), 0u);
  EXPECT_EQ(r3.data()[3 + OTA_STATUS_STATE_OFF], OTA_STATE_IDLE);
  arm(image);
  auto r4 = feed(bodyFrame(OTA_OP_STATUS, {}));
  EXPECT_NE(le32From(r4.data() + 3 + OTA_STATUS_SESSION_OFF), session);
}

TEST_F(OtaTest, StagedHashHashesOnlyTheWrittenPrefixAndIsReadOnly) {
  auto image = testImage(32);
  arm(image);
  auto empty = feed(bodyFrame(OTA_OP_STAGED_HASH, {0}));
  ASSERT_EQ(empty.size(), OTA_HASH_META_LEN);
  EXPECT_EQ(empty[2], OTA_OP_STAGED_HASH_REPORT);
  EXPECT_EQ(le32From(empty.data() + 3), 0u);

  std::vector<uint8_t> half(image.begin(), image.begin() + 16);
  sendLiteral(1, half);
  auto meta = feed(bodyFrame(OTA_OP_STAGED_HASH, {0}));
  ASSERT_EQ(meta.size(), OTA_HASH_META_LEN);
  EXPECT_EQ(le32From(meta.data() + 3), 16u);
  EXPECT_EQ(meta[3 + 5], 0u);   // no segment table for a partial image
  uint8_t whole[32];
  mockSha256(half, whole);
  EXPECT_EQ(memcmp(meta.data() + 3 + 6 + OTA_HASH_MAX_SEGS * 8, whole, 32), 0);

  std::vector<uint8_t> q = {1, 0, 0, 0, 0, 8, 0, 0, 0};   // one 8-byte range
  auto one = feed(bodyFrame(OTA_OP_STAGED_HASH, q));
  ASSERT_EQ(one.size(), OTA_HASH_RANGE_LEN(1));
  EXPECT_EQ(one[2], OTA_OP_STAGED_HASH_REPORT);
  EXPECT_EQ(one[3 + 5 + 4], 0u);   // status ok
  uint8_t part[32];
  mockSha256(std::vector<uint8_t>(image.begin(), image.begin() + 8), part);
  EXPECT_EQ(memcmp(one.data() + 3 + 5 + 5, part, 32), 0);

  // Out-of-bounds and misaligned ranges are refused as on the running image.
  std::vector<uint8_t> oob = {1, 16, 0, 0, 0, 8, 0, 0, 0};
  EXPECT_EQ(feed(bodyFrame(OTA_OP_STAGED_HASH, oob))[3 + 5 + 4], 1u);
  std::vector<uint8_t> bad = {1, 0, 0, 0, 0, 7, 0, 0, 0};
  EXPECT_EQ(feed(bodyFrame(OTA_OP_STAGED_HASH, bad))[3 + 5 + 4], 3u);
  EXPECT_FALSE(slot.aborted);
  auto ask = sendAsk();
  EXPECT_EQ(ask[3] | (ask[4] << 8), 2);   // session position untouched
}

TEST_F(OtaTest, PingEchoesThePayloadInAnyState) {
  const std::vector<uint8_t> payload = {9, 8, 7, 6};
  auto idle = feed(bodyFrame(OTA_OP_PING, payload));
  ASSERT_EQ(idle.size(), 3 + payload.size() + 2);
  EXPECT_EQ(idle[2], OTA_OP_PING_REPORT);
  EXPECT_EQ(memcmp(idle.data() + 3, payload.data(), payload.size()), 0);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);

  arm(testImage(16));
  auto staging = feed(bodyFrame(OTA_OP_PING, payload));
  EXPECT_EQ(staging, idle);
  EXPECT_NE(statusLine().find("off=0"), std::string::npos);

  // Over-long and empty probes are inert; an unwired engine still answers.
  std::vector<uint8_t> big(OTA_PING_MAX + 1, 1);
  EXPECT_TRUE(feed(bodyFrame(OTA_OP_PING, big)).empty());
  EXPECT_TRUE(feed(bodyFrame(OTA_OP_PING, {})).empty());
  OtaUpdate naked;
  std::vector<uint8_t> answer(OTA_PING_REPORT_MAX, 0);
  size_t n = naked.onFrame(bodyFrame(OTA_OP_PING, payload).data(),
                           3 + payload.size() + 2, answer.data(), answer.size());
  EXPECT_EQ(n, 3 + payload.size() + 2);
}

TEST_F(OtaTest, LiteralZRefusesAnUnknownCodec) {
  auto image = testImage(16);
  auto comp = rawDeflate(image);
  ASSERT_LE(comp.size(), (size_t)OTA_LZ_MAX_DATA);
  arm(image);
  uint8_t flags = OTA_LZ_START | OTA_LZ_END | (1u << OTA_LZ_CODEC_SHIFT);
  feed(frame(OTA_OP_LITERAL_Z, 1, literalZBody(image.size(), comp.size(), flags, comp)));
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
  EXPECT_NE(statusLine().find("err=9"), std::string::npos);   // OTA_ERR_COMPRESS
}

// LOCAL (ONLINE) STAGING: the same session, a second source

static bool beginLocal(OtaUpdate& ota, const std::vector<uint8_t>& image) {
  uint8_t sha[32];
  mockSha256(image, sha);
  char reply[160];
  return ota.beginLocalStage((uint32_t)image.size(), sha, "1.2.3", reply);
}

TEST_F(OtaTest, LocalStageWritesAndVerifiesTheWholeImage) {
  auto image = testImage(64);
  ASSERT_TRUE(beginLocal(ota, image));
  EXPECT_TRUE(ota.localStageActive());
  ASSERT_TRUE(ota.appendLocalStage(image.data(), image.size()));
  char reply[160];
  ASSERT_TRUE(ota.finishLocalStage(reply));
  EXPECT_STREQ(reply, "OK - online image staged (size=64)");
  EXPECT_EQ(ota.state(), OtaUpdate::State::Ready);
  EXPECT_EQ(slot.staged, image);
  ASSERT_TRUE(ota.applyCommand(reply));   // the shared apply still works
  EXPECT_STREQ(reply, "OK - applied; rebooting");
}

TEST_F(OtaTest, LocalStageShaMismatchIsRejected) {
  auto image = testImage(16);
  uint8_t wrong[32] = {0};
  char reply[160];
  ASSERT_TRUE(ota.beginLocalStage(image.size(), wrong, "1.2.3", reply));
  ASSERT_TRUE(ota.appendLocalStage(image.data(), image.size()));
  EXPECT_FALSE(ota.finishLocalStage(reply));
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
  EXPECT_NE(statusLine().find("err=4"), std::string::npos);
  EXPECT_TRUE(slot.aborted);
  EXPECT_FALSE(ota.localStageActive());
}

TEST_F(OtaTest, LocalStageBoundsWriteAndEndFailuresAbort) {
  auto image = testImage(16);
  ASSERT_TRUE(beginLocal(ota, image));
  EXPECT_FALSE(ota.appendLocalStage(image.data(), image.size() + 1));
  EXPECT_NE(statusLine().find("err=6"), std::string::npos);

  slot.write_ok = false;
  ASSERT_TRUE(beginLocal(ota, image));
  EXPECT_FALSE(ota.appendLocalStage(image.data(), image.size()));
  EXPECT_NE(statusLine().find("err=5"), std::string::npos);

  slot.write_ok = true;
  slot.end_ok = false;
  ASSERT_TRUE(beginLocal(ota, image));
  ASSERT_TRUE(ota.appendLocalStage(image.data(), image.size()));
  char reply[160];
  EXPECT_FALSE(ota.finishLocalStage(reply));
  EXPECT_NE(statusLine().find("err=8"), std::string::npos);
}

TEST_F(OtaTest, LocalStageAbortCancelsTheFetchAndLoraOpsAreExcluded) {
  auto image = testImage(16);
  ASSERT_TRUE(beginLocal(ota, image));
  ota.appendLocalStage(image.data(), 8);
  char reply[160];
  ASSERT_TRUE(ota.abortCommand(reply));
  EXPECT_STREQ(reply, "OK - aborted");
  EXPECT_EQ(ota.state(), OtaUpdate::State::Idle);
  EXPECT_FALSE(ota.localStageActive());

  // Arm a real LoRa transfer first, then start a local one. The valid token
  // must still be unable to take over the session.
  std::string arm_reply = stage(image);
  ASSERT_NE(arm_reply.find("token="), std::string::npos);
  auto token = armTokenOf(arm_reply);
  ASSERT_TRUE(beginLocal(ota, image));
  feed(infoFrame());   // read-only handshake stays available
  uint8_t sha[32];
  mockSha256(image, sha);
  auto body = makeStartBody(image.size(), sha, testTargetId(), token.data());
  feed(frame(OTA_OP_START, 0, body));
  EXPECT_EQ(ota.state(), OtaUpdate::State::Staging);
  EXPECT_TRUE(ota.localStageActive());
}

TEST_F(OtaTest, OnlineGuardsTolerateANullReplyAndRecordAnError) {
  auto image = testImage(16);
  ASSERT_TRUE(beginLocal(ota, image));
  // The online core passes nullptr; guarded refusals must not crash and must
  // leave a real error code for ota status.
  EXPECT_FALSE(ota.beginLocalStage(image.size(), image.data(), "1.2.3", nullptr));
  EXPECT_NE(statusLine().find("err=6"), std::string::npos);
  EXPECT_TRUE(ota.appendLocalStage(image.data(), 0));   // zero-length append is inert
  ota.cancelLocalStage();
  EXPECT_FALSE(ota.appendLocalStage(image.data(), image.size()));
  EXPECT_NE(statusLine().find("err=6"), std::string::npos);
}

TEST_F(OtaTest, OnlineErrorSetsTheFrozenStatusLineAndIsReArmable) {
  char reply[160];
  ota.noteOnlineError(15, reply);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
  EXPECT_NE(statusLine().find("state=error"), std::string::npos);
  EXPECT_NE(statusLine().find("err=15"), std::string::npos);
  EXPECT_TRUE(beginLocal(ota, testImage(8)));
  EXPECT_EQ(ota.state(), OtaUpdate::State::Staging);
}

// ============================================================
// NRF52 OTA layout (dual slot and QSPI single slot share records)
// ============================================================

TEST(NrfOtaLayout, DualSlotCoversTheAppArea) {
  EXPECT_EQ(nrf_ota::kStatusAddr, 0x28000u);
  EXPECT_EQ(nrf_ota::kSlotA, 0x29000u);
  EXPECT_EQ(nrf_ota::kSlotB, 0x8B000u);
  EXPECT_EQ(nrf_ota::kSlotsEnd, 0xED000u);
  EXPECT_EQ(nrf_ota::kSlotSize, 98u * 4096u);
  EXPECT_EQ(nrf_ota::kAppCapSize, 96u * 4096u);
  EXPECT_EQ(nrf_ota::kSlotA + nrf_ota::kSlotSize, nrf_ota::kSlotB);
  EXPECT_EQ(nrf_ota::kSlotB + nrf_ota::kSlotSize, nrf_ota::kSlotsEnd);
  // The swap backup sits one page beyond the app cap, inside Slot B.
  EXPECT_EQ(nrf_ota::kDualBackupAddr, nrf_ota::kSlotB + nrf_ota::kAppCapSize);
  EXPECT_EQ(nrf_ota::kDualBackupAddr + nrf_ota::kPageSize, nrf_ota::kDualStatusSpareAddr);
  EXPECT_EQ(nrf_ota::kDualStatusSpareAddr + nrf_ota::kPageSize, nrf_ota::kSlotsEnd);
}

TEST(NrfOtaLayout, QspiSingleSlotKeepsTheStatusPageBeforeTheFs) {
  EXPECT_EQ(nrf_ota::kQspiStatusAddr, 0xEC000u);
  EXPECT_EQ(nrf_ota::kQspiStatusSpareAddr + nrf_ota::kPageSize, nrf_ota::kQspiStatusAddr);
  EXPECT_EQ(nrf_ota::kQspiStagedOff, 0u);
  EXPECT_EQ(nrf_ota::kQspiBackupOff, 1048576u);
  EXPECT_EQ(nrf_ota::kQspiMaxSize, 1048576u);
  // The staged region needs 2 MB of external flash for staged plus backup.
  // The internal slot is smaller than the staged region on both SoftDevice
  // versions, so slotSize() must be the internal slot: an arm above it
  // would let Stage0 copy past the status page.
  EXPECT_LT(nrf_ota::kQspiStatusSpareAddr - 0x27000u, nrf_ota::kQspiMaxSize);
  EXPECT_LT(nrf_ota::kQspiStatusSpareAddr - 0x28000u, nrf_ota::kQspiMaxSize);
}

namespace {
struct JournalTestFlash {
  uint8_t (*pages)[nrf_ota::kPageSize];
  size_t erase_limit = nrf_ota::kPageSize;
  size_t write_limit = nrf_ota::kFullLen;

  const uint8_t* page(unsigned index) const { return pages[index]; }
  bool erase(unsigned index) {
    memset(pages[index], 0xFF, erase_limit);
    return erase_limit == nrf_ota::kPageSize;
  }
  bool write(unsigned index, size_t off, const uint8_t* data, size_t len) {
    for (size_t i = 0; i < len && i < write_limit; ++i) pages[index][off + i] &= data[i];
    return len <= write_limit;
  }
};
}  // namespace

TEST(NrfOtaJournal, RolloverPreservesJobAcrossInterruptedEraseAndWrite) {
  using namespace nrf_ota;
  uint8_t full[2][kPageSize];
  memset(full, 0xFF, sizeof(full));
  Journal<JournalTestFlash> setup(JournalTestFlash{full});
  const uint8_t new_sha[32] = {0x43};
  const uint8_t old_sha[32] = {0x57};
  ASSERT_TRUE(setup.appendFull(kRecConfirm, 0, 0, 0, 1, 2, old_sha, new_sha, true));
  ASSERT_TRUE(setup.appendFull(kRecJob, 0, 0, 1, kAppCapSize, 2, new_sha, old_sha, true));
  constexpr uint16_t last = (kPageSize - kFullLen) / kProgressLen;
  for (uint16_t progress = 1; progress <= last; ++progress) {
    ASSERT_TRUE(setup.appendProgress(progress));
  }

  uint8_t pages[2][kPageSize];
  JournalTail tail;
  for (size_t cut = 0; cut < kFullLen; ++cut) {
    memcpy(pages, full, sizeof(pages));
    Journal<JournalTestFlash> interrupted(JournalTestFlash{pages, kPageSize, cut});
    EXPECT_FALSE(interrupted.appendProgress(last + 1));
    EXPECT_EQ(interrupted.scan(tail), 1u) << cut;
    EXPECT_EQ(tail.progress, last) << cut;
  }
  memcpy(pages, full, sizeof(pages));
  Journal<JournalTestFlash> interruptedErase(JournalTestFlash{pages, 8, kFullLen});
  EXPECT_FALSE(interruptedErase.appendProgress(last + 1));
  EXPECT_EQ(interruptedErase.scan(tail), 1u);
  EXPECT_EQ(tail.progress, last);

  Journal<JournalTestFlash> retry(JournalTestFlash{pages});
  ASSERT_TRUE(retry.appendProgress(last + 1));
  EXPECT_EQ(retry.scan(tail), 0u);
  EXPECT_EQ(tail.progress, last + 1);
  EXPECT_EQ(tail.last_full_type, kRecJob);
  EXPECT_EQ(tail.dir, 1);
  EXPECT_EQ(tail.size_new, kAppCapSize);
  EXPECT_EQ(memcmp(tail.sha_new, new_sha, 32), 0);
  EXPECT_EQ(memcmp(tail.sha_old, old_sha, 32), 0);
  for (uint16_t progress = last + 2; progress <= 3 * kAppCapPages; ++progress) {
    ASSERT_TRUE(retry.appendProgress(progress));
  }
  EXPECT_EQ(retry.scan(tail), 0u);
  EXPECT_EQ(tail.progress, 3 * kAppCapPages);
}

TEST(NrfOtaJournal, TornTailRotatesAndAppFullCommitSurvivesSequenceWrap) {
  using namespace nrf_ota;
  uint8_t pages[2][kPageSize];
  memset(pages, 0xFF, sizeof(pages));
  const uint8_t sha[32] = {};
  Journal<JournalTestFlash> journal(JournalTestFlash{pages});
  ASSERT_TRUE(journal.appendFull(kRecJob, 0, 0, 0, 1, 2, sha, sha));
  putLe16(pages[0] + kFullSeqOff, UINT16_MAX);
  sealFull(pages[0]);

  Journal<JournalTestFlash> tornProgress(JournalTestFlash{pages, kPageSize, 4});
  EXPECT_FALSE(tornProgress.appendProgress(1));
  JournalTail tail;
  EXPECT_EQ(journal.scan(tail), 0u);
  EXPECT_EQ(tail.progress, 0);
  ASSERT_TRUE(journal.appendProgress(1));
  EXPECT_EQ(journal.scan(tail), 1u);
  EXPECT_EQ(tail.last_seq, 1);
  EXPECT_EQ(tail.progress, 1);

  Journal<JournalTestFlash> tornConfirm(JournalTestFlash{pages, kPageSize, 12});
  EXPECT_FALSE(tornConfirm.appendFull(kRecConfirm, 1, 0, 0, 1, 2, sha, sha, true));
  EXPECT_EQ(journal.scan(tail), 1u);
  EXPECT_EQ(tail.last_full_type, kRecJob);
  ASSERT_TRUE(journal.appendFull(kRecConfirm, 1, 0, 0, 1, 2, sha, sha, true));
  EXPECT_EQ(journal.scan(tail), 0u);
  EXPECT_EQ(tail.last_type, kRecConfirm);
  EXPECT_EQ(tail.last_seq, 2);
}

TEST_F(OtaTest, RollbackFromStagingAndReadyIsRefused) {
  auto image = testImage(16);
  arm(image);
  ASSERT_EQ(ota.state(), OtaUpdate::State::Staging);
  char reply[160];
  EXPECT_FALSE(ota.rollbackCommand(reply));
  sendLiteral(1, image);
  sendEnd(2);
  ASSERT_EQ(ota.state(), OtaUpdate::State::Ready);
  EXPECT_FALSE(ota.rollbackCommand(reply));
  EXPECT_EQ(board.reboots, 0);
}

TEST(NrfOtaLayout, FullRecordSealVerifyRoundTrips) {
  uint8_t rec[nrf_ota::kFullLen] = {};
  rec[0] = nrf_ota::kMagic0;
  rec[1] = nrf_ota::kMagic1;
  rec[2] = nrf_ota::kRecJob;
  rec[3] = nrf_ota::kVersion;
  nrf_ota::putLe16(rec + nrf_ota::kFullSeqOff, 7);
  nrf_ota::putLe32(rec + nrf_ota::kFullSizeNewOff, 12345);
  nrf_ota::sealFull(rec);
  EXPECT_TRUE(nrf_ota::verifyFull(rec));
  rec[20] ^= 0x01;
  EXPECT_FALSE(nrf_ota::verifyFull(rec));
}

TEST(NrfOtaLayout, ProgressRecordSealVerifyRoundTrips) {
  uint8_t rec[nrf_ota::kProgressLen] = {};
  rec[0] = nrf_ota::kMagic0;
  rec[1] = nrf_ota::kMagic1;
  rec[2] = nrf_ota::kRecProgress;
  rec[3] = nrf_ota::kVersion;
  nrf_ota::sealProgress(rec);
  EXPECT_TRUE(nrf_ota::verifyProgress(rec));
  rec[6] ^= 0x01;
  EXPECT_FALSE(nrf_ota::verifyProgress(rec));
}

#if OTA_SACK_DEPTH > 0
// ------------------------------------------------------- selective ack

// The four 130-byte literals of the default 520-byte test image.
static std::vector<uint8_t> quarter(const std::vector<uint8_t>& img, int q) {
  return std::vector<uint8_t>(img.begin() + q * 130, img.begin() + (q + 1) * 130);
}

struct SackReport { uint16_t next; uint32_t held; uint8_t depth; };

static bool parseSack(const std::vector<uint8_t>& r, SackReport& out) {
  if (r.size() != OTA_SACK_REPORT_LEN || r[2] != OTA_OP_SACK_REPORT) return false;
  if (crc16_ccitt(r.data(), r.size() - 2) != (uint16_t)(r[r.size() - 2] | (r[r.size() - 1] << 8)))
    return false;
  out.next = (uint16_t)(r[3] | (r[4] << 8));
  out.held = le32From(r.data() + 5);
  out.depth = r[9];
  return true;
}

class OtaSackTest : public OtaTest {
 protected:
  SackReport sack() {
    SackReport rep{};
    EXPECT_TRUE(parseSack(feed(bodyFrame(OTA_OP_ASK_SACK, {})), rep));
    return rep;
  }
};

TEST_F(OtaSackTest, AdvertisesTheFeature) {
  auto r = feed(infoFrame());
  ASSERT_EQ(r.size(), (size_t)OTA_INFO_REPORT_LEN);
  EXPECT_TRUE(le32From(r.data() + 3 + 1 + 4 + 4 + 2) & OTA_FEAT_SACK);
}

TEST_F(OtaSackTest, AskIgnoredWithoutASession) {
  EXPECT_TRUE(feed(bodyFrame(OTA_OP_ASK_SACK, {})).empty());
}

TEST_F(OtaSackTest, AskWithABodyIgnored) {
  auto image = testImage();
  arm(image);
  EXPECT_TRUE(feed(bodyFrame(OTA_OP_ASK_SACK, {0x00})).empty());
}

TEST_F(OtaSackTest, ReportsHeldOpsPastAGap) {
  auto image = testImage();
  arm(image);
  sendLiteral(1, quarter(image, 0));
  sendLiteral(3, quarter(image, 2));
  sendLiteral(4, quarter(image, 3));
  auto rep = sack();
  EXPECT_EQ(rep.next, 2);
  EXPECT_EQ(rep.held, 0x3u);   // seq 3 and 4
  EXPECT_EQ(rep.depth, OTA_SACK_DEPTH);
  EXPECT_EQ(slot.staged.size(), 130u);   // nothing past the gap reached flash
}

TEST_F(OtaSackTest, GapFillDrainsInOrder) {
  auto image = testImage();
  arm(image);
  sendEnd(5);
  sendLiteral(4, quarter(image, 3));
  sendLiteral(2, quarter(image, 1));
  sendLiteral(3, quarter(image, 2));
  EXPECT_EQ(ota.state(), OtaUpdate::State::Staging);
  sendLiteral(1, quarter(image, 0));   // unblocks 2, 3, 4 and END
  EXPECT_EQ(ota.state(), OtaUpdate::State::Ready);
  EXPECT_EQ(slot.staged, image);
}

TEST_F(OtaSackTest, PlainAskSeesTheDrainedPosition) {
  auto image = testImage();
  arm(image);
  sendLiteral(2, quarter(image, 1));
  sendLiteral(1, quarter(image, 0));
  auto r = sendAsk();
  ASSERT_EQ(r.size(), 7u);
  EXPECT_EQ(r[3] | (r[4] << 8), 3);
}

TEST_F(OtaSackTest, DuplicatesChangeNothing) {
  auto image = testImage();
  arm(image);
  sendLiteral(3, quarter(image, 2));
  sendLiteral(3, quarter(image, 2));
  sendLiteral(1, quarter(image, 0));
  sendLiteral(1, quarter(image, 0));   // already applied
  sendLiteral(2, quarter(image, 1));
  sendLiteral(4, quarter(image, 3));
  sendEnd(5);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Ready);
  EXPECT_EQ(slot.staged, image);
}

TEST_F(OtaSackTest, HeldDuplicateSeqLastCopyWins) {
  // A seq re-sent while still held (before the gap fills) replaces the
  // held body: the copy that drains is the newest one the sender sent.
  auto image = testImage();
  arm(image);
  auto wrong = quarter(image, 1);
  wrong[0] ^= 0xFF;
  sendLiteral(2, wrong);
  sendLiteral(2, quarter(image, 1));
  sendLiteral(1, quarter(image, 0));
  sendLiteral(3, quarter(image, 2));
  sendLiteral(4, quarter(image, 3));
  sendEnd(5);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Ready);
  EXPECT_EQ(slot.staged, image);
}

TEST_F(OtaSackTest, StreamChunksHeldPastGapDrainInOrder) {
  // SACK × stream: the second chunk arrives before the first and is
  // held; filling the gap feeds both chunks to the block assembler in
  // order, and the block lands whole.
  std::vector<uint8_t> payload(300);
  for (size_t i = 0; i < payload.size(); i++) payload[i] = (uint8_t)(i * 31 + 7);
  std::vector<uint8_t> plain;
  appendTok(plain, streamLitTok(payload));
  auto comp = rawDeflate(plain);
  ASSERT_GT(comp.size(), (size_t)OTA_LZ_MAX_DATA);
  arm(payload);
  auto chunkFrame = [&](uint16_t seq, size_t at) {
    size_t n = comp.size() - at;
    if (n > OTA_LZ_MAX_DATA) n = OTA_LZ_MAX_DATA;
    uint8_t flags = (at == 0 ? OTA_LZ_START : 0) |
                    (at + n == comp.size() ? OTA_LZ_END : 0);
    std::vector<uint8_t> chunk(comp.begin() + at, comp.begin() + at + n);
    feed(frame(OTA_OP_STREAM_CHUNK, seq,
               literalZBody((uint32_t)plain.size(), (uint16_t)comp.size(),
                            flags, chunk)));
    return at + n;
  };
  ASSERT_GT(comp.size(), (size_t)2 * OTA_LZ_MAX_DATA);
  chunkFrame(2, OTA_LZ_MAX_DATA);   // second chunk first: held
  auto rep = sack();
  EXPECT_EQ(rep.next, 1);
  EXPECT_EQ(rep.held, 1u);
  chunkFrame(1, 0);   // drains seq 2 behind it: two chunks are in
  size_t at = 2 * (size_t)OTA_LZ_MAX_DATA;
  uint16_t seq = 3;
  while (at < comp.size()) {
    at = chunkFrame(seq++, at);
  }
  sendEnd(seq);
  ASSERT_EQ(ota.state(), OtaUpdate::State::Ready);
  EXPECT_EQ(slot.staged, payload);
}

TEST_F(OtaSackTest, CopyOpsAreHeldToo) {
  auto image = testImage();
  slot.source.assign(image.begin(), image.end());
  slot.source.resize(0x200000, 0);
  arm(image);
  sendCopy(2, 260, 260);
  sendCopy(1, 0, 260);
  sendEnd(3);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Ready);
  EXPECT_EQ(slot.staged, image);
}

TEST_F(OtaSackTest, OpsBeyondTheDepthAreDropped) {
  auto image = testImage();
  arm(image);
  sendLiteral(1 + OTA_SACK_DEPTH + 1, quarter(image, 0));   // one past the window
  EXPECT_EQ(sack().held, 0u);
  sendLiteral(1 + OTA_SACK_DEPTH, quarter(image, 0));       // the last slot
  EXPECT_EQ(sack().held, (uint32_t)1 << (OTA_SACK_DEPTH - 1));
}

TEST_F(OtaSackTest, UnknownOpsAreNotHeld) {
  auto image = testImage();
  arm(image);
  feed(frame(0x7E, 2, {1, 2, 3}));
  EXPECT_EQ(sack().held, 0u);
  EXPECT_EQ(ota.state(), OtaUpdate::State::Staging);
}

TEST_F(OtaSackTest, ABadHeldOpFailsWhenItsTurnComes) {
  auto image = testImage();
  arm(image);
  feed(frame(OTA_OP_LITERAL, 2, {0x05, 0x00, 1, 2}));   // claims 5 bytes, has 2
  EXPECT_EQ(ota.state(), OtaUpdate::State::Staging);
  sendLiteral(1, quarter(image, 0));
  EXPECT_EQ(ota.state(), OtaUpdate::State::Error);
  EXPECT_TRUE(feed(bodyFrame(OTA_OP_ASK_SACK, {})).empty());   // no session left to report
}

TEST_F(OtaSackTest, AbortAndReArmStartClean) {
  auto image = testImage();
  arm(image);
  sendLiteral(3, quarter(image, 2));
  char reply[160];
  ASSERT_TRUE(ota.abortCommand(reply));
  arm(image);
  EXPECT_EQ(sack().held, 0u);
  sendLiteral(1, quarter(image, 0));
  sendLiteral(2, quarter(image, 1));
  EXPECT_EQ(sack().next, 3);   // the stale seq 3 from the old session is gone
}

TEST_F(OtaSackTest, LossySenderFinishesWithOnlyMissingResends) {
  // A sender that loses every third frame and re-sends only what the report
  // says is missing still lands the exact image.
  std::vector<uint8_t> image(4000);
  for (size_t i = 0; i < image.size(); i++) image[i] = (uint8_t)((i * 131 + 7) & 0xFF);
  const size_t chunk = 100, ops = image.size() / chunk;   // 40 literals + END
  arm(image);
  auto sendOp = [&](uint16_t seq) {
    if (seq == ops + 1) { sendEnd(seq); return; }
    sendLiteral(seq, std::vector<uint8_t>(image.begin() + (seq - 1) * chunk,
                                          image.begin() + seq * chunk));
  };
  int dropped = 0, sends = 0, rounds = 0;
  std::vector<uint16_t> todo;
  for (uint16_t s = 1; s <= ops + 1; s++) todo.push_back(s);
  while (ota.state() == OtaUpdate::State::Staging && rounds++ < 50) {
    for (size_t i = 0; i < todo.size() && i < OTA_SACK_DEPTH; i++) {
      if (++sends % 3 == 0) { dropped++; continue; }   // lost on the air
      sendOp(todo[i]);
    }
    if (ota.state() != OtaUpdate::State::Staging) break;
    auto rep = sack();
    todo.clear();
    for (uint16_t s = rep.next; s <= ops + 1 && s < rep.next + 1 + OTA_SACK_DEPTH; s++) {
      bool held = s > rep.next && (rep.held >> (s - rep.next - 1) & 1);
      if (!held) todo.push_back(s);
    }
  }
  EXPECT_EQ(ota.state(), OtaUpdate::State::Ready);
  EXPECT_EQ(slot.staged, image);
  EXPECT_GT(dropped, 0);
  EXPECT_LT(sends, 80);   // go-back-N would re-send most of each window
}

#endif  // OTA_SACK_DEPTH > 0

int main(int argc, char **argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
