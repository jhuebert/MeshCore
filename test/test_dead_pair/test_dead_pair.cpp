// test_dead_pair.cpp: native unit tests for the dead-pair backoff filter
// (examples/simple_repeater/DeadPairFilter.*). Built by [env:native_dead_pair]
// in platformio.ini. CLI and filter-config integration live in the packet
// filter and fork config suites.

#include <gtest/gtest.h>

#include <stdint.h>

#include <Arduino.h>
#include "DeadPairFilter.h"

using mesh::Packet;

static const uint8_t SELF = 0x42;

static uint64_t mins(uint32_t m) { return (uint64_t)m * 60000ULL; }

static Packet req(uint8_t dst, uint8_t src, uint8_t route = ROUTE_TYPE_FLOOD) {
  Packet p;
  p.header = route | (PAYLOAD_TYPE_REQ << PH_TYPE_SHIFT);
  p.payload[0] = dst;
  p.payload[1] = src;
  p.payload_len = 20;
  return p;
}

static Packet anon(uint8_t dst, uint32_t key) {
  Packet p;
  p.header = ROUTE_TYPE_FLOOD | (PAYLOAD_TYPE_ANON_REQ << PH_TYPE_SHIFT);
  p.payload[0] = dst;
  p.payload[1] = (uint8_t)(key >> 24);
  p.payload[2] = (uint8_t)(key >> 16);
  p.payload[3] = (uint8_t)(key >> 8);
  p.payload[4] = (uint8_t)key;
  p.payload_len = 1 + PUB_KEY_SIZE + 2 + 16;
  return p;
}

static Packet reply(uint8_t type, uint8_t requester, uint8_t target,
                    uint8_t route = ROUTE_TYPE_DIRECT) {
  Packet p;
  p.header = route | (type << PH_TYPE_SHIFT);
  p.payload[0] = requester;
  p.payload[1] = target;
  p.payload_len = 20;
  return p;
}

// Sends `n` requests `gap` minutes apart from `t`; returns how many were refused.
static int burst(DeadPairFilter& f, const Packet& p, uint16_t& t, int n, uint16_t gap) {
  int refused = 0;
  for (int i = 0; i < n; i++, t += gap) {
    refused += f.checkRequest(&p, mins(t), SELF) ? 1 : 0;
  }
  return refused;
}

TEST(DeadPair, PairDiesAfterEightRequestsOverTwoHoursAndProbesHourly) {
  DeadPairFilter f;
  EXPECT_FALSE(f.isEnabled());
  f.setEnabled(true);
  Packet p = req(0x80, 0xB1);
  uint16_t t = 0;
  EXPECT_EQ(burst(f, p, t, 8, 5), 0);
  EXPECT_EQ(f.numDead(), 0);
  // Still unanswered at 2 h: dead. The last forward was 85 min ago, so this
  // request passes as the hour's probe and the hold starts from it.
  EXPECT_FALSE(f.checkRequest(&p, mins(120), SELF));
  EXPECT_EQ(f.numDead(), 1);
  EXPECT_EQ(f.probes(), 1);
  EXPECT_TRUE(f.checkRequest(&p, mins(150), SELF));
  EXPECT_TRUE(f.checkRequest(&p, mins(179), SELF));
  EXPECT_FALSE(f.checkRequest(&p, mins(180), SELF));
  EXPECT_EQ(f.probes(), 2);
  EXPECT_TRUE(f.checkRequest(&p, mins(181), SELF));
  EXPECT_EQ(f.refusedReq(), 3u);
  EXPECT_EQ(f.refusedAnon(), 0u);

  // Seven unanswered over many hours is not enough.
  DeadPairFilter g;
  g.setEnabled(true);
  Packet q = req(0x15, 0xB1);
  t = 0;
  EXPECT_EQ(burst(g, q, t, 7, 60), 0);
  EXPECT_EQ(g.numDead(), 0);
}

