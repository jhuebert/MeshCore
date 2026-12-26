// Behavior-level tests for the repeater's second radio preset (Radio2*):
// core profile metadata, policy matrix, timing, scheduler, persistence and CLI.
// Reached the same way a user or the firmware reaches the code.

#include <gtest/gtest.h>

#include <Arduino.h>

#include <algorithm>
#include <vector>

#include <helpers/StaticPoolPacketManager.h>

#include "CliUtil.h"
#include "Radio2.h"

namespace {

class FakeDevice : public Radio2Device {
public:
  bool in_recv = true;
  bool completed = false;
  bool in_progress = false;
  bool retune_ok = true;
  float capture = 6.0f;   // SX126x
  uint32_t switch_us = RADIO2_SWITCH_US;   // simulated retune duration
  uint32_t switch_ms = 0;                  // slow-retune advance on the millis clock
  int retunes = 0;

  bool retune(float, float, uint8_t, uint8_t, bool) override {
    retunes++;
    g_mock_micros += switch_us;
    g_mock_millis += switch_ms;
    return retune_ok;
  }
  bool hasCompletedReceive() const override { return completed; }
  bool isReceiveInProgress() override { return in_progress; }
  bool isInRecvMode() const override { return in_recv; }
  float captureCostSymbols() const override { return capture; }
};

void setPrimary(Radio2& r) {
  r.setPrimary(910.525f, 125.0f, 10, 5);
}

// Scheduler tests drive loop() with a real (in-memory) store: a dirty config
// may fall due while the mock clock advances.
NativeFS scheduler_fs;

void writeRadio2Config(NativeFS& fs, const Radio2CfgRecord& rec) {
  uint8_t buf[RADIO2_CFG_RECORD_BYTES];
  memcpy(buf, &rec, RADIO2_CFG_PAYLOAD_BYTES);
  uint16_t crc = crc16_ccitt(buf, RADIO2_CFG_PAYLOAD_BYTES);
  memcpy(&buf[RADIO2_CFG_PAYLOAD_BYTES], &crc, 2);
  fs.files[RADIO2_CFG_FILE].assign(buf, buf + RADIO2_CFG_RECORD_BYTES);
}

mesh::Packet makePacket(uint8_t payload_type, uint8_t route_type) {
  mesh::Packet p;
  p.header = (uint8_t)((payload_type << PH_TYPE_SHIFT) | route_type);
  return p;
}

// Records the order of the calls checkSend() must make: select the TX profile
// before estimating airtime and before the CAD/receive check.
class OrderRadio : public mesh::Radio {
public:
  std::vector<int> order;
  bool select_ok = true;
  bool started = false;
  uint8_t selected = 0xff;

  int recvRaw(uint8_t*, int) override { order.push_back(0); return 0; }
  bool selectTxProfile(uint8_t profile) override {
    order.push_back(1);
    selected = profile;
    return select_ok;
  }
  uint32_t getEstAirtimeFor(int) override { order.push_back(2); return 100; }
  bool isReceiving() override { order.push_back(3); return false; }
  float packetScore(float, int) override { return 1.0f; }
  bool startSendRaw(const uint8_t*, int) override { started = true; return true; }
  bool isSendComplete() override { return true; }
  void onSendFinished() override {}
  bool isInRecvMode() const override { return true; }
};

class FixedClock : public mesh::MillisecondClock {
public:
  unsigned long now = 1;
  unsigned long getMillis() override { return now; }
};

class TestDispatcher : public mesh::Dispatcher {
public:
  TestDispatcher(mesh::Radio& r, mesh::MillisecondClock& ms, mesh::PacketManager& m)
      : Dispatcher(r, ms, m) {}
  mesh::DispatcherAction onRecvPacket(mesh::Packet*) override { return ACTION_RELEASE; }
};

}  // namespace

// ---------------------------------------------------------------- core packet

TEST(PacketProfile, SizeStays260) {
  EXPECT_EQ(sizeof(mesh::Packet), 260u);
}

TEST(PacketProfile, BitIsolation) {
  mesh::Packet p;
  EXPECT_EQ(p.getTxProfile(), RADIO_PROFILE_PRIMARY);
  EXPECT_EQ(p.getRxProfile(), RADIO_PROFILE_PRIMARY);

  p.setTxProfile(RADIO_PROFILE_SECONDARY);
  p.setRxProfile(2);   // unknown-ish value still fits the 2-bit field
  EXPECT_EQ(p.getTxProfile(), RADIO_PROFILE_SECONDARY);
  EXPECT_EQ(p.getRxProfile(), 2u);

  p.setRxProfile(RADIO_PROFILE_UNKNOWN);
  EXPECT_EQ(p.getTxProfile(), RADIO_PROFILE_SECONDARY);
  EXPECT_EQ(p.getRxProfile(), RADIO_PROFILE_UNKNOWN);
}

TEST(PacketProfile, WireFormatAndHashIgnoreProfile) {
  mesh::Packet a;
  a.header = (PAYLOAD_TYPE_ADVERT << PH_TYPE_SHIFT) | ROUTE_TYPE_FLOOD;
  a.payload_len = 3;
  a.payload[0] = 1; a.payload[1] = 2; a.payload[2] = 3;
  a.setTxProfile(1);
  a.setRxProfile(1);

  mesh::Packet b = a;
  b.setTxProfile(0);
  b.setRxProfile(0);

  uint8_t ha[MAX_HASH_SIZE], hb[MAX_HASH_SIZE];
  a.calculatePacketHash(ha);
  b.calculatePacketHash(hb);
  EXPECT_EQ(memcmp(ha, hb, MAX_HASH_SIZE), 0);

  uint8_t raw[64];
  uint8_t len = a.writeTo(raw);
  mesh::Packet c;
  ASSERT_TRUE(c.readFrom(raw, len));
  EXPECT_EQ(c.getTxProfile(), RADIO_PROFILE_PRIMARY);
  EXPECT_EQ(c.getRxProfile(), RADIO_PROFILE_PRIMARY);
}

TEST(PacketQueue, PeekDoesNotRemove) {
  PacketQueue q(4);
  mesh::Packet low, high;
  low.header = 0;
  high.header = 0;
  ASSERT_TRUE(q.add(&low, 5, 0));
  ASSERT_TRUE(q.add(&high, 1, 0));

  EXPECT_EQ(q.peek(0), &high);
  EXPECT_EQ(q.count(), 2);
  EXPECT_EQ(q.get(0), &high);
  EXPECT_EQ(q.count(), 1);
  EXPECT_EQ(q.peek(0), &low);
}

TEST(PacketQueue, FutureEntriesAreInvisibleToPeek) {
  PacketQueue q(2);
  mesh::Packet p;
  ASSERT_TRUE(q.add(&p, 1, 100));
  EXPECT_EQ(q.peek(0), nullptr);
  EXPECT_EQ(q.peek(100), &p);
}

