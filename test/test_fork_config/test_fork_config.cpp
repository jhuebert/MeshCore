// test_fork_config.cpp, native tests for the unified fork config store
// (examples/simple_repeater/ForkConfig.* + LegacyConfigs.*). Built by
// [env:native_fork_config] in platformio.ini.
//
// Covers: all-feature round-trip through the real begin() path, unknown
// fields at every level (skipped; unknown top-level fields preserved
// verbatim through a save), missing-field defaults, duplicate singular
// last-wins, shorter/longer primitive field lengths, CRC corruption and
// truncation falling back to the .bak copy, semantic rejection resetting
// only that feature, one-time legacy import (all legacy files removed
// only after the unified write), fresh-node Public provision, and the
// downstream-fork extension point (addFeature with a 0x8000-range id).

#include <gtest/gtest.h>
#include <Arduino.h>
#include <algorithm>
#include <string>
#include <vector>
#include "ForkConfig.h"
#include "PacketFilter.h"
#include "BatteryGate.h"
#include "FleetManager.h"
#include "ChatBot.h"
#include "MeshClockSync.h"
#include "Radio2.h"
#include "HamMode.h"
#include "KeyedChannel.h"

struct DummyDev : public Radio2Device {
  bool retune(float, float, uint8_t, uint8_t, bool) override { return false; }
  bool hasCompletedReceive() const override { return false; }
  bool isReceiveInProgress() override { return false; }
  bool isInRecvMode() const override { return false; }
  float captureCostSymbols() const override { return 0.0f; }
};

struct Fixture {
  NativeFS fs;
  DummyDev dev;
  FilterRules filter;
  BatteryGate batt;
  FleetManager fleet;
  ChatBot bot;
  MeshClockSync clock;
  Radio2 radio2;
  HamMode ham;
  Fixture() : radio2(dev) {}
  void copyFilesFrom(const Fixture& other) { fs.files = other.fs.files; }
};

static void setSomeValues(Fixture& f) {
  f.batt.setEnabled(true);
  f.batt.setThresholds(3400, 3600);
  f.clock.setEnabled(true);
  f.clock.setSlots(9, 4);
  f.clock.setTolerance(120, 30);
  f.clock.setMode(MeshClockSync::MODE_AUTO);
  f.clock.setTimeoutHours(36);
  uint8_t trustedKey[PUB_KEY_SIZE];
  memset(trustedKey, 0xAB, sizeof(trustedKey));
  f.clock.addTrustedKey(trustedKey);
  f.ham.setEnabled(true);
  f.ham.setCallsign("W0RMT");
  f.ham.setHamDbm(15);
  f.fleet.setEnabled(true);
  f.fleet.setChannel("0011223344556677889900aabbccddee");
  f.fleet.addTag("ops");
  f.bot.setEnabled(true);
  f.bot.setName("tester");
  f.bot.setChannel("ffeeddccbbaa99887766554433221100");
  f.radio2.setPrimary(910.525f, 125.0f, 10, 5);
  f.radio2.setPreset(915.0f, 125.0f, 10, 5);
  f.radio2.setEnabled(true);
  f.radio2.setPolicy(RADIO2_ACTION_BOTH, RADIO2_ACTION_DROP);
  f.radio2.setAdvert(RADIO2_ADVERT_BOTH);
  f.filter.addChannel("Public", MESHCORE_PUBLIC_PSK_HEX);
  f.filter.setAdvertRatelimit(48);
  FilterRule* r = f.filter.addRule();
  r->action = FILTER_ACT_DROP;
  r->type_mask = FILTER_TYPE_ADVERT;
  r->hops.lo = 2;
  r->hops.hi = 5;
  r->hops.flags = FILTER_IV_LO_INC | FILTER_IV_SET;
  r->sender[0] = 0;
  strcpy(r->sender, "alice");
  strcpy(r->text, "hello.*");
  r->prob = 50;
  r->throttle = 60;
  r->chan_mask = 1;
}