TEST(DeadPair, OffDoesNotLearnOrRefuse) {
  DeadPairFilter f;
  Packet p = req(0x80, 0xB1);
  uint16_t t = 0;
  EXPECT_FALSE(f.checkRequest(&p, mins(t), SELF));
  for (int i = 0; i < 20; i++) {
    EXPECT_FALSE(f.checkRequest(&p, mins(t), SELF));
    t += 15;
  }
  EXPECT_EQ(f.numUsed(), 0);
  EXPECT_EQ(f.numDead(), 0);
  EXPECT_EQ(f.refusedReq(), 0u);
  // Switching on starts with an empty table, so the first request is tracked
  // and forwarded, not refused from hidden learning while off.
  f.setEnabled(true);
  EXPECT_FALSE(f.checkRequest(&p, mins(t), SELF));
  EXPECT_EQ(f.numUsed(), 1);
  f.setEnabled(false);
  EXPECT_FALSE(f.checkRequest(&p, mins(t + 15), SELF));
  f.reset();
  EXPECT_EQ(f.numUsed(), 0);
  EXPECT_EQ(f.refusedReq(), 0u);
}

TEST(DeadPair, AnyReplyFromTargetToRequesterRevivesPair) {
  Packet p = req(0x80, 0xB1);
  const uint8_t types[] = { PAYLOAD_TYPE_RESPONSE, PAYLOAD_TYPE_PATH, PAYLOAD_TYPE_TXT_MSG };
  uint16_t t = 0;
  for (uint8_t ty : types) {
    DeadPairFilter f;
    f.setEnabled(true);
    t = 0;
    burst(f, p, t, 10, 15);
    ASSERT_EQ(f.numDead(), 1);
    // Wrong direction and ACKs do not revive.
    Packet other = reply(ty, 0x80, 0xB1);
    f.noteReply(&other, mins(t));
    EXPECT_EQ(f.numDead(), 1);
    Packet ack = reply(PAYLOAD_TYPE_ACK, 0xB1, 0x80);
    f.noteReply(&ack, mins(t));
    EXPECT_EQ(f.numDead(), 1);
    Packet r = reply(ty, 0xB1, 0x80,
                     ty == PAYLOAD_TYPE_PATH ? ROUTE_TYPE_FLOOD : ROUTE_TYPE_DIRECT);
    f.noteReply(&r, mins(t));
    EXPECT_EQ(f.numDead(), 0);
    EXPECT_FALSE(f.checkRequest(&p, mins(t), SELF));
  }

  // ANON_REQ is keyed by the 4-byte sender key prefix and target byte.
  DeadPairFilter g;
  g.setEnabled(true);
  Packet a1 = anon(0xAF, 0x3E2FC4FF);
  Packet a2 = anon(0xAF, 0x3E000001);
  t = 0;
  burst(g, a1, t, 10, 15);
  ASSERT_EQ(g.numDead(), 1);
  EXPECT_FALSE(g.checkRequest(&a2, mins(t), SELF));   // different key prefix: own pair
  EXPECT_EQ(g.numUsed(), 2);
  EXPECT_TRUE(g.checkRequest(&a1, mins(t), SELF));
  EXPECT_GE(g.refusedAnon(), 1u);
  Packet r = reply(PAYLOAD_TYPE_RESPONSE, 0x3E, 0xAF);
  g.noteReply(&r, mins(t));
  EXPECT_EQ(g.numDead(), 0);
}

TEST(DeadPair, OnlyFloodReqAndAnonReqToOthersAreTracked) {
  DeadPairFilter f;
  f.setEnabled(true);
  uint16_t t = 0;
  Packet mine = req(SELF, 0xB1);
  Packet direct = req(0x80, 0xB1, ROUTE_TYPE_DIRECT);
  Packet txt = reply(PAYLOAD_TYPE_TXT_MSG, 0x80, 0xB1, ROUTE_TYPE_FLOOD);
  Packet grp = req(0x80, 0xB1);
  grp.header = ROUTE_TYPE_FLOOD | (PAYLOAD_TYPE_GRP_TXT << PH_TYPE_SHIFT);
  Packet shortanon = anon(0x80, 1);
  shortanon.payload_len = PUB_KEY_SIZE;
  Packet shortreq = req(0x80, 0xB1);
  shortreq.payload_len = 1;
  for (const Packet* p : { &mine, &direct, &txt, &grp, &shortanon, &shortreq }) {
    uint16_t u = t;
    for (int i = 0; i < 20; i++, u += 15) EXPECT_FALSE(f.checkRequest(p, mins(u), SELF));
  }
  EXPECT_EQ(f.numUsed(), 0);
  EXPECT_EQ(f.numDead(), 0);
  Packet tr = req(0x80, 0xB1, ROUTE_TYPE_TRANSPORT_FLOOD);
  burst(f, tr, t, 1, 1);
  EXPECT_EQ(f.numUsed(), 1);
  EXPECT_EQ(f.slot(0).dst, 0x80);
}

