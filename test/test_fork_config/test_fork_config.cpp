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

static void expectSomeValues(Fixture& f) {
  EXPECT_TRUE(f.batt.isEnabled());
  EXPECT_EQ(f.batt.getSuspendMilliVolts(), 3400);
  EXPECT_EQ(f.batt.getResumeMilliVolts(), 3600);
  EXPECT_TRUE(f.clock.isEnabled());
  EXPECT_EQ(f.clock.getSlots(), 9);
  EXPECT_EQ(f.clock.getMinAgree(), 4);
  EXPECT_EQ(f.clock.getToleranceSecs(), 120);
  EXPECT_EQ(f.clock.getMinDiffSecs(), 30);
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

TEST(ForkConfig, FreshNodeProvisionsPublicAndWritesOnce) {
  Fixture f;
  ForkConfig fork(f.filter, f.batt, f.fleet, f.bot, f.clock, f.radio2, f.ham);
  fork.begin(&f.fs);
  EXPECT_TRUE(fork.loaded());
  EXPECT_NE(f.filter.findChannel("Public"), nullptr);
  EXPECT_TRUE(f.fs.exists("/fork_cfg"));
  EXPECT_FALSE(f.fs.exists("/filter_cfg"));
}

// Append one raw top-level field (id, payload) with a correct CRC.
static void appendTopField(std::vector<uint8_t>& file, uint16_t id,
                           const std::vector<uint8_t>& payload) {
  file.push_back((uint8_t)(id & 0xFF));
  file.push_back((uint8_t)(id >> 8));
  file.push_back((uint8_t)(payload.size() & 0xFF));
  file.push_back((uint8_t)(payload.size() >> 8));
  file.insert(file.end(), payload.begin(), payload.end());
  uint16_t crc = crc16_ccitt(payload.data(), payload.size());
  file.push_back((uint8_t)(crc & 0xFF));
  file.push_back((uint8_t)(crc >> 8));
}

// Build a minimal field message: sequence of (id u16le, len u16le, bytes).
static void appendField(std::vector<uint8_t>& msg, uint16_t id, const std::vector<uint8_t>& val) {
  msg.push_back((uint8_t)(id & 0xFF));
  msg.push_back((uint8_t)(id >> 8));
  msg.push_back((uint8_t)(val.size() & 0xFF));
  msg.push_back((uint8_t)(val.size() >> 8));
  msg.insert(msg.end(), val.begin(), val.end());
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

TEST(ForkConfig, UnknownTopLevelFieldPreservedVerbatim) {
  Fixture a;
  setSomeValues(a);
  {
    ForkConfig forkA(a.filter, a.batt, a.fleet, a.bot, a.clock, a.radio2, a.ham);
    forkA.save(&a.fs);
  }
  std::vector<uint8_t> junk = { 'J', 'U', 'N', 'K', 0x2A };
  appendTopField(a.fs.files["/fork_cfg"], 0x8001, junk);

  Fixture b;
  b.copyFilesFrom(a);
  ForkConfig forkB(b.filter, b.batt, b.fleet, b.bot, b.clock, b.radio2, b.ham);
  forkB.begin(&b.fs);
  expectSomeValues(b);
  forkB.save(&b.fs);   // a save by firmware that does not know the field
  const std::vector<uint8_t>& out = b.fs.files["/fork_cfg"];
  std::string text(out.begin(), out.end());
  EXPECT_NE(text.find("JUNK"), std::string::npos);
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
  a.clock.loop(&a.fs);
  EXPECT_TRUE(a.fs.exists("/meshclock"));
  ASSERT_TRUE(a.fs.exists("/batt_cfg"));
  ASSERT_TRUE(a.fs.exists("/filter_cfg"));

  Fixture b;
  b.copyFilesFrom(a);
  ForkConfig forkB(b.filter, b.batt, b.fleet, b.bot, b.clock, b.radio2, b.ham);
  forkB.begin(&b.fs);
  EXPECT_TRUE(forkB.loaded());
  expectSomeValues(b);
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

int main(int argc, char **argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