static void expectSomeValues(Fixture& f, bool trustedCarried = true) {
  EXPECT_TRUE(f.batt.isEnabled());
  EXPECT_EQ(f.batt.getSuspendMilliVolts(), 3400);
  EXPECT_EQ(f.batt.getResumeMilliVolts(), 3600);
  EXPECT_TRUE(f.clock.isEnabled());
  EXPECT_EQ(f.clock.getSlots(), 9);
  EXPECT_EQ(f.clock.getMinAgree(), 4);
  EXPECT_EQ(f.clock.getToleranceSecs(), 120);
  EXPECT_EQ(f.clock.getMinDiffSecs(), 30);
  if (trustedCarried) {
    EXPECT_EQ(f.clock.getMode(), MeshClockSync::MODE_AUTO);
    EXPECT_EQ(f.clock.getTimeoutHours(), 36);
    ASSERT_EQ(f.clock.getTrustedCount(), 1);
    const uint8_t* trusted = f.clock.getTrustedKey(0);
    ASSERT_TRUE(trusted != nullptr);
    uint8_t expectedKey[PUB_KEY_SIZE];
    memset(expectedKey, 0xAB, sizeof(expectedKey));
    EXPECT_EQ(memcmp(trusted, expectedKey, PUB_KEY_SIZE), 0);
  } else {
    // A legacy v2 import carries only the enabled flag and knobs: the
    // trusted fields, which have no legacy form, take their defaults.
    EXPECT_EQ(f.clock.getMode(), MeshClockSync::MODE_MESH);
    EXPECT_EQ(f.clock.getTimeoutHours(), MESHCLOCK_TIMEOUT_HOURS);
    EXPECT_EQ(f.clock.getTrustedCount(), 0);
  }
  EXPECT_TRUE(f.ham.isEnabled());
  EXPECT_STREQ(f.ham.getCallsign(), "W0RMT");
  EXPECT_EQ(f.ham.getHamDbm(), 15);
  EXPECT_TRUE(f.fleet.isEnabled());
  EXPECT_EQ(f.fleet.getChanSecretLen(), 16);
  EXPECT_EQ(f.fleet.getTagCount(), 1);
  EXPECT_STREQ(f.fleet.getTag(0), "ops");
  EXPECT_TRUE(f.bot.isEnabled());
  EXPECT_STREQ(f.bot.getName(), "tester");
  EXPECT_EQ(f.bot.getPskLen(), 16);
  EXPECT_TRUE(f.radio2.isEnabled());
  EXPECT_EQ(f.radio2.getPolicyPrimary(), RADIO2_ACTION_BOTH);
  EXPECT_EQ(f.radio2.getPolicySecondary(), RADIO2_ACTION_DROP);
  EXPECT_EQ(f.radio2.getAdvert(), RADIO2_ADVERT_BOTH);
  EXPECT_FLOAT_EQ(f.radio2.getSecondaryProfile().freq, 915.0f);
  EXPECT_FLOAT_EQ(f.radio2.getSecondaryProfile().bw, 125.0f);
  EXPECT_EQ(f.radio2.getSecondaryProfile().sf, 10);
  EXPECT_EQ(f.radio2.getSecondaryProfile().cr, 5);
  EXPECT_EQ(f.filter.getNumChannels(), 1);
  EXPECT_EQ(f.filter.getAdvertRatelimit(), 48);
  ASSERT_EQ(f.filter.getNumRules(), 1);
  const FilterRule* r = f.filter.getRule(0);
  EXPECT_EQ(r->action, FILTER_ACT_DROP);
  EXPECT_EQ(r->hops.lo, 2);
  EXPECT_EQ(r->hops.hi, 5);
  EXPECT_STREQ(r->sender, "alice");
  EXPECT_STREQ(r->text, "hello.*");
  EXPECT_EQ(r->prob, 50);
  EXPECT_EQ(r->throttle, 60);
  EXPECT_EQ(r->chan_mask, 1u);
}

TEST(ForkConfig, RoundTripAllFeatures) {
  Fixture a;
  setSomeValues(a);
  ForkConfig forkA(a.filter, a.batt, a.fleet, a.bot, a.clock, a.radio2, a.ham);
  forkA.save(&a.fs);
  EXPECT_TRUE(a.fs.exists("/fork_cfg"));
  EXPECT_EQ(a.fs.files["/fork_cfg"].size() > 100, true);

  Fixture b;
  b.copyFilesFrom(a);
  ForkConfig forkB(b.filter, b.batt, b.fleet, b.bot, b.clock, b.radio2, b.ham);
  forkB.begin(&b.fs);
  EXPECT_TRUE(forkB.loaded());
  expectSomeValues(b);
}

TEST(ForkConfig, SrcAndRssiRuleFieldsRoundTrip) {
  Fixture a;
  a.filter.addChannel("Public", MESHCORE_PUBLIC_PSK_HEX);
  FilterRule* r = a.filter.addRule();
  r->action = FILTER_ACT_DROP;
  r->src_count = 2;
  r->src[0] = 0xA7;
  r->src[1] = 0x11;
  r->rssi.lo = (uint16_t)(int16_t)-70;
  r->rssi.hi = (uint16_t)(int16_t)-50;
  r->rssi.flags = FILTER_IV_LO_INC | FILTER_IV_HI_INC;
  ForkConfig forkA(a.filter, a.batt, a.fleet, a.bot, a.clock, a.radio2, a.ham);
  forkA.save(&a.fs);

  Fixture b;
  b.copyFilesFrom(a);
  ForkConfig forkB(b.filter, b.batt, b.fleet, b.bot, b.clock, b.radio2, b.ham);
  forkB.begin(&b.fs);
  EXPECT_TRUE(forkB.loaded());
  ASSERT_EQ(b.filter.getNumRules(), 1);
  const FilterRule* got = b.filter.getRule(0);
  ASSERT_EQ(got->src_count, 2u);
  EXPECT_EQ(got->src[0], 0xA7);
  EXPECT_EQ(got->src[1], 0x11);
  EXPECT_EQ(got->rssi.lo, (uint16_t)(int16_t)-70);
  EXPECT_EQ(got->rssi.hi, (uint16_t)(int16_t)-50);
  EXPECT_EQ(got->rssi.flags, FILTER_IV_LO_INC | FILTER_IV_HI_INC);
}