TEST(DeadPair, EvictionKeepsBusyAndRecentlyDeadPairs) {
  DeadPairFilter f;
  f.setEnabled(true);
  uint16_t t = 0;
  Packet dead = req(0x80, 0xB1);
  burst(f, dead, t, 10, 15);   // dead, last heard at 135
  Packet busy = req(0x67, 0x22);
  uint16_t u = t;
  for (int i = 0; i < 20; i++) {
    f.checkRequest(&busy, mins(u), SELF);
    Packet r = reply(PAYLOAD_TYPE_RESPONSE, 0x22, 0x67);
    f.noteReply(&r, mins(u));
  }
  for (int i = 0; i < 400; i++) {
    Packet p = req((uint8_t)(i & 0xFF), (uint8_t)(0x10 + (i >> 8)));
    f.checkRequest(&p, mins((uint16_t)(t + 1)), SELF);
  }
  EXPECT_EQ(f.numUsed(), DeadPairFilter::SLOTS);
  EXPECT_EQ(f.numDead(), 1);
  bool busy_kept = false;
  for (int i = 0; i < DeadPairFilter::SLOTS; i++) {
    const DeadPairFilter::Slot& s = f.slot(i);
    if (s.key[0] == 0x22 && s.dst == 0x67) busy_kept = true;
  }
  EXPECT_TRUE(busy_kept);

  // Against busier live pairs, a dead pair keeps its slot only while it was
  // heard within KEEP_DEAD_MIN (last heard at 135).
  for (uint16_t later : { (uint16_t)(135 + DeadPairFilter::KEEP_DEAD_MIN - 1),
                          (uint16_t)(135 + DeadPairFilter::KEEP_DEAD_MIN) }) {
    DeadPairFilter g;
    g.setEnabled(true);
    t = 0;
    burst(g, dead, t, 10, 15);
    for (int i = 0; i < DeadPairFilter::SLOTS - 1; i++) {
      Packet b = req(0x77, (uint8_t)i);
      Packet r = reply(PAYLOAD_TYPE_RESPONSE, (uint8_t)i, 0x77);
      for (int k = 0; k < 30; k++) {
        g.checkRequest(&b, mins(later), SELF);
        g.noteReply(&r, mins(later));
      }
    }
    EXPECT_EQ(g.numUsed(), DeadPairFilter::SLOTS);
    Packet n = req(0x99, 0x98);
    g.checkRequest(&n, mins(later), SELF);
    EXPECT_EQ(g.numDead(), later < 135 + DeadPairFilter::KEEP_DEAD_MIN ? 1 : 0);
  }
}

TEST(DeadPair, HourlyDecayTimeoutAndMinuteWrap) {
  DeadPairFilter f;
  f.setEnabled(true);
  Packet p = req(0x80, 0xB1);
  uint16_t t = 0xFF00;   // across the 16-bit minute wrap
  burst(f, p, t, 10, 15);
  ASSERT_EQ(f.numDead(), 1);
  uint16_t last = (uint16_t)(t - 15);
  uint8_t rate = f.slot(0).rate;
  // The next hourly tick decays the rate and the span latch is set.
  f.loop(mins(0xFF00 + 180));
  EXPECT_EQ(f.slot(0).rate, rate / 2);
  EXPECT_NE(f.slot(0).flags & DeadPairFilter::F_SPAN, 0);
  // Still present just before the timeout, gone at the first tick past it.
  f.loop(mins(last + DeadPairFilter::TIMEOUT_MIN));
  EXPECT_EQ(f.numUsed(), 1);
  f.loop(mins(last + DeadPairFilter::TIMEOUT_MIN + 60));
  EXPECT_EQ(f.numUsed(), 0);
  EXPECT_GE(f.timedOut(), 1u);

  // A reply keeps the pair alive past the timeout.
  DeadPairFilter g;
  g.setEnabled(true);
  t = 0;
  burst(g, p, t, 1, 1);
  Packet r = reply(PAYLOAD_TYPE_PATH, 0xB1, 0x80);
  g.noteReply(&r, mins(5000));
  g.loop(mins(DeadPairFilter::TIMEOUT_MIN + 10));
  EXPECT_EQ(g.numUsed(), 1);
}