TEST(DispatcherProfiles, SelectsBeforeAirtimeAndCad) {
  OrderRadio radio;
  FixedClock clock;
  StaticPoolPacketManager mgr(4);
  TestDispatcher d(radio, clock, mgr);
  d.begin();
  clock.now = 2;

  mesh::Packet* p = d.obtainNewPacket();
  ASSERT_NE(p, nullptr);
  p->header = (PAYLOAD_TYPE_ADVERT << PH_TYPE_SHIFT) | ROUTE_TYPE_FLOOD;
  p->setTxProfile(RADIO_PROFILE_SECONDARY);
  d.sendPacket(p, 1, 0);
  d.loop();

  EXPECT_EQ(radio.selected, RADIO_PROFILE_SECONDARY);
  EXPECT_TRUE(radio.started);
  auto select = std::find(radio.order.begin(), radio.order.end(), 1);
  auto airtime = std::find(radio.order.begin(), radio.order.end(), 2);
  auto cad = std::find(radio.order.begin(), radio.order.end(), 3);
  ASSERT_NE(select, radio.order.end());
  ASSERT_NE(airtime, radio.order.end());
  ASSERT_NE(cad, radio.order.end());
  EXPECT_LT(select, airtime);
  EXPECT_LT(airtime, cad);

  d.loop();   // complete and release the outbound packet
}

TEST(DispatcherTransmit, RejectedPreparationDoesNotStartRadioAndReleasesPacket) {
  struct RejectPower : TestDispatcher {
    using TestDispatcher::TestDispatcher;
    bool failed = false;
    bool onBeforeTransmit(mesh::Packet*) override { return false; }
    void logTxFail(mesh::Packet*, int) override { failed = true; }
  };
  OrderRadio radio;
  FixedClock clock;
  StaticPoolPacketManager mgr(1);
  RejectPower d(radio, clock, mgr);
  d.begin();
  clock.now = 2;
  auto pkt = d.obtainNewPacket();
  ASSERT_NE(pkt, nullptr);
  pkt->header = (PAYLOAD_TYPE_TXT_MSG << PH_TYPE_SHIFT) | ROUTE_TYPE_DIRECT;
  d.sendPacket(pkt, 1, 0);
  d.loop();
  EXPECT_TRUE(d.failed);
  EXPECT_FALSE(radio.started);
  EXPECT_EQ(mgr.getFreeCount(), 1);
}

TEST(DispatcherProfiles, SelectFailureLeavesPacketQueued) {
  OrderRadio radio;
  FixedClock clock;
  StaticPoolPacketManager mgr(4);
  TestDispatcher d(radio, clock, mgr);
  d.begin();
  clock.now = 2;

  mesh::Packet* p = d.obtainNewPacket();
  ASSERT_NE(p, nullptr);
  p->header = (PAYLOAD_TYPE_ADVERT << PH_TYPE_SHIFT) | ROUTE_TYPE_FLOOD;
  p->setTxProfile(RADIO_PROFILE_SECONDARY);
  d.sendPacket(p, 1, 0);

  radio.select_ok = false;
  d.loop();
  EXPECT_FALSE(radio.started);
  EXPECT_EQ(mgr.getOutboundTotal(), 1);
}

TEST(DispatcherProfiles, ObtainNewPacketUsesDefault) {
  OrderRadio radio;
  FixedClock clock;
  StaticPoolPacketManager mgr(4);
  TestDispatcher d(radio, clock, mgr);
  d.setDefaultTxProfile(RADIO_PROFILE_SECONDARY);

  mesh::Packet* p = d.obtainNewPacket();
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(p->getTxProfile(), RADIO_PROFILE_SECONDARY);
  EXPECT_EQ(p->getRxProfile(), RADIO_PROFILE_UNKNOWN);
  d.releasePacket(p);
}

TEST(PacketPool, FreeResetsProfileByte) {
  StaticPoolPacketManager mgr(1);
  mesh::Packet* p = mgr.allocNew();
  ASSERT_NE(p, nullptr);
  p->setTxProfile(RADIO_PROFILE_SECONDARY);
  p->setRxProfile(RADIO_PROFILE_SECONDARY);
  mgr.free(p);

  mesh::Packet* again = mgr.allocNew();
  ASSERT_EQ(again, p);
  EXPECT_EQ(again->radio_profiles, 0);
  mgr.free(again);
}

// ---------------------------------------------------------------- policy

TEST(Radio2Policy, MatrixTargets) {
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);

  mesh::Packet advert = makePacket(PAYLOAD_TYPE_ADVERT, ROUTE_TYPE_FLOOD);
  r.setPolicy(RADIO2_ACTION_SAME, RADIO2_ACTION_SAME);
  EXPECT_EQ(r.actionFor(RADIO_PROFILE_PRIMARY, &advert), RADIO2_ACTION_SAME);
  EXPECT_EQ(r.targetFor(RADIO2_ACTION_SAME, RADIO_PROFILE_PRIMARY), RADIO_PROFILE_PRIMARY);
  EXPECT_EQ(r.targetFor(RADIO2_ACTION_SAME, RADIO_PROFILE_SECONDARY), RADIO_PROFILE_SECONDARY);

  r.setPolicy(RADIO2_ACTION_OTHER, RADIO2_ACTION_OTHER);
  EXPECT_EQ(r.targetFor(RADIO2_ACTION_OTHER, RADIO_PROFILE_PRIMARY), RADIO_PROFILE_SECONDARY);
  EXPECT_EQ(r.targetFor(RADIO2_ACTION_OTHER, RADIO_PROFILE_SECONDARY), RADIO_PROFILE_PRIMARY);

  r.setPolicy(RADIO2_ACTION_BOTH, RADIO2_ACTION_BOTH);
  EXPECT_EQ(r.targetFor(RADIO2_ACTION_BOTH, RADIO_PROFILE_PRIMARY), RADIO_PROFILE_PRIMARY);

  r.setPolicy(RADIO2_ACTION_DROP, RADIO2_ACTION_DROP);
  EXPECT_EQ(r.actionFor(RADIO_PROFILE_PRIMARY, &advert), RADIO2_ACTION_DROP);
}

TEST(Radio2Policy, OnlyBroadcastFloodCrosses) {
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  r.setPolicy(RADIO2_ACTION_OTHER, RADIO2_ACTION_OTHER);

  mesh::Packet advert = makePacket(PAYLOAD_TYPE_ADVERT, ROUTE_TYPE_FLOOD);
  mesh::Packet grp_txt = makePacket(PAYLOAD_TYPE_GRP_TXT, ROUTE_TYPE_FLOOD);
  mesh::Packet grp_data = makePacket(PAYLOAD_TYPE_GRP_DATA, ROUTE_TYPE_FLOOD);
  EXPECT_EQ(r.actionFor(RADIO_PROFILE_PRIMARY, &advert), RADIO2_ACTION_OTHER);
  EXPECT_EQ(r.actionFor(RADIO_PROFILE_PRIMARY, &grp_txt), RADIO2_ACTION_OTHER);
  EXPECT_EQ(r.actionFor(RADIO_PROFILE_PRIMARY, &grp_data), RADIO2_ACTION_OTHER);

  mesh::Packet direct_grp = makePacket(PAYLOAD_TYPE_GRP_TXT, ROUTE_TYPE_DIRECT);
  mesh::Packet unicast_flood = makePacket(PAYLOAD_TYPE_TXT_MSG, ROUTE_TYPE_FLOOD);
  mesh::Packet ack = makePacket(PAYLOAD_TYPE_ACK, ROUTE_TYPE_FLOOD);
  EXPECT_EQ(r.actionFor(RADIO_PROFILE_PRIMARY, &direct_grp), RADIO2_ACTION_SAME);
  EXPECT_EQ(r.actionFor(RADIO_PROFILE_PRIMARY, &unicast_flood), RADIO2_ACTION_SAME);
  EXPECT_EQ(r.actionFor(RADIO_PROFILE_PRIMARY, &ack), RADIO2_ACTION_SAME);

  // A non-crossable packet keeps an explicit drop.
  r.setPolicy(RADIO2_ACTION_DROP, RADIO2_ACTION_DROP);
  EXPECT_EQ(r.actionFor(RADIO_PROFILE_PRIMARY, &direct_grp), RADIO2_ACTION_DROP);
}