TEST(ForkConfig, RuleSignedRssiSpanAcrossZeroRoundTrip) {
  Fixture a;
  a.filter.addChannel("Public", MESHCORE_PUBLIC_PSK_HEX);
  FilterRule* r = a.filter.addRule();
  r->action = FILTER_ACT_DROP;
  r->rssi.lo = (uint16_t)(int16_t)-80;
  r->rssi.hi = 0;
  r->rssi.flags = FILTER_IV_SET;   // (-80,0): both endpoints exclusive
  ForkConfig forkA(a.filter, a.batt, a.fleet, a.bot, a.clock, a.radio2, a.ham);
  forkA.save(&a.fs);

  Fixture b;
  b.copyFilesFrom(a);
  ForkConfig forkB(b.filter, b.batt, b.fleet, b.bot, b.clock, b.radio2, b.ham);
  forkB.begin(&b.fs);
  EXPECT_TRUE(forkB.loaded());
  ASSERT_EQ(b.filter.getNumRules(), 1);
  const FilterRule* got = b.filter.getRule(0);
  EXPECT_EQ(got->rssi.lo, (uint16_t)(int16_t)-80);
  EXPECT_EQ(got->rssi.hi, 0);
  EXPECT_EQ(got->rssi.flags, FILTER_IV_SET);
}

TEST(ForkConfig, FreshNodeProvisionsPublicAndWritesOnce) {
  Fixture f;
  ForkConfig fork(f.filter, f.batt, f.fleet, f.bot, f.clock, f.radio2, f.ham);
  fork.begin(&f.fs);
  EXPECT_TRUE(fork.loaded());
  EXPECT_NE(f.filter.findChannel("Public"), nullptr);
  EXPECT_TRUE(f.fs.exists("/fork_cfg"));
  EXPECT_FALSE(f.fs.exists("/filter_cfg"));
}

// Build a minimal field message: sequence of (id u16le, len u16le, bytes).
static void appendField(std::vector<uint8_t>& msg, uint16_t id, const std::vector<uint8_t>& val) {
  msg.push_back((uint8_t)(id & 0xFF));
  msg.push_back((uint8_t)(id >> 8));
  msg.push_back((uint8_t)(val.size() & 0xFF));
  msg.push_back((uint8_t)(val.size() >> 8));
  msg.insert(msg.end(), val.begin(), val.end());
}

// Append one raw top-level field (id, payload) with a correct CRC.
static void appendTopField(std::vector<uint8_t>& file, uint16_t id,
                           const std::vector<uint8_t>& payload) {
  appendField(file, id, payload);
  uint16_t crc = crc16_ccitt(payload.data(), payload.size());
  file.push_back((uint8_t)(crc & 0xFF));
  file.push_back((uint8_t)(crc >> 8));
}

static std::vector<uint8_t> u16le(uint16_t v) {
  return { (uint8_t)(v & 0xFF), (uint8_t)(v >> 8) };
}

static std::vector<uint8_t> makeFile(const std::vector<uint8_t>& batteryMsg) {
  std::vector<uint8_t> file = { 'F', 'R', 'K', '1' };
  appendTopField(file, FORK_FIELD_BATTERY, batteryMsg);
  return file;
}

TEST(ForkConfig, UnknownPrimitiveSkippedDuplicateLastWinsAndPrefixLengths) {
  std::vector<uint8_t> msg;
  appendField(msg, 99, { 'a', 'b', 'c' });           // unknown: skipped
  appendField(msg, 2, u16le(3000));                   // suspend, overwritten below
  appendField(msg, 2, { 200 });   // suspend again, short field: zero-fill -> 200, last wins
  appendField(msg, 3, u16le(3500));                   // resume
  appendField(msg, 1, { 1 });                         // enabled
  Fixture f;
  f.fs.files["/fork_cfg"] = makeFile(msg);
  ForkConfig fork(f.filter, f.batt, f.fleet, f.bot, f.clock, f.radio2, f.ham);
  fork.begin(&f.fs);
  EXPECT_TRUE(fork.loaded());
  EXPECT_TRUE(f.batt.isEnabled());
  EXPECT_EQ(f.batt.getSuspendMilliVolts(), 200);
  EXPECT_EQ(f.batt.getResumeMilliVolts(), 3500);
  // Absent features keep defaults (clock off with default knobs).
  EXPECT_FALSE(f.clock.isEnabled());
  EXPECT_EQ(f.clock.getSlots(), 33);
}

TEST(ForkConfig, SemanticRejectionResetsOnlyThatFeature) {
  std::vector<uint8_t> msg;
  appendField(msg, 1, { 1 });
  appendField(msg, 2, u16le(9000));
  appendField(msg, 3, u16le(100));   // resume below suspend: invalid pair
  Fixture f;
  f.fs.files["/fork_cfg"] = makeFile(msg);
  ForkConfig fork(f.filter, f.batt, f.fleet, f.bot, f.clock, f.radio2, f.ham);
  fork.begin(&f.fs);
  EXPECT_TRUE(fork.loaded());   // frame is valid; battery alone resets
  EXPECT_FALSE(f.batt.isEnabled());
  EXPECT_EQ(f.batt.getSuspendMilliVolts(), 0);
  EXPECT_EQ(f.batt.getResumeMilliVolts(), 0);
}

