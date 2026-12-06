// test_fork_config.cpp, native tests for the unified fork config store.
#include <gtest/gtest.h>
#include <Arduino.h>
#include "ForkConfig.h"
#include "PacketFilter.h"
#include "BatteryGate.h"
#include "FleetManager.h"
#include "ChatBot.h"
#include "MeshClockSync.h"
#include "Radio2.h"
#include "HamMode.h"

struct DummyDev : public Radio2Device {
  bool retune(float, float, uint8_t, uint8_t, bool) override { return false; }
  bool hasCompletedReceive() const override { return false; }
  bool isReceiveInProgress() override { return false; }
  bool isInRecvMode() const override { return false; }
  int getNoiseFloor() const override { return 0; }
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
};

TEST(ForkConfig, RoundTripScalars) {
  Fixture a;
  a.batt.setThresholds(3400, 3600);
  a.ham.setEnabled(true);
  a.ham.setCallsign("W0RMT");
  a.ham.setHamDbm(15);
  ForkConfig fa(a.filter, a.batt, a.fleet, a.bot, a.clock, a.radio2, a.ham);
  fa.save(&a.fs);
  EXPECT_TRUE(a.fs.exists("/fork.json"));
  Fixture b;
  b.fs.files = a.fs.files;
  ForkConfig fb(b.filter, b.batt, b.fleet, b.bot, b.clock, b.radio2, b.ham);
  fb.load(&b.fs);
  EXPECT_TRUE(fb.loaded());
  EXPECT_EQ(b.batt.getSuspendMilliVolts(), 3400);
  EXPECT_EQ(b.batt.getResumeMilliVolts(), 3600);
  EXPECT_TRUE(b.ham.isEnabled());
  EXPECT_STREQ(b.ham.getCallsign(), "W0RMT");
  EXPECT_EQ(b.ham.getHamDbm(), 15);
}

TEST(ForkConfig, RoundTripFilterRule) {
  Fixture a;
  FilterRule* r = a.filter.addRule();
  ASSERT_NE(r, nullptr);
  r->action = FILTER_ACT_DROP;
  r->type_mask = FILTER_TYPE_ADVERT;
  // force a save via fork (rules added directly, markDirty already set)
  ForkConfig fa(a.filter, a.batt, a.fleet, a.bot, a.clock, a.radio2, a.ham);
  fa.save(&a.fs);
  Fixture b;
  b.fs.files = a.fs.files;
  ForkConfig fb(b.filter, b.batt, b.fleet, b.bot, b.clock, b.radio2, b.ham);
  fb.load(&b.fs);
  EXPECT_TRUE(fb.loaded());
  EXPECT_EQ(b.filter.getNumRules(), 1);
  EXPECT_EQ(b.filter.getRule(0)->type_mask, FILTER_TYPE_ADVERT);
}

TEST(ForkConfig, UnknownKeysIgnored) {
  Fixture a;
  a.batt.setThresholds(3400, 3600);
  ForkConfig fa(a.filter, a.batt, a.fleet, a.bot, a.clock, a.radio2, a.ham);
  fa.save(&a.fs);
  auto& data = a.fs.files["/fork.json"];
  std::string text(data.begin(), data.end());
  // inject an unknown key before final brace
  auto pos = text.rfind('}');
  ASSERT_NE(pos, std::string::npos);
  text.insert(pos, ",future_key:123,note:\"hi\"");
  data.assign(text.begin(), text.end());
  Fixture b;
  b.fs.files = a.fs.files;
  ForkConfig fb(b.filter, b.batt, b.fleet, b.bot, b.clock, b.radio2, b.ham);
  fb.load(&b.fs);
  EXPECT_TRUE(fb.loaded());
  EXPECT_EQ(b.batt.getSuspendMilliVolts(), 3400);
}

TEST(ForkConfig, LegacyBatteryMigrates) {
  Fixture seed;
  seed.batt.setThresholds(3400, 3600);
  seed.batt.save(&seed.fs);
  EXPECT_TRUE(seed.fs.exists("/batt_cfg"));
  Fixture b;
  // need same FS content: copy legacy file into b.fs
  b.fs.files["/batt_cfg"] = seed.fs.files["/batt_cfg"];
  ForkConfig fb(b.filter, b.batt, b.fleet, b.bot, b.clock, b.radio2, b.ham);
  fb.begin(&b.fs);
  EXPECT_TRUE(fb.loaded());
  EXPECT_EQ(b.batt.getSuspendMilliVolts(), 3400);
  EXPECT_TRUE(b.fs.exists("/fork.json"));
  EXPECT_FALSE(b.fs.exists("/batt_cfg"));
}

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