TEST(Radio2Policy, RepliesFollowOrigin) {
  FakeDevice dev;
  Radio2 r(dev);
  EXPECT_EQ(r.replyProfile(RADIO_PROFILE_PRIMARY), RADIO_PROFILE_PRIMARY);
  EXPECT_EQ(r.replyProfile(RADIO_PROFILE_SECONDARY), RADIO_PROFILE_SECONDARY);
  EXPECT_EQ(r.replyProfile(RADIO_PROFILE_UNKNOWN), RADIO_PROFILE_PRIMARY);
}

// ---------------------------------------------------------------- timing

TEST(Radio2Timing, KnownPresetMath) {
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  ASSERT_EQ(r.setPreset(915.0f, 125.0f, 10, 5), RADIO2_SET_OK);

  Radio2Timing t;
  ASSERT_TRUE(r.timing(&t));
  EXPECT_EQ(t.primary_capture_us, 49152u);
  EXPECT_EQ(t.secondary_capture_us, 49152u);
  EXPECT_EQ(t.primary_bound_us, 73920u);
  EXPECT_EQ(t.secondary_bound_us, 73920u);
}

TEST(Radio2Timing, UserPairOnSx126x) {
  FakeDevice dev;   // SX126x: 6-symbol capture cost
  Radio2 r(dev);
  r.setPrimary(910.525f, 62.5f, 7, 8);

  ASSERT_EQ(r.setPreset(911.5f, 500.0f, 10, 8), RADIO2_SET_OK);
  Radio2Timing t;
  ASSERT_TRUE(r.timing(&t));
  EXPECT_EQ(t.primary_capture_us, 12288u);
  EXPECT_EQ(t.secondary_bound_us, 12480u);
  // Overlap interval is [12288, 12480] us: both visits take its shortest
  // common safe length, the primary capture.
  EXPECT_EQ(t.primary_visit_us, 12288u);
  EXPECT_EQ(t.secondary_visit_us, 12288u);
  EXPECT_FALSE(t.lossy);
}

TEST(Radio2Timing, UserPairRejectedOnLr11x0) {
  FakeDevice dev;
  dev.capture = 8.0f;   // LR11x0
  Radio2 r(dev);
  r.setPrimary(910.525f, 62.5f, 7, 8);

  EXPECT_EQ(r.setPreset(911.5f, 500.0f, 10, 8), RADIO2_SET_UNSCANNABLE);
}

TEST(Radio2Timing, ReportsWhichBoundFailed) {
  NativeFS fs;
  FakeDevice dev;
  dev.capture = 8.0f;   // LR11x0
  Radio2 r(dev);

  // A persisted pair is only range-checked on load; the timing check happens
  // against the current radio and primary, so this can still be unusable.
  Radio2CfgRecord rec;
  memset(&rec, 0, sizeof(rec));
  memcpy(rec.magic, RADIO2_CFG_MAGIC, 4);
  rec.version = RADIO2_CFG_VERSION;
  rec.enabled = 1;
  rec.policy_primary = RADIO2_ACTION_SAME;
  rec.policy_secondary = RADIO2_ACTION_SAME;
  rec.advert = RADIO2_ADVERT_PRIMARY;
  rec.sf = 10;
  rec.cr = 8;
  rec.freq_mhz = 911.5f;
  rec.bw_khz = 500.0f;
  writeRadio2Config(fs, rec);
  r.load(&fs);
  ASSERT_EQ(r.getSecondaryProfile().freq, 911.5f);
  r.setPrimary(910.525f, 62.5f, 7, 8);

  char reply[CLI_REPLY_MAX];
  radio2CLI(r, false, false, "timing", reply);
  EXPECT_STREQ(reply, "unusable: primary capture 16ms > secondary-safe 8ms");
}

TEST(Radio2Timing, ReportsNoPreset) {
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);

  char reply[CLI_REPLY_MAX];
  radio2CLI(r, false, false, "timing", reply);
  EXPECT_STREQ(reply, "unusable: no preset configured");
}

TEST(Radio2Timing, SymmetricShares) {
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  ASSERT_EQ(r.setPreset(915.0f, 125.0f, 10, 5), RADIO2_SET_OK);
  ASSERT_TRUE(r.start(false, false));

  // Overlap interval is [49152, 73920] us: both visits take its shortest
  // common safe length, the capture time.
  Radio2Timing t;
  ASSERT_TRUE(r.timing(&t));
  EXPECT_FALSE(t.lossy);
  EXPECT_EQ(t.switch_learned_us, RADIO2_SWITCH_US);
  EXPECT_EQ(t.primary_visit_us, 49152u);
  EXPECT_EQ(t.secondary_visit_us, 49152u);
  EXPECT_EQ(t.primary_max_airtime_us, 2320384u);   // one max-length SF10/125k packet
  EXPECT_EQ(t.secondary_max_airtime_us, 2320384u);

  // No mode depends on elapsed time, packet history, or boot age.
  g_mock_millis += 3600000UL;
  ASSERT_TRUE(r.timing(&t));
  EXPECT_EQ(t.primary_visit_us, 49152u);
  EXPECT_EQ(t.secondary_visit_us, 49152u);
}

TEST(Radio2Timing, DisjointIntervalsUseNearestEndpoints) {
  // LR11x0 capture cost (8 symbols) on an SF8/SF9 pair at 125 kHz: the safe
  // intervals [capP, boundS] and [capS, boundP] are disjoint but nonempty, so
  // each visit takes the nearest endpoint of its own interval.
  {
    FakeDevice dev;
    dev.capture = 8.0f;
    Radio2 r(dev);
    r.setPrimary(910.525f, 125.0f, 8, 5);
    ASSERT_EQ(r.setPreset(915.0f, 125.0f, 9, 5), RADIO2_SET_OK);

    Radio2Timing t;
    ASSERT_TRUE(r.timing(&t));
    EXPECT_FALSE(t.lossy);
    EXPECT_EQ(t.primary_visit_us, 24768u);    // secondary bound: top of primary interval
    EXPECT_EQ(t.secondary_visit_us, 32768u);  // secondary capture: bottom of its interval
  }
  {
    // Same pair swapped: the disjoint direction flips.
    FakeDevice dev;
    dev.capture = 8.0f;
    Radio2 r(dev);
    r.setPrimary(910.525f, 125.0f, 9, 5);
    ASSERT_EQ(r.setPreset(915.0f, 125.0f, 8, 5), RADIO2_SET_OK);

    Radio2Timing t;
    ASSERT_TRUE(r.timing(&t));
    EXPECT_FALSE(t.lossy);
    EXPECT_EQ(t.primary_visit_us, 32768u);    // primary capture
    EXPECT_EQ(t.secondary_visit_us, 24768u);  // primary bound
  }
}