TEST(ForkConfig, ClockTrustedFieldRejectionResetsOnlyClock) {
  // Every message enables the clock with valid knobs (slots 15/10), then
  // breaks one trusted-mode field semantically. The frame CRC is correct,
  // so the rejection must come from the field validators, and only the
  // clock feature resets.
  auto keyOf = [](uint8_t fill, size_t len) {
    return std::vector<uint8_t>(len, fill);
  };
  struct Case { const char* name; std::vector<uint8_t> msg; };
  std::vector<Case> cases;
  auto base = [] {
    std::vector<uint8_t> msg;
    appendField(msg, 1, { 1 });     // enabled
    appendField(msg, 2, { 15 });    // slots
    appendField(msg, 3, { 10 });    // min-agree
    return msg;
  };
  {
    auto msg = base();
    appendField(msg, 6, { 3 });   // unknown mode
    cases.push_back({ "unknown mode", msg });
  }
  {
    auto msg = base();
    appendField(msg, 7, { 0, 0 });   // timeout below range
    cases.push_back({ "timeout below range", msg });
  }
  {
    auto msg = base();
    appendField(msg, 7, { 169, 0 });   // timeout above range
    cases.push_back({ "timeout above range", msg });
  }
  {
    auto msg = base();
    appendField(msg, 4, { 0, 0 });   // zero tolerance
    cases.push_back({ "zero tolerance", msg });
  }
  {
    auto msg = base();
    for (int i = 1; i <= MESHCLOCK_TRUSTED_MAX + 1; i++) {
      appendField(msg, 8, keyOf((uint8_t)i, PUB_KEY_SIZE));   // one key too many
    }
    cases.push_back({ "too many trusted keys", msg });
  }
  {
    auto msg = base();
    appendField(msg, 8, keyOf(0xAB, PUB_KEY_SIZE - 1));   // wrong-length key
    cases.push_back({ "wrong-length trusted key", msg });
  }
  {
    auto msg = base();
    appendField(msg, 8, keyOf(0xAB, PUB_KEY_SIZE));
    appendField(msg, 8, keyOf(0xAB, PUB_KEY_SIZE));   // duplicate key
    cases.push_back({ "duplicate trusted key", msg });
  }
  for (const Case& c : cases) {
    std::vector<uint8_t> file = { 'F', 'R', 'K', '1' };
    appendTopField(file, FORK_FIELD_CLOCK, c.msg);
    Fixture f;
    f.fs.files["/fork_cfg"] = file;
    ForkConfig fork(f.filter, f.batt, f.fleet, f.bot, f.clock, f.radio2, f.ham);
    fork.begin(&f.fs);
    EXPECT_TRUE(fork.loaded()) << c.name;
    EXPECT_FALSE(f.clock.isEnabled()) << c.name;
    EXPECT_EQ(f.clock.getSlots(), MESHCLOCK_SLOTS) << c.name;
    EXPECT_EQ(f.clock.getMode(), MeshClockSync::MODE_MESH) << c.name;
    EXPECT_EQ(f.clock.getTimeoutHours(), MESHCLOCK_TIMEOUT_HOURS) << c.name;
    EXPECT_EQ(f.clock.getTrustedCount(), 0) << c.name;
  }
}

TEST(ForkConfig, DeadPairFlagPersistsAndDefaultsOff) {
  Fixture a;
  a.filter.setDeadPairEnabled(true);
  {
    ForkConfig forkA(a.filter, a.batt, a.fleet, a.bot, a.clock, a.radio2, a.ham);
    forkA.save(&a.fs);
  }
  Fixture b;
  b.copyFilesFrom(a);
  ForkConfig forkB(b.filter, b.batt, b.fleet, b.bot, b.clock, b.radio2, b.ham);
  forkB.begin(&b.fs);
  EXPECT_TRUE(b.filter.isDeadPairEnabled());
  EXPECT_EQ(b.filter.deadPairs().numUsed(), 0);   // learned table is RAM-only

  // An older filter message without field 5 loads with deadpair off.
  std::vector<uint8_t> msg;
  appendField(msg, 1, { 1 });   // filter enabled
  appendField(msg, 2, u16le(0));   // advert ratelimit off
  std::vector<uint8_t> file = { 'F', 'R', 'K', '1' };
  appendTopField(file, FORK_FIELD_FILTER, msg);
  Fixture c;
  c.fs.files["/fork_cfg"] = file;
  ForkConfig forkC(c.filter, c.batt, c.fleet, c.bot, c.clock, c.radio2, c.ham);
  forkC.begin(&c.fs);
  EXPECT_TRUE(forkC.loaded());
  EXPECT_TRUE(c.filter.isEnabled());
  EXPECT_FALSE(c.filter.isDeadPairEnabled());
}