TEST(DeadPair, ClearEmptiesTableAndCountersButKeepsEnabled) {
  DeadPairFilter f;
  f.setEnabled(true);
  Packet p = req(0x80, 0xB1);
  uint16_t t = 0;
  burst(f, p, t, 10, 15);
  EXPECT_GT(f.numUsed(), 0);
  EXPECT_GT(f.numDead(), 0);
  f.clear();
  EXPECT_EQ(f.numUsed(), 0);
  EXPECT_EQ(f.numDead(), 0);
  EXPECT_EQ(f.refusedReq() + f.refusedAnon() + f.probes() + f.timedOut(), 0u);
  EXPECT_TRUE(f.isEnabled());
}

TEST(DeadPair, ResetCountersKeepsLearnedPairs) {
  DeadPairFilter f;
  f.setEnabled(true);
  Packet p = req(0x80, 0xB1);
  uint16_t t = 0;
  burst(f, p, t, 10, 15);
  const int used = f.numUsed();
  const int dead = f.numDead();
  f.resetCounters();
  EXPECT_EQ(f.numUsed(), used);
  EXPECT_EQ(f.numDead(), dead);
  EXPECT_EQ(f.refusedReq() + f.refusedAnon() + f.probes() + f.timedOut(), 0u);
}

TEST(DeadPair, SweeperHeldAfterSixteenRequestsToEightTargets) {
  DeadPairFilter f;
  f.setEnabled(true);
  uint16_t t = 0;
  // 16 requests to 16 targets reach 150 min: the 17th, at 160, finds a sweeper.
  int refused = 0;
  for (int i = 0; i < 16; i++, t += 10) {
    Packet p = req((uint8_t)(0x01 + i), 0xBF);
    refused += f.checkRequest(&p, mins(t), SELF) ? 1 : 0;
  }
  EXPECT_EQ(refused, 0);
  EXPECT_EQ(f.numSweepers(), 1);
  EXPECT_EQ(f.numDead(), 0);

  for (int i = 0; i < 4; i++, t += 10) {
    Packet p = req((uint8_t)(0x11 + i), 0xBF);
    EXPECT_TRUE(f.checkRequest(&p, mins(t), SELF));
  }
  EXPECT_EQ(f.numSweepers(), 1);
  EXPECT_EQ(f.refusedSweep(), 4u);
  EXPECT_EQ(f.refusedReq(), 0u);
  EXPECT_EQ(f.refusedAnon(), 0u);

  // After the hourly hold, one request passes and re-arms the hold.
  t = 210;
  Packet hourly = req(0x30, 0xBF);
  EXPECT_FALSE(f.checkRequest(&hourly, mins(t), SELF));
  Packet next = req(0x31, 0xBF);
  t += 10;
  EXPECT_TRUE(f.checkRequest(&next, mins(t), SELF));

  // Another requester is not held.
  Packet other_sender = req(0x31, 0x22);
  EXPECT_FALSE(f.checkRequest(&other_sender, mins(t), SELF));

  // A message from a node it never asked leaves it a sweeper.
  Packet chat = reply(PAYLOAD_TYPE_TXT_MSG, 0xBF, 0x38, ROUTE_TYPE_FLOOD);
  f.noteReply(&chat, mins(t));
  EXPECT_EQ(f.numSweepers(), 1);

  // A reply from a target it asked clears it; it must sweep again to be held.
  Packet r = reply(PAYLOAD_TYPE_RESPONSE, 0xBF, 0x05);
  f.noteReply(&r, mins(t));
  EXPECT_EQ(f.numSweepers(), 0);
  Packet after_reply = req(0x40, 0xBF);
  EXPECT_FALSE(f.checkRequest(&after_reply, mins(t + 1), SELF));

  // Too few targets is the pair rule's business, not a sweep.
  DeadPairFilter g;
  g.setEnabled(true);
  t = 0;
  for (int i = 0; i < 30; i++, t += 10) {
    Packet p = req((uint8_t)(0x80 + i % 3), 0xB1);
    g.checkRequest(&p, mins(t), SELF);
  }
  EXPECT_EQ(g.numSweepers(), 0);
  EXPECT_EQ(g.refusedSweep(), 0u);
}