// Drive n visit switches through loop(), one per call, advancing mock time
// far past any visit length. Each switch is one estimator sample.
void runSwitches(Radio2& r, int n) {
  for (int i = 0; i < n; i++) {
    g_mock_millis += 1000;
    r.loop(&scheduler_fs, true);
  }
}

TEST(Radio2Estimator, ConvergesDownToMeasuredRetune) {
  g_mock_millis = 0;
  g_mock_micros = 0;
  FakeDevice dev;
  dev.switch_us = 1200;
  Radio2 r(dev);
  setPrimary(r);
  ASSERT_EQ(r.setPreset(915.0f, 125.0f, 10, 5), RADIO2_SET_OK);
  ASSERT_TRUE(r.start(false, false));

  runSwitches(r, 600);
  Radio2Timing t;
  ASSERT_TRUE(r.timing(&t));
  // Samples quantize to 1250 us; after 600 samples the gap to the 3000 us
  // cold default has decayed by about 90%.
  EXPECT_GE(t.switch_learned_us, 1250u);
  EXPECT_LT(t.switch_learned_us, 1500u);
  EXPECT_EQ(t.primary_visit_us, 49152u);   // shortest safe visit is the capture
  EXPECT_GT(t.primary_bound_us, 73920u);   // a faster retune widens the safe interval
}

TEST(Radio2Estimator, AttacksUpToCeilingThenLossy) {
  g_mock_millis = 0;
  g_mock_micros = 0;
  FakeDevice dev;
  dev.switch_us = 6000;
  Radio2 r(dev);
  r.setPrimary(910.525f, 62.5f, 7, 8);
  ASSERT_EQ(r.setPreset(911.5f, 500.0f, 10, 8), RADIO2_SET_OK);
  ASSERT_TRUE(r.start(false, false));

  Radio2Timing t;
  ASSERT_TRUE(r.timing(&t));
  EXPECT_FALSE(t.lossy);
  EXPECT_EQ(t.primary_visit_us, 12288u);

  runSwitches(r, 3);
  ASSERT_TRUE(r.timing(&t));
  // The first 6000 us sample raises the estimate immediately. This pair's
  // ceiling is 3096 us, so visits clamp there: both intervals collapse to
  // the single common visit at the capture time.
  EXPECT_EQ(t.switch_learned_us, 6000u);
  EXPECT_TRUE(t.lossy);
  EXPECT_EQ(t.primary_visit_us, 12288u);
  EXPECT_EQ(t.secondary_visit_us, 12288u);

  // A spike decays: back at 3000 us samples, the estimate releases below
  // the ceiling within a few hundred retunes and lossy clears.
  dev.switch_us = 3000;
  runSwitches(r, 1200);
  ASSERT_TRUE(r.timing(&t));
  EXPECT_LT(t.switch_learned_us, 3096u);
  EXPECT_FALSE(t.lossy);
}

TEST(Radio2Estimator, IgnoresFailedAndPathologicalSamples) {
  g_mock_millis = 0;
  g_mock_micros = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  ASSERT_EQ(r.setPreset(915.0f, 125.0f, 10, 5), RADIO2_SET_OK);
  ASSERT_TRUE(r.start(false, false));

  dev.retune_ok = false;
  dev.switch_us = 9000;
  runSwitches(r, 3);
  Radio2Timing t;
  ASSERT_TRUE(r.timing(&t));
  EXPECT_EQ(t.switch_learned_us, RADIO2_SWITCH_US);   // failures teach nothing

  dev.retune_ok = true;
  dev.switch_us = 200000;   // beyond the sanity cap: a stall, not a retune
  runSwitches(r, 3);
  ASSERT_TRUE(r.timing(&t));
  EXPECT_EQ(t.switch_learned_us, RADIO2_SWITCH_US);
}

TEST(Radio2Timing, UnsafePairRejected) {
  FakeDevice dev;
  Radio2 r(dev);
  r.setPrimary(910.0f, 500.0f, 5, 5);   // fast, wide: tiny primary bound
  EXPECT_EQ(r.setPreset(915.0f, 125.0f, 12, 5), RADIO2_SET_UNSCANNABLE);

  // The refused preset was not committed, so the live pair is still unset.
  Radio2Timing t;
  EXPECT_FALSE(r.timing(&t));
  EXPECT_EQ(r.getSecondaryProfile().freq, 0.0f);
}

TEST(Radio2Timing, OverlapRejected) {
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  EXPECT_EQ(r.setPreset(910.6f, 125.0f, 10, 5), RADIO2_SET_OVERLAP);
  // A rejected preset leaves the previous one unchanged.
  EXPECT_EQ(r.getSecondaryProfile().freq, 0.0f);
}

TEST(Radio2Scheduler, SleepDeadline) {
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  r.setPreset(915.0f, 125.0f, 10, 5);
  r.start(false, false);

  EXPECT_GT(r.getSleepMs(), 0u);
  EXPECT_LE(r.getSleepMs(), RADIO2_SLEEP_MAX_MS);

  dev.completed = true;
  EXPECT_EQ(r.getSleepMs(), 1u);
  dev.completed = false;

  // Turning it off is deferred too, so the deadline still matters until the
  // apply lands and the radio is back on primary.
  r.setEnabled(false);
  EXPECT_GT(r.getSleepMs(), 0u);
  g_mock_millis += RADIO2_APPLY_DELAY_MS;
  r.loop(&scheduler_fs, true);
  EXPECT_EQ(r.getSleepMs(), 0u);
}

TEST(Radio2Scheduler, SleepCoversDeferredApply) {
  g_mock_millis = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  ASSERT_EQ(r.setPreset(915.0f, 125.0f, 10, 5), RADIO2_SET_OK);
  ASSERT_TRUE(r.hasPendingApply());

  // The deferred apply is a wake deadline; the stock sleep would delay it.
  uint32_t ms = r.getSleepMs();
  EXPECT_GT(ms, 0u);
  EXPECT_LE(ms, RADIO2_SLEEP_MAX_MS);

  g_mock_millis += RADIO2_APPLY_DELAY_MS;
  EXPECT_EQ(r.getSleepMs(), 1u);
  r.loop(&scheduler_fs, true);
  EXPECT_FALSE(r.hasPendingApply());
}

TEST(Radio2Scheduler, SleepCoversRetuneHome) {
  g_mock_millis = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  r.setPreset(915.0f, 125.0f, 10, 5);
  ASSERT_TRUE(r.start(false, false));
  g_mock_millis += 200;
  r.loop(&scheduler_fs, true);
  ASSERT_EQ(r.currentProfile(), RADIO_PROFILE_SECONDARY);

  // The disable lands while a receive blocks the retune home: the deadline to
  // get back to primary must survive the stock sleep path.
  dev.in_progress = true;
  r.setEnabled(false);
  g_mock_millis += RADIO2_APPLY_DELAY_MS;
  r.loop(&scheduler_fs, true);
  EXPECT_FALSE(r.isScanning());
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_SECONDARY);
  EXPECT_GT(r.getSleepMs(), 0u);
  EXPECT_LE(r.getSleepMs(), RADIO2_SWITCH_RETRY_MS);
}