TEST(ForkConfig, SpamModeAndThresholdPersistAndDefaultOff) {
  Fixture a;
  a.filter.setSpamMode(SpamScorer::MODE_DROP);
  a.filter.setSpamThreshold(60);
  {
    ForkConfig forkA(a.filter, a.batt, a.fleet, a.bot, a.clock, a.radio2, a.ham);
    forkA.save(&a.fs);
  }
  Fixture b;
  b.copyFilesFrom(a);
  ForkConfig forkB(b.filter, b.batt, b.fleet, b.bot, b.clock, b.radio2, b.ham);
  forkB.begin(&b.fs);
  EXPECT_EQ(b.filter.getSpamMode(), SpamScorer::MODE_DROP);
  EXPECT_EQ(b.filter.getSpamThreshold(), 60);
  EXPECT_EQ(b.filter.getSpamScored(), 0u);   // learned state and counters are RAM-only

  // An older filter message without fields 6 and 7 loads as off, threshold 80.
  std::vector<uint8_t> msg;
  appendField(msg, 1, { 1 });
  appendField(msg, 2, u16le(0));
  std::vector<uint8_t> file = { 'F', 'R', 'K', '1' };
  appendTopField(file, FORK_FIELD_FILTER, msg);
  Fixture c;
  c.fs.files["/fork_cfg"] = file;
  ForkConfig forkC(c.filter, c.batt, c.fleet, c.bot, c.clock, c.radio2, c.ham);
  forkC.begin(&c.fs);
  EXPECT_TRUE(forkC.loaded());
  EXPECT_EQ(c.filter.getSpamMode(), SpamScorer::MODE_OFF);
  EXPECT_EQ(c.filter.getSpamThreshold(), 80);

  // Invalid stored values fall back to the defaults, not clamped garbage.
  std::vector<uint8_t> bad;
  appendField(bad, 1, { 1 });
  appendField(bad, 2, u16le(0));
  appendField(bad, 6, { 9 });
  appendField(bad, 7, { 0 });
  std::vector<uint8_t> badFile = { 'F', 'R', 'K', '1' };
  appendTopField(badFile, FORK_FIELD_FILTER, bad);
  Fixture d;
  d.fs.files["/fork_cfg"] = badFile;
  ForkConfig forkD(d.filter, d.batt, d.fleet, d.bot, d.clock, d.radio2, d.ham);
  forkD.begin(&d.fs);
  EXPECT_TRUE(forkD.loaded());
  EXPECT_EQ(d.filter.getSpamMode(), SpamScorer::MODE_OFF);
  EXPECT_EQ(d.filter.getSpamThreshold(), 80);
}

TEST(ForkConfig, UnknownTopLevelFieldPreservedVerbatim) {
  Fixture a;
  setSomeValues(a);
  {
    ForkConfig forkA(a.filter, a.batt, a.fleet, a.bot, a.clock, a.radio2, a.ham);
    forkA.save(&a.fs);
  }
  // A long deterministic payload: the preserved bytes must come back
  // exactly, not whatever the heap happened to hold.
  std::vector<uint8_t> junk;
  for (int i = 0; i < 300; i++) junk.push_back((uint8_t)(i * 37 + 11));
  appendTopField(a.fs.files["/fork_cfg"], 0x8001, junk);

  Fixture b;
  b.copyFilesFrom(a);
  ForkConfig forkB(b.filter, b.batt, b.fleet, b.bot, b.clock, b.radio2, b.ham);
  forkB.begin(&b.fs);
  expectSomeValues(b);
  const std::vector<uint8_t> before = b.fs.files["/fork_cfg"];
  b.batt.setThresholds(3100, 3300);   // ensures the save below really rewrites
  forkB.save(&b.fs);   // a save by firmware that does not know the field
  const std::vector<uint8_t>& out = b.fs.files["/fork_cfg"];
  EXPECT_NE(out, before);
  EXPECT_NE(std::search(out.begin(), out.end(), junk.begin(), junk.end()), out.end());

  // The saved file (preserved field included) must itself load and re-save.
  Fixture c;
  c.copyFilesFrom(b);
  ForkConfig forkC(c.filter, c.batt, c.fleet, c.bot, c.clock, c.radio2, c.ham);
  forkC.begin(&c.fs);
  EXPECT_TRUE(forkC.loaded());
  EXPECT_EQ(c.batt.getSuspendMilliVolts(), 3100);   // b's saved values carried over
  EXPECT_EQ(c.batt.getResumeMilliVolts(), 3300);
  const std::vector<uint8_t> beforeC = c.fs.files["/fork_cfg"];
  c.batt.setThresholds(3200, 3400);
  forkC.save(&c.fs);
  EXPECT_NE(c.fs.files["/fork_cfg"], beforeC);
  const std::vector<uint8_t>& out2 = c.fs.files["/fork_cfg"];
  EXPECT_NE(std::search(out2.begin(), out2.end(), junk.begin(), junk.end()), out2.end());
}