TEST(DeadPair, SweeperAnsweredTargetsPassAndSweepOutranksDeadPairProbe) {
  DeadPairFilter f;
  f.setEnabled(true);
  uint16_t t = 0;
  Packet good = req(0x60, 0xBF);
  f.checkRequest(&good, mins(t), SELF);
  Packet r = reply(PAYLOAD_TYPE_RESPONSE, 0xBF, 0x60);
  f.noteReply(&r, mins(++t));
  t = 10;
  for (int i = 0; i < 20; i++, t += 10) {
    Packet p = req((uint8_t)(0x01 + i), 0xBF);
    f.checkRequest(&p, mins(t), SELF);
  }
  EXPECT_EQ(f.numSweepers(), 1);
  for (int i = 0; i < 5; i++, t++) {
    EXPECT_FALSE(f.checkRequest(&good, mins(t), SELF));
  }
  Packet other = req(0x61, 0xBF);
  EXPECT_TRUE(f.checkRequest(&other, mins(t), SELF));

  // A dead pair of the sweeper: its hourly probe is due, but the requester's
  // hold wins.
  DeadPairFilter g;
  g.setEnabled(true);
  t = 0;
  Packet dead = req(0x80, 0xBF);
  burst(g, dead, t, 8, 15);
  for (int i = 0; i < 10; i++, t += 5) {
    Packet p = req((uint8_t)(0x01 + i), 0xBF);
    g.checkRequest(&p, mins(t), SELF);
  }
  EXPECT_EQ(g.numSweepers(), 1);
  uint32_t held = g.refusedSweep();
  uint16_t at = (uint16_t)(105 + DeadPairFilter::HOLD_MIN + 5);
  EXPECT_TRUE(g.checkRequest(&dead, mins(at), SELF));
  EXPECT_EQ(g.numDead(), 1);
  EXPECT_EQ(g.probes(), 0u);
  EXPECT_EQ(g.refusedSweep(), held + 1);
  EXPECT_EQ(g.refusedReq(), 0u);
}

TEST(DeadPair, SweeperTableKeepsBusyRequestersAndExpiresIdleOnes) {
  DeadPairFilter f;
  f.setEnabled(true);
  uint16_t t = 0;
  for (int i = 0; i < 20; i++, t += 10) {
    Packet p = req((uint8_t)(0x01 + i), 0xBF);
    f.checkRequest(&p, mins(t), SELF);
  }
  EXPECT_EQ(f.numSweepers(), 1);

  for (int i = 0; i < 40; i++) {
    Packet p = req(0x01, (uint8_t)(0x10 + i));
    f.checkRequest(&p, mins(t), SELF);
  }
  EXPECT_EQ(f.numSweepers(), 1);

  Packet a = anon(0x20, 0x5FAA2D0B);
  for (int i = 0; i < 20; i++, t += 10) {
    a.payload[0] = (uint8_t)(0x20 + i);
    f.checkRequest(&a, mins(t), SELF);
  }
  EXPECT_EQ(f.numSweepers(), 2);

  // bf was last heard at 190, 5faa2d0b at 390. Unheard for a day: forgotten
  // at the hourly tick.
  uint16_t day = (uint16_t)(390 + DeadPairFilter::RQ_IDLE_MIN - 1);
  f.loop(mins(day));
  EXPECT_EQ(f.numSweepers(), 1);
  // The next hourly tick is at 1860: 5faa2d0b's 1440-minute idle timeout lands there.
  f.loop(mins((uint16_t)(day + 60)));
  EXPECT_EQ(f.numSweepers(), 0);

  // clear and stats reset cover the requester table and sweeper counter.
  DeadPairFilter g;
  g.setEnabled(true);
  t = 0;
  for (int i = 0; i < 20; i++, t += 10) {
    Packet p = req((uint8_t)(0x01 + i), 0xBF);
    g.checkRequest(&p, mins(t), SELF);
  }
  Packet held = req(0x40, 0xBF);
  EXPECT_TRUE(g.checkRequest(&held, mins(t), SELF));
  EXPECT_GT(g.refusedSweep(), 0u);
  g.resetCounters();
  EXPECT_EQ(g.refusedSweep(), 0u);
  EXPECT_EQ(g.numSweepers(), 1);
  g.clear();
  EXPECT_EQ(g.numSweepers(), 0);
  Packet fresh = req(0x40, 0xBF);
  EXPECT_FALSE(g.checkRequest(&fresh, mins(t), SELF));
}

int main(int argc, char **argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