TEST(Radio2Scheduler, StuckOutboundDoesNotStrandSecondary) {
  g_mock_millis = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  ASSERT_EQ(r.setPreset(915.0f, 125.0f, 10, 5), RADIO2_SET_OK);
  ASSERT_TRUE(r.start(false, false));

  g_mock_millis += 200;
  r.loop(&scheduler_fs, true);
  ASSERT_EQ(r.currentProfile(), RADIO_PROFILE_SECONDARY);

  // A reply that is never acknowledged keeps the outbound queue busy and the
  // radio transmitting, so the scheduler holds on the secondary preset.
  dev.in_recv = false;
  r.setEnabled(false);
  g_mock_millis += RADIO2_APPLY_DELAY_MS;
  r.loop(&scheduler_fs, false);
  EXPECT_TRUE(r.hasPendingApply());
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_SECONDARY);
  EXPECT_TRUE(r.needsService());

  // The bound wins over the stuck queue: the node returns to primary.
  g_mock_millis += RADIO2_APPLY_MAX_QUIET_WAIT_MS;
  r.loop(&scheduler_fs, false);
  EXPECT_FALSE(r.hasPendingApply());
  EXPECT_FALSE(r.isScanning());
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_PRIMARY);
}

// ---------------------------------------------------------------- scheduler

TEST(Radio2Isolation, DisabledIsInert) {
  g_mock_millis = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);

  EXPECT_FALSE(r.needsService());
  EXPECT_FALSE(r.start(false, false));
  EXPECT_FALSE(r.needsService());
  EXPECT_FALSE(r.isScanning());
  EXPECT_EQ(r.getSleepMs(), 0u);

  // A secondary-target packet falls back to primary without any retune.
  EXPECT_TRUE(r.selectTxProfile(RADIO_PROFILE_SECONDARY));
  EXPECT_EQ(dev.retunes, 0);

  r.loop(&scheduler_fs, true);
  EXPECT_EQ(dev.retunes, 0);
}

TEST(Radio2Isolation, DisableSettlesBackToIdle) {
  g_mock_millis = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  ASSERT_EQ(r.setPreset(915.0f, 125.0f, 10, 5), RADIO2_SET_OK);
  g_mock_millis += RADIO2_APPLY_DELAY_MS;
  r.loop(&scheduler_fs, true);
  ASSERT_TRUE(r.isScanning());

  r.setEnabled(false);
  g_mock_millis += RADIO2_APPLY_DELAY_MS;
  r.loop(&scheduler_fs, true);
  EXPECT_FALSE(r.isScanning());
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_PRIMARY);

  g_mock_millis += LAZY_SAVE_DELAY_MS + 1;   // let the config write finish
  r.loop(&scheduler_fs, true);
  EXPECT_FALSE(r.needsService());   // nothing left to service while off
}

TEST(Radio2Isolation, PausedDoesNotAdvertiseOnBoth) {
  g_mock_millis = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  ASSERT_EQ(r.setPreset(915.0f, 125.0f, 10, 5), RADIO2_SET_OK);
  g_mock_millis += RADIO2_APPLY_DELAY_MS;
  r.loop(&scheduler_fs, true);
  r.setAdvert(RADIO2_ADVERT_BOTH);
  ASSERT_TRUE(r.advertBoth());

  r.pauseForPrimaryChange();
  EXPECT_FALSE(r.advertBoth());
  EXPECT_TRUE(r.needsService());

  char reply[CLI_REPLY_MAX];
  radio2CLI(r, false, false, "status", reply);
  EXPECT_STREQ(reply, "off; paused; preset=915,125,10,5");
}

TEST(Radio2Isolation, PausedSendsOnPrimary) {
  g_mock_millis = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  ASSERT_EQ(r.setPreset(915.0f, 125.0f, 10, 5), RADIO2_SET_OK);
  g_mock_millis += RADIO2_APPLY_DELAY_MS;
  r.loop(&scheduler_fs, true);
  ASSERT_TRUE(r.isScanning());

  r.pauseForPrimaryChange();
  int retunes = dev.retunes;
  EXPECT_FALSE(r.isScanning());
  // A queued secondary-target packet must not retune away from the temporary
  // primary change; it falls back to the current primary.
  EXPECT_TRUE(r.selectTxProfile(RADIO_PROFILE_SECONDARY));
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_PRIMARY);
  EXPECT_EQ(dev.retunes, retunes);
}

TEST(Radio2Scheduler, DisabledDoesNotStart) {
  g_mock_millis = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  ASSERT_EQ(r.setPreset(915.0f, 125.0f, 10, 5), RADIO2_SET_OK);
  r.setAdvert(RADIO2_ADVERT_BOTH);
  r.setEnabled(false);

  EXPECT_FALSE(r.start(false, false));
  EXPECT_FALSE(r.isScanning());
  EXPECT_FALSE(r.advertBoth());   // a disabled scanner must not duplicate adverts
  r.loop(&scheduler_fs, true);
  EXPECT_FALSE(r.isScanning());
}

TEST(Radio2Scheduler, AlternatesProfiles) {
  g_mock_millis = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  r.setPreset(915.0f, 125.0f, 10, 5);
  ASSERT_TRUE(r.start(false, false));

  Radio2Timing t;
  ASSERT_TRUE(r.timing(&t));
  g_mock_millis += (t.primary_visit_us + 999) / 1000 + 1;   // past the primary visit
  r.loop(&scheduler_fs, true);
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_SECONDARY);
  EXPECT_EQ(dev.retunes, 1);

  g_mock_millis += (t.secondary_visit_us + 999) / 1000 + 1;   // past the secondary visit
  r.loop(&scheduler_fs, true);
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_PRIMARY);
  EXPECT_EQ(dev.retunes, 2);
}

TEST(Radio2Scheduler, VisitAfterSlowRetuneUsesLearnedEstimate) {
  // The retune that enters a visit is also the sample that moves the
  // estimate, so the visit just entered must be scheduled from the updated
  // timing and anchored when listening actually starts, not when the switch
  // began.
  g_mock_millis = 0;
  g_mock_micros = 0;
  FakeDevice dev;
  dev.switch_us = 20000;   // attacks the estimate to 20000 us on the first switch
  dev.switch_ms = 20;      // and consumes 20 ms of the visit clock
  Radio2 r(dev);
  r.setPrimary(910.525f, 125.0f, 8, 5);
  ASSERT_EQ(r.setPreset(915.0f, 125.0f, 8, 5), RADIO2_SET_OK);
  ASSERT_TRUE(r.start(false, false));

  Radio2Timing t;
  ASSERT_TRUE(r.timing(&t));
  EXPECT_EQ(t.primary_visit_us, 12288u);   // shortest safe visit for this pair
  EXPECT_FALSE(t.lossy);

  g_mock_millis += (t.primary_visit_us + 999) / 1000 + 1;   // past the primary visit
  r.loop(&scheduler_fs, true);                               // switches and learns 20 ms
  ASSERT_EQ(r.currentProfile(), RADIO_PROFILE_SECONDARY);
  EXPECT_EQ(g_mock_millis, 34u);            // the retune itself advanced the clock

  ASSERT_TRUE(r.timing(&t));
  EXPECT_TRUE(t.lossy);                      // 20 ms is past this pair's ceiling
  EXPECT_EQ(t.secondary_visit_us, 12288u);   // visits clamped at the ceiling

  // The retune consumed 20 ms. A stale pre-retune anchor would already have
  // expired; the fresh visit runs for its full length after listening starts.
  g_mock_millis = 40;
  r.loop(&scheduler_fs, true);
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_SECONDARY);
  g_mock_millis = 47;
  r.loop(&scheduler_fs, true);
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_PRIMARY);
}