TEST(ForkConfig, CorruptFieldFallsBackToBackup) {
  Fixture a;
  a.batt.setEnabled(true);
  a.batt.setThresholds(3400, 3600);
  ForkConfig forkA(a.filter, a.batt, a.fleet, a.bot, a.clock, a.radio2, a.ham);
  forkA.save(&a.fs);
  a.batt.setThresholds(3000, 3200);
  forkA.save(&a.fs);   // rotates the first save to /fork_cfg.bak
  ASSERT_TRUE(a.fs.exists("/fork_cfg.bak"));
  // Corrupt one payload byte late in the canonical file.
  auto& data = a.fs.files["/fork_cfg"];
  data[data.size() - 4] ^= 0xFF;

  Fixture b;
  b.copyFilesFrom(a);
  ForkConfig forkB(b.filter, b.batt, b.fleet, b.bot, b.clock, b.radio2, b.ham);
  forkB.begin(&b.fs);
  EXPECT_TRUE(forkB.loaded());
  EXPECT_EQ(b.batt.getSuspendMilliVolts(), 3400);
  EXPECT_EQ(b.batt.getResumeMilliVolts(), 3600);
}

TEST(ForkConfig, TruncatedFileFallsBackToBackup) {
  Fixture a;
  a.batt.setEnabled(true);
  a.batt.setThresholds(3400, 3600);
  ForkConfig forkA(a.filter, a.batt, a.fleet, a.bot, a.clock, a.radio2, a.ham);
  forkA.save(&a.fs);
  a.batt.setThresholds(3000, 3200);
  forkA.save(&a.fs);
  a.fs.files["/fork_cfg"].resize(a.fs.files["/fork_cfg"].size() / 2);

  Fixture b;
  b.copyFilesFrom(a);
  ForkConfig forkB(b.filter, b.batt, b.fleet, b.bot, b.clock, b.radio2, b.ham);
  forkB.begin(&b.fs);
  EXPECT_EQ(b.batt.getSuspendMilliVolts(), 3400);
}

TEST(ForkConfig, LegacyImportMigratesAndRemovesOldFiles) {
  Fixture a;
  setSomeValues(a);
  a.batt.save(&a.fs);
  a.filter.save(&a.fs);
  a.fleet.save(&a.fs);
  a.bot.save(&a.fs);
  a.radio2.save(&a.fs);
  a.ham.save(&a.fs);
  g_mock_millis += 3001;   // clock save() is private; its loop() lazy save is the public entry
  a.clock.loop(&a.fs, g_mock_millis);
  EXPECT_TRUE(a.fs.exists("/meshclock"));
  ASSERT_TRUE(a.fs.exists("/batt_cfg"));
  ASSERT_TRUE(a.fs.exists("/filter_cfg"));

  Fixture b;
  b.copyFilesFrom(a);
  ForkConfig forkB(b.filter, b.batt, b.fleet, b.bot, b.clock, b.radio2, b.ham);
  forkB.begin(&b.fs);
  EXPECT_TRUE(forkB.loaded());
  expectSomeValues(b, false);   // the legacy /meshclock save carries no trusted fields
  EXPECT_TRUE(b.fs.exists("/fork_cfg"));
  EXPECT_FALSE(b.fs.exists("/batt_cfg"));
  EXPECT_FALSE(b.fs.exists("/filter_cfg"));
  EXPECT_FALSE(b.fs.exists("/ham_cfg"));
  EXPECT_FALSE(b.fs.exists("/meshclock"));
}

// A downstream-fork style feature: minimal uniform fork* surface.
struct TinyFeature {
  uint32_t value = 0;
  bool dirty = false;
  bool managed = false;
  bool forkWrite(ForkWriter& out) { return out.u32f(1, value); }
  bool forkRead(ForkReader& in, uint32_t endPos, bool apply) {
    uint32_t v = 0;
    uint16_t id;
    uint16_t len;
    while (in.nextField(endPos, id, len)) {
      if (id == 1) {
        if (!in.u32Value(len, v)) return false;
      } else if (!in.skip(len)) {
        return false;
      }
    }
    if (apply) value = v;
    return !in.failed();
  }
  void forkReset() { value = 0; }
  bool forkDirty() const { return dirty; }
  void forkClearDirty() { dirty = false; }
  void setForkManaged(bool m) { managed = m; }
};

TEST(ForkConfig, DownstreamFeatureRegistration) {
  std::vector<uint8_t> msg;
  appendField(msg, 1, { 42, 0, 0, 0 });
  std::vector<uint8_t> file = { 'F', 'R', 'K', '1' };
  appendTopField(file, 0x8001, msg);

  Fixture f;
  f.fs.files["/fork_cfg"] = file;
  TinyFeature tiny;
  ForkConfig fork(f.filter, f.batt, f.fleet, f.bot, f.clock, f.radio2, f.ham);
  fork.addFeature(0x8001, tiny);
  EXPECT_TRUE(tiny.managed);
  fork.begin(&f.fs);
  EXPECT_EQ(tiny.value, 42u);

  tiny.value = 7;
  tiny.dirty = true;
  fork.save(&f.fs);
  std::string text(f.fs.files["/fork_cfg"].begin(), f.fs.files["/fork_cfg"].end());
  EXPECT_NE(text.find("\x01\x80"), std::string::npos);  // id 0x8001 little-endian
}

TEST(ForkConfig, ExcessElementsEndPrefixAtCapacity) {
  std::vector<uint8_t> msg;
  for (int i = 0; i <= FILTER_MAX_CHANNELS; i++) {
    std::vector<uint8_t> chan;
    std::string name = "c" + std::to_string(i);
    appendField(chan, 1, std::vector<uint8_t>(name.begin(), name.end()));
    appendField(chan, 2, std::vector<uint8_t>(16, 0));
    appendField(msg, 3, chan);
  }
  for (int i = 0; i <= FILTER_MAX_RULES; i++) {
    std::vector<uint8_t> rule;
    appendField(rule, 1, { 1 });
    appendField(rule, 2, { FILTER_ACT_DROP });
    appendField(msg, 4, rule);
  }
  std::vector<uint8_t> file = { 'F', 'R', 'K', '1' };
  appendTopField(file, FORK_FIELD_FILTER, msg);

  Fixture f;
  f.fs.files["/fork_cfg"] = file;
  ForkConfig fork(f.filter, f.batt, f.fleet, f.bot, f.clock, f.radio2, f.ham);
  fork.begin(&f.fs);
  EXPECT_TRUE(fork.loaded());
  EXPECT_EQ(f.filter.getNumChannels(), FILTER_MAX_CHANNELS);
  EXPECT_EQ(f.filter.getNumRules(), FILTER_MAX_RULES);
}

TEST(ForkConfig, MalformedNestedFieldResetsOnlyThatFeature) {
  // Battery suspend field claims 100 bytes inside a 6-byte message (top-level
  // CRC is still correct over those bytes). The battery feature must reset
  // and the fleet field after it must still load.
  std::vector<uint8_t> badBatt = { 2, 0, 100, 0, 0x34, 0x0D };
  std::vector<uint8_t> fleetMsg;
  appendField(fleetMsg, 1, { 1 });
  appendField(fleetMsg, 3, { 'o', 'p', 's' });
  appendField(fleetMsg, 2, std::vector<uint8_t>(16, 0));
  std::vector<uint8_t> file = { 'F', 'R', 'K', '1' };
  appendTopField(file, FORK_FIELD_BATTERY, badBatt);
  appendTopField(file, FORK_FIELD_FLEET, fleetMsg);

  Fixture f;
  f.fs.files["/fork_cfg"] = file;
  ForkConfig fork(f.filter, f.batt, f.fleet, f.bot, f.clock, f.radio2, f.ham);
  fork.begin(&f.fs);
  EXPECT_TRUE(fork.loaded());
  EXPECT_FALSE(f.batt.isEnabled());
  EXPECT_EQ(f.batt.getSuspendMilliVolts(), 0);
  EXPECT_TRUE(f.fleet.isEnabled());
  ASSERT_EQ(f.fleet.getTagCount(), 1);
  EXPECT_STREQ(f.fleet.getTag(0), "ops");
}

TEST(ForkConfig, DuplicateZeroAndOverflowRegistrationRejected) {
  Fixture f;
  ForkConfig fork(f.filter, f.batt, f.fleet, f.bot, f.clock, f.radio2, f.ham);
  TinyFeature tinies[8];
  fork.addFeature(0x8001, tinies[0]);
  EXPECT_TRUE(tinies[0].managed);
  fork.addFeature(0x8001, tinies[1]);   // duplicate id
  EXPECT_FALSE(tinies[1].managed);
  fork.addFeature(0, tinies[2]);        // id 0 is invalid
  EXPECT_FALSE(tinies[2].managed);
  fork.addFeature(0x8002, tinies[3]);
  fork.addFeature(0x8003, tinies[4]);
  fork.addFeature(0x8004, tinies[5]);
  fork.addFeature(0x8005, tinies[6]);   // 12 codecs total: full
  EXPECT_TRUE(tinies[6].managed);
  fork.addFeature(0x8006, tinies[7]);   // past capacity
  EXPECT_FALSE(tinies[7].managed);
}

TEST(ForkConfig, LegacyFilesRemovedAfterRetrySaveSucceeds) {
  Fixture a;
  a.batt.setEnabled(true);
  a.batt.setThresholds(3400, 3600);
  a.batt.save(&a.fs);
  ASSERT_TRUE(a.fs.exists("/batt_cfg"));

  Fixture b;
  b.copyFilesFrom(a);
  b.fs.fail_open = true;   // the migration write at begin() fails
  ForkConfig forkB(b.filter, b.batt, b.fleet, b.bot, b.clock, b.radio2, b.ham);
  forkB.begin(&b.fs);
  EXPECT_TRUE(forkB.loaded());
  EXPECT_TRUE(b.fs.exists("/batt_cfg"));   // kept: nothing committed yet
  EXPECT_FALSE(b.fs.exists("/fork_cfg"));

  b.fs.fail_open = false;
  g_mock_millis += 3001;
  forkB.loop(&b.fs);       // rising edge: timer restarts
  g_mock_millis += 3001;
  forkB.loop(&b.fs);       // due: retry save commits and removes legacy
  EXPECT_TRUE(b.fs.exists("/fork_cfg"));
  EXPECT_FALSE(b.fs.exists("/batt_cfg"));
  EXPECT_EQ(b.batt.getSuspendMilliVolts(), 3400);
}