TEST(Radio2Scheduler, PrimaryInProgressDefers) {
  g_mock_millis = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  r.setPreset(915.0f, 125.0f, 10, 5);
  ASSERT_TRUE(r.start(false, false));

  dev.in_progress = true;
  g_mock_millis += 200;
  r.loop(&scheduler_fs, true);
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_PRIMARY);

  dev.in_progress = false;
  g_mock_millis += 2;
  r.loop(&scheduler_fs, true);
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_SECONDARY);
}

TEST(Radio2Scheduler, SecondaryReceiveFinishesPastVisit) {
  g_mock_millis = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  r.setPreset(915.0f, 125.0f, 10, 5);
  ASSERT_TRUE(r.start(false, false));

  Radio2Timing t;
  ASSERT_TRUE(r.timing(&t));
  g_mock_millis += (t.primary_visit_us + 999) / 1000 + 1;
  r.loop(&scheduler_fs, true);
  ASSERT_EQ(r.currentProfile(), RADIO_PROFILE_SECONDARY);

  // A packet has started: switching away now would lose it and cost the
  // other preset at most one packet, so the receive is allowed to finish
  // instead of being abandoned at the visit deadline.
  dev.in_progress = true;
  g_mock_millis += (t.secondary_visit_us + 999) / 1000 + 1;
  r.loop(&scheduler_fs, true);
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_SECONDARY);

  // Completion is handed to the core before the scheduler may retune.
  dev.in_progress = false;
  dev.completed = true;
  r.loop(&scheduler_fs, true);
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_SECONDARY);

  dev.completed = false;
  g_mock_millis += 2;
  r.loop(&scheduler_fs, true);
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_PRIMARY);
}

TEST(Radio2Scheduler, SecondaryRunawayReceiveAbandoned) {
  g_mock_millis = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  r.setPreset(915.0f, 125.0f, 10, 5);
  ASSERT_TRUE(r.start(false, false));

  Radio2Timing t;
  ASSERT_TRUE(r.timing(&t));
  g_mock_millis += (t.primary_visit_us + 999) / 1000 + 1;
  r.loop(&scheduler_fs, true);
  ASSERT_EQ(r.currentProfile(), RADIO_PROFILE_SECONDARY);

  // A receive that never completes is bounded by one full packet's airtime.
  dev.in_progress = true;
  g_mock_millis += (t.secondary_visit_us + 999) / 1000 + 1;
  r.loop(&scheduler_fs, true);
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_SECONDARY);

  g_mock_millis += (t.secondary_max_airtime_us + 999) / 1000 + 10;
  r.loop(&scheduler_fs, true);
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_PRIMARY);
}

TEST(Radio2Scheduler, PrimaryRunawayReceiveAbandoned) {
  g_mock_millis = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  r.setPreset(915.0f, 125.0f, 10, 5);
  ASSERT_TRUE(r.start(false, false));

  Radio2Timing t;
  ASSERT_TRUE(r.timing(&t));

  // Same bound on the primary side: a stuck receive there must not hold the
  // secondary visit indefinitely either.
  dev.in_progress = true;
  g_mock_millis += (t.primary_visit_us + 999) / 1000 + 1;
  r.loop(&scheduler_fs, true);
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_PRIMARY);

  g_mock_millis += (t.primary_max_airtime_us + 999) / 1000 + 10;
  r.loop(&scheduler_fs, true);
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_SECONDARY);
  EXPECT_EQ(dev.retunes, 1);
}

TEST(Radio2Scheduler, TxBlocksSwitching) {
  g_mock_millis = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  r.setPreset(915.0f, 125.0f, 10, 5);
  ASSERT_TRUE(r.start(false, false));

  dev.in_recv = false;   // TX in progress
  g_mock_millis += 200;
  r.loop(&scheduler_fs, true);
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_PRIMARY);
  EXPECT_EQ(dev.retunes, 0);
}

TEST(Radio2Scheduler, SwitchFailureDisablesScanning) {
  g_mock_millis = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  r.setPreset(915.0f, 125.0f, 10, 5);
  ASSERT_TRUE(r.start(false, false));

  dev.retune_ok = false;
  for (uint32_t i = 0; i < RADIO2_MAX_SWITCH_FAILURES + 2; i++) {
    g_mock_millis += RADIO2_SWITCH_RETRY_MS + 100;
    r.loop(&scheduler_fs, true);
  }
  EXPECT_FALSE(r.isScanning());
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_PRIMARY);
  EXPECT_EQ(r.getSwitchErrors(), RADIO2_MAX_SWITCH_FAILURES);
}

TEST(Radio2Scheduler, TimingIgnoresHeardPrimaryPackets) {
  g_mock_millis = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  r.setPreset(915.0f, 125.0f, 10, 5);
  ASSERT_TRUE(r.start(false, false));

  Radio2Timing before;
  ASSERT_TRUE(r.timing(&before));

  // Neither elapsed time nor primary packets heard change the visits: only
  // measured retunes move the estimate, and none happened without loop().
  g_mock_millis += 3600000UL;
  for (int i = 0; i < 100; i++) r.noteRx(RADIO_PROFILE_PRIMARY);
  Radio2Timing after;
  ASSERT_TRUE(r.timing(&after));
  EXPECT_EQ(after.primary_visit_us, before.primary_visit_us);
  EXPECT_EQ(after.secondary_visit_us, before.secondary_visit_us);
  EXPECT_EQ(after.switch_learned_us, before.switch_learned_us);
  EXPECT_FALSE(after.lossy);
}

// ---------------------------------------------------------------- persistence

TEST(Radio2Persistence, Roundtrip) {
  NativeFS fs;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  ASSERT_EQ(r.setPreset(915.0f, 125.0f, 10, 5), RADIO2_SET_OK);
  r.setPolicy(RADIO2_ACTION_OTHER, RADIO2_ACTION_DROP);
  r.setAdvert(RADIO2_ADVERT_BOTH);
  r.save(&fs);

  Radio2 loaded(dev);
  loaded.begin(&fs);
  EXPECT_TRUE(loaded.isEnabled());
  EXPECT_EQ(loaded.getSecondaryProfile().freq, 915.0f);
  EXPECT_EQ(loaded.getSecondaryProfile().bw, 125.0f);
  EXPECT_EQ(loaded.getSecondaryProfile().sf, 10);
  EXPECT_EQ(loaded.getSecondaryProfile().cr, 5);
  EXPECT_EQ(loaded.getPolicyPrimary(), RADIO2_ACTION_OTHER);
  EXPECT_EQ(loaded.getPolicySecondary(), RADIO2_ACTION_DROP);
  EXPECT_EQ(loaded.getAdvert(), RADIO2_ADVERT_BOTH);
}

TEST(Radio2Persistence, DisabledKeepsPreset) {
  NativeFS fs;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  ASSERT_EQ(r.setPreset(915.0f, 125.0f, 10, 5), RADIO2_SET_OK);
  r.setEnabled(false);
  r.save(&fs);

  Radio2 loaded(dev);
  loaded.begin(&fs);
  EXPECT_FALSE(loaded.isEnabled());
  EXPECT_EQ(loaded.getSecondaryProfile().freq, 915.0f);
}