TEST(ForkConfig, MalformedRuleElementEndsPrefixKeepsChannels) {
  // First rule element has a nested header claiming 100 bytes inside a
  // 6-byte element; the valid channel before it and the valid rule after
  // it must not drag the whole filter down with it (prefix semantics).
  std::vector<uint8_t> badRule = { 1, 0, 100, 0, 1, FILTER_ACT_DROP };
  std::vector<uint8_t> msg;
  std::vector<uint8_t> chan;
  appendField(chan, 1, { 'P', 'u', 'b', 'l', 'i', 'c' });
  appendField(chan, 2, std::vector<uint8_t>(16, 0));
  appendField(msg, 3, chan);
  appendField(msg, 4, badRule);
  std::vector<uint8_t> goodRule;
  appendField(goodRule, 1, { 1 });
  appendField(goodRule, 2, { FILTER_ACT_DROP });
  appendField(msg, 4, goodRule);
  std::vector<uint8_t> file = { 'F', 'R', 'K', '1' };
  appendTopField(file, FORK_FIELD_FILTER, msg);

  Fixture f;
  f.fs.files["/fork_cfg"] = file;
  ForkConfig fork(f.filter, f.batt, f.fleet, f.bot, f.clock, f.radio2, f.ham);
  fork.begin(&f.fs);
  EXPECT_TRUE(fork.loaded());
  EXPECT_EQ(f.filter.getNumChannels(), 1);
  EXPECT_EQ(f.filter.getNumRules(), 0);   // malformed element ends the prefix
}

TEST(ForkConfig, RuleWithoutSrcRssiFieldsDefaultsUnset) {
  std::vector<uint8_t> msg;
  appendField(msg, 1, { 1 });
  std::vector<uint8_t> rule;
  appendField(rule, 1, { 1 });
  appendField(rule, 2, { FILTER_ACT_DROP });
  appendField(msg, 4, rule);
  std::vector<uint8_t> file = { 'F', 'R', 'K', '1' };
  appendTopField(file, FORK_FIELD_FILTER, msg);

  Fixture f;
  f.fs.files["/fork_cfg"] = file;
  ForkConfig fork(f.filter, f.batt, f.fleet, f.bot, f.clock, f.radio2, f.ham);
  fork.begin(&f.fs);
  EXPECT_TRUE(fork.loaded());
  ASSERT_EQ(f.filter.getNumRules(), 1);
  EXPECT_EQ(f.filter.getRule(0)->src_count, 0u);
  EXPECT_EQ(f.filter.getRule(0)->rssi.flags, 0);
}

TEST(ForkConfig, OverLimitSrcCountEndsRulePrefix) {
  std::vector<uint8_t> msg;
  std::vector<uint8_t> good;
  appendField(good, 1, { 1 });
  appendField(good, 2, { FILTER_ACT_DROP });
  appendField(msg, 4, good);
  std::vector<uint8_t> bad;
  appendField(bad, 1, { 1 });
  appendField(bad, 2, { FILTER_ACT_DROP });
  appendField(bad, 28, { (uint8_t)(FILTER_SRC_MAX + 1) });
  appendField(bad, 29, std::vector<uint8_t>(FILTER_SRC_MAX, 0xAA));
  appendField(msg, 4, bad);
  appendField(msg, 4, good);
  std::vector<uint8_t> file = { 'F', 'R', 'K', '1' };
  appendTopField(file, FORK_FIELD_FILTER, msg);

  Fixture f;
  f.fs.files["/fork_cfg"] = file;
  ForkConfig fork(f.filter, f.batt, f.fleet, f.bot, f.clock, f.radio2, f.ham);
  fork.begin(&f.fs);
  EXPECT_TRUE(fork.loaded());
  EXPECT_EQ(f.filter.getNumRules(), 1);   // invalid src_count ends the prefix
}

TEST(ForkConfig, OverLimitSrcBytesEndsRulePrefix) {
  std::vector<uint8_t> msg;
  std::vector<uint8_t> good;
  appendField(good, 1, { 1 });
  appendField(good, 2, { FILTER_ACT_DROP });
  appendField(msg, 4, good);
  std::vector<uint8_t> bad;
  appendField(bad, 1, { 1 });
  appendField(bad, 2, { FILTER_ACT_DROP });
  appendField(bad, 29, std::vector<uint8_t>(FILTER_SRC_MAX + 1, 0xAA));
  appendField(msg, 4, bad);
  appendField(msg, 4, good);
  std::vector<uint8_t> file = { 'F', 'R', 'K', '1' };
  appendTopField(file, FORK_FIELD_FILTER, msg);

  Fixture f;
  f.fs.files["/fork_cfg"] = file;
  ForkConfig fork(f.filter, f.batt, f.fleet, f.bot, f.clock, f.radio2, f.ham);
  fork.begin(&f.fs);
  EXPECT_TRUE(fork.loaded());
  EXPECT_EQ(f.filter.getNumRules(), 1);   // overlong src bytes end the prefix
}

int main(int argc, char **argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