TEST(Radio2Persistence, TruncatedRejected) {
  NativeFS fs;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  ASSERT_EQ(r.setPreset(915.0f, 125.0f, 10, 5), RADIO2_SET_OK);
  r.save(&fs);

  fs.files[RADIO2_CFG_FILE].resize(10);
  Radio2 loaded(dev);
  loaded.begin(&fs);
  EXPECT_FALSE(loaded.isEnabled());
  EXPECT_EQ(loaded.getSecondaryProfile().freq, 0.0f);
}

TEST(Radio2Persistence, BadCrcRejected) {
  NativeFS fs;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  ASSERT_EQ(r.setPreset(915.0f, 125.0f, 10, 5), RADIO2_SET_OK);
  r.save(&fs);

  fs.files[RADIO2_CFG_FILE][5] ^= 0xFF;
  Radio2 loaded(dev);
  loaded.begin(&fs);
  EXPECT_FALSE(loaded.isEnabled());
}

TEST(Radio2Persistence, BackupRecovery) {
  NativeFS fs;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  ASSERT_EQ(r.setPreset(915.0f, 125.0f, 10, 5), RADIO2_SET_OK);

  r.save(&fs);                        // canonical: 915
  ASSERT_EQ(r.setPreset(916.0f, 125.0f, 10, 5), RADIO2_SET_OK);
  r.save(&fs);                        // canonical: 916, backup: 915
  ASSERT_TRUE(fs.exists("/radio2_cfg.bak"));

  fs.files[RADIO2_CFG_FILE].resize(3);
  Radio2 loaded(dev);
  loaded.begin(&fs);
  EXPECT_TRUE(loaded.isEnabled());
  EXPECT_EQ(loaded.getSecondaryProfile().freq, 915.0f);
}

// ---------------------------------------------------------------- CLI

TEST(Radio2Cli, StatusOff) {
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  char reply[CLI_REPLY_MAX];
  radio2CLI(r, false, false, "", reply);
  EXPECT_STREQ(reply, "off; preset=0,0,0,0");
}

TEST(Radio2Cli, SetPresetAndStatus) {
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  char reply[CLI_REPLY_MAX];

  radio2CLI(r, false, false, "915,125,10,5", reply);
  EXPECT_STREQ(reply, "OK - radio2 915,125,10,5");
  EXPECT_TRUE(r.isEnabled());

  radio2CLI(r, false, false, "status", reply);
  EXPECT_NE(strstr(reply, "apply=pending"), nullptr);

  g_mock_millis += RADIO2_APPLY_DELAY_MS;
  r.loop(&scheduler_fs, true);
  EXPECT_TRUE(r.isScanning());

  radio2CLI(r, false, false, "status", reply);
  EXPECT_NE(strstr(reply, "on; "), nullptr);
  EXPECT_NE(strstr(reply, "at="), nullptr);
  EXPECT_LE(strlen(reply), (size_t)CLI_REPLY_MAX - 1);
}

// The scanning line must stay short as counters grow digits: a cut at the reply
// bound would lose the preset at the end, which other tools parse from status.
// The 139-char bound: text plus the 5-byte direct-reply header fills exactly
// one 144-byte cipher block, a 150-byte raw frame at zero path bytes, under
// the stock companion firmware's 173-byte log-forward limit with headroom
// for path bytes.
TEST(Radio2Cli, ScanningStatusKeepsPresetWithLargeCounters) {
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  char reply[CLI_REPLY_MAX];

  radio2CLI(r, false, false, "915,125,10,5", reply);
  g_mock_millis += RADIO2_APPLY_DELAY_MS;
  r.loop(&scheduler_fs, true);
  ASSERT_TRUE(r.isScanning());

  for (int i = 0; i < 200000; i++) {
    r.noteRx(RADIO_PROFILE_PRIMARY);
    r.noteRx(RADIO_PROFILE_SECONDARY);
    r.noteTx(RADIO_PROFILE_PRIMARY);
    r.noteTx(RADIO_PROFILE_SECONDARY);
    r.noteBoth();
  }
  radio2CLI(r, false, false, "status", reply);
  const char* preset = strstr(reply, "; preset=915,125,10,5");
  ASSERT_NE(preset, nullptr) << reply;
  EXPECT_STREQ(preset, "; preset=915,125,10,5");
  EXPECT_EQ(strstr(reply, "..."), nullptr) << reply;
  EXPECT_LE(strlen(reply), (size_t)139) << reply;
  EXPECT_EQ(strstr(reply, "lossy"), nullptr) << reply;
  EXPECT_EQ(strstr(reply, "split="), nullptr) << reply;
  EXPECT_EQ(strstr(reply, "nf="), nullptr) << reply;
  EXPECT_EQ(strstr(reply, "sw="), nullptr) << reply;
  EXPECT_EQ(strstr(reply, "bdrop="), nullptr) << reply;
  EXPECT_EQ(strstr(reply, "drop="), nullptr) << reply;
  EXPECT_EQ(strstr(reply, "abrt="), nullptr) << reply;

  // The pending form is the longest variant ("; apply=pending" adds 15 chars):
  // it must keep the new preset whole at the same bound.
  radio2CLI(r, false, false, "915,125,10,6", reply);
  radio2CLI(r, false, false, "status", reply);
  EXPECT_NE(strstr(reply, "apply=pending"), nullptr) << reply;
  preset = strstr(reply, "; preset=915,125,10,6");
  ASSERT_NE(preset, nullptr) << reply;
  EXPECT_STREQ(preset, "; preset=915,125,10,6");
  EXPECT_LE(strlen(reply), (size_t)139) << reply;
}

TEST(Radio2Cli, PolicyAndAdvert) {
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  char reply[CLI_REPLY_MAX];

  radio2CLI(r, false, false, "policy", reply);
  EXPECT_STREQ(reply, "> primary=same,secondary=same");

  radio2CLI(r, false, false, "policy other", reply);
  EXPECT_STREQ(reply, "OK - radio2 policy primary=other,secondary=other");

  radio2CLI(r, false, false, "policy other drop", reply);
  EXPECT_STREQ(reply, "OK - radio2 policy primary=other,secondary=drop");

  radio2CLI(r, false, false, "policy nope", reply);
  EXPECT_STREQ(reply, "Err - value");

  radio2CLI(r, false, false, "advert", reply);
  EXPECT_STREQ(reply, "> primary");
  radio2CLI(r, false, false, "advert both", reply);
  EXPECT_STREQ(reply, "OK - radio2 advert both");
  radio2CLI(r, false, false, "advert nope", reply);
  EXPECT_STREQ(reply, "Err - value");
}

TEST(Radio2Cli, Off) {
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  char reply[CLI_REPLY_MAX];

  radio2CLI(r, false, false, "915,125,10,5", reply);
  radio2CLI(r, false, false, "off", reply);
  EXPECT_STREQ(reply, "OK - radio2 off");
  EXPECT_FALSE(r.isEnabled());
  g_mock_millis += RADIO2_APPLY_DELAY_MS;
  r.loop(&scheduler_fs, true);
  EXPECT_FALSE(r.isScanning());
}

TEST(Radio2Cli, Errors) {
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  char reply[CLI_REPLY_MAX];

  radio2CLI(r, false, false, "915,125", reply);
  EXPECT_STREQ(reply, "Err - value");

  radio2CLI(r, false, false, "915,125,10,5", reply);
  EXPECT_STREQ(reply, "OK - radio2 915,125,10,5");

  radio2CLI(r, false, false, "910.6,125,10,5", reply);
  EXPECT_STREQ(reply, "Err - state");

  radio2CLI(r, true, false, "916,125,10,5", reply);
  EXPECT_STREQ(reply, "Err - state");

  radio2CLI(r, false, true, "916,125,10,5", reply);
  EXPECT_STREQ(reply, "Err - state");

  radio2CLI(r, false, false, "status junk", reply);
  EXPECT_STREQ(reply, "Err - usage");
  EXPECT_LE(strlen(reply), (size_t)CLI_REPLY_MAX - 1);

  radio2CLI(r, false, false, "915,125,10,5 junk", reply);
  EXPECT_STREQ(reply, "Err - usage");

  radio2CLI(r, false, false, "915,125,10,5,6", reply);
  EXPECT_STREQ(reply, "Err - value");
}

TEST(Radio2Cli, Timing) {
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  char reply[CLI_REPLY_MAX];
  radio2CLI(r, false, false, "915,125,10,5", reply);
  radio2CLI(r, false, false, "timing", reply);
  // Symmetric SF10 pair at the cold-start estimate: equal 49 ms visits (the
  // shortest safe length), and no mode field (there is no mode to report any
  // more).
  EXPECT_STREQ(reply, "primary=49ms; secondary=49ms; split=50/50; switch=3ms");
  EXPECT_EQ(strstr(reply, "mode="), nullptr);
  EXPECT_EQ(strstr(reply, "lossy"), nullptr);
  EXPECT_LE(strlen(reply), (size_t)CLI_REPLY_MAX - 1);
}

TEST(Radio2Battery, HoldStopsScanningAndReleaseResumes) {
  g_mock_millis = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  ASSERT_EQ(r.setPreset(915.0f, 125.0f, 10, 5), RADIO2_SET_OK);
  g_mock_millis += RADIO2_APPLY_DELAY_MS;
  r.loop(&scheduler_fs, true);
  ASSERT_TRUE(r.isScanning());
  r.setAdvert(RADIO2_ADVERT_BOTH);
  ASSERT_TRUE(r.advertBoth());

  r.setBatteryHold(true, false, false);
  EXPECT_TRUE(r.isBatteryHeld());
  EXPECT_FALSE(r.isScanning());
  EXPECT_FALSE(r.advertBoth());
  int retunes = dev.retunes;
  EXPECT_TRUE(r.selectTxProfile(RADIO_PROFILE_SECONDARY));
  EXPECT_EQ(dev.retunes, retunes);   // stays on primary while held
  char reply[CLI_REPLY_MAX];
  radio2CLI(r, false, false, "status", reply);
  EXPECT_STREQ(reply, "off; battery; preset=915,125,10,5");

  r.setBatteryHold(false, false, false);
  EXPECT_FALSE(r.isBatteryHeld());
  EXPECT_TRUE(r.isScanning());
  EXPECT_TRUE(r.advertBoth());
  EXPECT_TRUE(r.isEnabled());
}

TEST(Radio2Battery, HoldReturnsSecondaryToPrimaryBeforeRelease) {
  g_mock_millis = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  ASSERT_EQ(r.setPreset(915.0f, 125.0f, 10, 5), RADIO2_SET_OK);
  ASSERT_TRUE(r.start(false, false));
  g_mock_millis += 200;
  r.loop(&scheduler_fs, true);
  ASSERT_EQ(r.currentProfile(), RADIO_PROFILE_SECONDARY);

  r.setBatteryHold(true, false, false);
  EXPECT_FALSE(r.isScanning());
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_SECONDARY);   // loop owns the retune
  EXPECT_TRUE(r.needsService());
  int retunes = dev.retunes;
  r.loop(&scheduler_fs, true);
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_PRIMARY);
  EXPECT_EQ(dev.retunes, retunes + 1);
  EXPECT_FALSE(r.isScanning());

  r.setBatteryHold(false, false, false);
  EXPECT_TRUE(r.isScanning());
  EXPECT_EQ(r.currentProfile(), RADIO_PROFILE_PRIMARY);
}

TEST(Radio2Battery, ReleaseRevalidatesRxpsAndExtraSfConflicts) {
  g_mock_millis = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  ASSERT_EQ(r.setPreset(915.0f, 125.0f, 10, 5), RADIO2_SET_OK);
  ASSERT_TRUE(r.start(false, false));

  r.setBatteryHold(true, false, false);
  r.setBatteryHold(false, true, false);
  EXPECT_FALSE(r.isScanning());
  EXPECT_EQ(r.conflict(), RADIO2_CONFLICT_RXPS);
  char reply[CLI_REPLY_MAX];
  radio2CLI(r, false, false, "status", reply);
  EXPECT_STREQ(reply, "off; conflict=radio.rxps; preset=915,125,10,5");

  r.setBatteryHold(true, false, false);
  r.setBatteryHold(false, false, true);
  EXPECT_FALSE(r.isScanning());
  EXPECT_EQ(r.conflict(), RADIO2_CONFLICT_EXTRA_SF);
}

TEST(Radio2Battery, HoldWaitsForTemporaryPrimaryToRevert) {
  g_mock_millis = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  ASSERT_EQ(r.setPreset(915.0f, 125.0f, 10, 5), RADIO2_SET_OK);
  ASSERT_TRUE(r.start(false, false));

  r.pauseForPrimaryChange();
  r.setBatteryHold(true, false, false);
  r.resumeAfterPrimaryChange(false, false);   // temp primary reverts while battery still held
  EXPECT_FALSE(r.isScanning());
  EXPECT_TRUE(r.isBatteryHeld());

  r.setBatteryHold(false, false, false);
  EXPECT_TRUE(r.isScanning());
}

TEST(Radio2Battery, DeferredApplyWaitsForBatteryRelease) {
  g_mock_millis = 0;
  FakeDevice dev;
  Radio2 r(dev);
  setPrimary(r);
  ASSERT_EQ(r.setPreset(915.0f, 125.0f, 10, 5), RADIO2_SET_OK);
  r.setBatteryHold(true, false, false);
  g_mock_millis += RADIO2_APPLY_DELAY_MS;
  r.loop(&scheduler_fs, true);
  EXPECT_FALSE(r.hasPendingApply());
  EXPECT_FALSE(r.isScanning());
  EXPECT_TRUE(r.isEnabled());

  // A preset edited while held is saved, but scanning still waits for release.
  ASSERT_EQ(r.setPreset(916.0f, 125.0f, 10, 5), RADIO2_SET_OK);
  g_mock_millis += RADIO2_APPLY_DELAY_MS;
  r.loop(&scheduler_fs, true);
  EXPECT_FALSE(r.isScanning());
  EXPECT_FALSE(r.hasPendingApply());

  r.setBatteryHold(false, false, false);
  EXPECT_TRUE(r.isScanning());
  EXPECT_EQ(r.getSecondaryProfile().freq, 916.0f);
}

int main(int argc, char **argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
