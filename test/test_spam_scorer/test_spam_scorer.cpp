// Parity and behaviour tests for SpamScorer. vectors.h is real traffic replayed
// through ml/spamref.py: the C++ must reproduce its features and scores, or the
// model on the device is not the model that was evaluated.
#include <gtest/gtest.h>
#include <string.h>
#include "SpamScorer.h"
#include "vectors.h"

TEST(SpamScorer, HashMatchesReference) {
  // fixed points shared with spamref.py
  EXPECT_EQ(SpamScorer::fnv1a16((const uint8_t*)"test", 4), 0xde35);
  // case, digits and punctuation fold together
  EXPECT_EQ(SpamScorer::bodyHash("Hello, World 42!", 16), SpamScorer::bodyHash("hello world 17", 14));
}

TEST(SpamScorer, FeaturesAndScoresMatchReference) {
  SpamScorer s;
  int score_mismatch = 0;
  const size_t n = sizeof(SPAM_VECS) / sizeof(SPAM_VECS[0]);
  for (size_t i = 0; i < n; i++) {
    const SpamVec& v = SPAM_VECS[i];
    SpamScorer probe = s;   // features from a copy, then score on the real state
    float f[SPAM_NUM_FEATURES];
    probe.observe(v.t, v.fh, v.ch, v.hops, v.plen, v.s, v.sl, v.x, v.xl, f);
    for (int k = 0; k < SPAM_NUM_FEATURES; k++) {
      ASSERT_NEAR(f[k], v.f[k], 1e-3f * (1.0f + fabsf(v.f[k]))) << "vector " << i << " feature " << k;
    }
    const uint8_t got = s.score(v.t, v.fh, v.ch, v.hops, v.plen, v.s, v.sl, v.x, v.xl);
    // float summation order can move a score that sits on a .5 boundary by one
    EXPECT_LE(abs((int)got - (int)v.score), 1) << "vector " << i;
    if (got != v.score) score_mismatch++;
  }
  EXPECT_LE(score_mismatch, (int)(n / 100) + 1);
}

TEST(SpamScorer, RotatingNameBurstScoresHigh) {
  SpamScorer s;
  // a quiet hub with regulars, then one hub injecting a new random name every 20 s
  uint32_t t = 1000000;
  const char* regulars[] = { "Alice", "Bob M0ABC", "Carol T114" };
  for (int i = 0; i < 30; i++, t += 240) {
    const char* n = regulars[i % 3];
    s.score(t, 0x29, 0x11, 3, 60, n, strlen(n), "Morning all", 11);
  }
  uint8_t last = 0;
  for (int i = 0; i < 20; i++, t += 20) {
    char name[9];
    for (int c = 0; c < 8; c++) name[c] = (char)("ABCDEFGHJKLMNPQRSTUVWXYZ0123456789%*<>(+=$"[(i * 7 + c * 13) % 42]);
    name[8] = 0;
    const char* msg = "Join the new mesh at example dot invalid now.";
    last = s.score(t, 0x0f, 0x11, 4, 80, name, 8, msg, strlen(msg));
  }
  EXPECT_GE(last, 90) << "burst score";
}

TEST(SpamScorer, OrdinaryChatScoresLow) {
  // Five regulars on stable names chatting for five hours: each line differs,
  // as real conversation does, and every name also sends repeated radio tests
  // ("test"), which policy counts as normal. Same lines reposted over and over
  // would be repost behaviour, which is what the model is meant to score up.
  SpamScorer s;
  uint32_t t = 2000000;
  const char* names[] = { "Alice", "Bob M0ABC", "Carol T114", "Dave", "Eve 2E0XYZ" };
  const char* openers[] = { "anyone hear me from", "good signal today near", "just put a new antenna up in",
                            "evening all from", "heading out to", "repeater looks busy around",
                            "rain stopped in", "lost the link to" };
  const char* places[] = { "Leeds", "York", "Hull", "Wakefield", "Harrogate", "Selby", "Goole",
                           "Pontefract", "Otley", "Ilkley", "Keighley" };
  uint8_t worst = 0;
  char msg[96];
  for (int i = 0; i < 200; i++, t += 90) {
    const char* n = names[(i * 3) % 5];
    if (i % 6 == 0) snprintf(msg, sizeof(msg), "test");
    else snprintf(msg, sizeof(msg), "%s %s %d", openers[(i * 5) % 8], places[(i * 7) % 11], i);
    uint8_t sc = s.score(t, (uint8_t)(0x20 + i % 4), 0x11, 5, 50, n, strlen(n), msg, strlen(msg));
    if (i > 20 && sc > worst) worst = sc;   // after names have been seen once
  }
  EXPECT_LT(worst, 50);
}

TEST(SpamScorer, ModesGateDropping) {
  SpamScorer s;
  s.setThreshold(80);
  EXPECT_FALSE(s.flags(95));
  s.setMode(SPAM_MODE_SHADOW);
  EXPECT_TRUE(s.flags(95));
  EXPECT_FALSE(s.shouldDrop(95));
  s.setMode(SPAM_MODE_DROP);
  EXPECT_TRUE(s.shouldDrop(95));
  EXPECT_FALSE(s.shouldDrop(79));
  s.setMode(7);   // invalid falls back to off, never to drop
  EXPECT_EQ(s.getMode(), SPAM_MODE_OFF);
}

static float nmNew(SpamScorer& s, uint32_t t, const char* name) {
  float x[SPAM_NUM_FEATURES];
  s.observe(t, 0x21, 0x11, 3, 51, name, strlen(name), "morning all", 11, x);
  return x[10];   // nm_new
}

static void moveNames(const SpamScorer& from, uint32_t t_from, SpamScorer& to, uint32_t t_to) {
  uint8_t hdr[SPAM_NAMES_HDR];
  from.namesHeader(t_from, hdr);
  memcpy(to.namesBuffer(), from.namesData(), SPAM_NAMES_BYTES);
  EXPECT_TRUE(to.namesRestored(t_to, hdr));
}

TEST(SpamScorer, BurstNamesAreNotLearned) {
  // Names first seen while other new names pour through the same hub stay
  // "new" when they come round again: campaigns reuse their throwaway names.
  SpamScorer s;
  const char* pool[] = { "Q7%X2=KD", "M3<PZ8*A", "R9$TV4+C" };
  for (int i = 0; i < 6; i++) nmNew(s, 1000 + i * 30, pool[i % 3]);
  EXPECT_EQ(nmNew(s, 1300, pool[1]), 1.0f);
  EXPECT_EQ(nmNew(s, 1330, pool[2]), 1.0f);
}

TEST(SpamScorer, RegularsPostingOftenAreLearned) {
  // A newcomer's own earlier posts never count against learning them.
  SpamScorer s;
  nmNew(s, 1000, "Carol T114");
  EXPECT_EQ(nmNew(s, 1100, "Carol T114"), 0.0f);
}

TEST(SpamScorer, MissingNameIsNeverFamiliar) {
  SpamScorer s;
  nmNew(s, 1000, "");
  EXPECT_EQ(nmNew(s, 5000, ""), 1.0f);
}

TEST(SpamScorer, RestoredNamesKeepRegularsKnown) {
  SpamScorer before;
  nmNew(before, 1000, "Alice");
  nmNew(before, 4700, "Bob M0ABC");   // over an hour later: one newcomer at a time is learned
  SpamScorer rebooted, cold;
  moveNames(before, 5000, rebooted, 10);   // a reboot: uptime starts again
  EXPECT_TRUE(rebooted.namesLoaded());
  EXPECT_EQ(nmNew(rebooted, 20, "Alice"), 0.0f);
  EXPECT_EQ(nmNew(rebooted, 30, "Bob M0ABC"), 0.0f);
  EXPECT_EQ(nmNew(rebooted, 40, "X7%Q2*ZP"), 1.0f);   // still spots a new name
  EXPECT_EQ(nmNew(cold, 20, "Alice"), 1.0f);          // what a cold reboot did
}

TEST(SpamScorer, RestoreKeepsBloomRotationSchedule) {
  SpamScorer before, after;
  nmNew(before, 100, "Alice");                          // rotation due at 100 + 7 d
  moveNames(before, 100 + 6 * 86400, after, 50);        // saved a day before rotation
  nmNew(after, 50 + 86400 + 60, "Carol");               // past the rotation point
  nmNew(after, 50 + 8 * 86400 + 60, "Dave");            // and a second rotation
  EXPECT_EQ(nmNew(after, 50 + 8 * 86400 + 120, "Alice"), 1.0f);   // Alice aged out on schedule
}

TEST(SpamScorer, BadNamesHeaderIsRejected) {
  SpamScorer s;
  memset(s.namesBuffer(), 0xFF, SPAM_NAMES_BYTES);
  uint8_t hdr[SPAM_NAMES_HDR] = { 9, 0, 0, 0, 0, 0 };   // unknown version
  EXPECT_FALSE(s.namesRestored(10, hdr));
  EXPECT_FALSE(s.namesLoaded());
  EXPECT_EQ(nmNew(s, 20, "Alice"), 1.0f);               // the junk was cleared, not trusted
}

TEST(SpamScorer, ColdStartWarmsUpBeforeDropping) {
  SpamScorer s;
  s.setMode(SPAM_MODE_DROP);
  s.setThreshold(0);   // every score counts, so only the warm-up decides
  EXPECT_EQ(s.warmRemaining(0), SPAM_WARMUP_S);
  uint8_t sc = s.score(100, 0x21, 0x11, 3, 51, "Alice", 5, "hello", 5);
  EXPECT_TRUE(s.isWarming());
  EXPECT_TRUE(s.flags(sc));          // still counted
  EXPECT_FALSE(s.shouldDrop(sc));    // but not dropped
  sc = s.score(100 + SPAM_WARMUP_S, 0x21, 0x11, 3, 51, "Alice", 5, "hello", 5);
  EXPECT_FALSE(s.isWarming());
  EXPECT_TRUE(s.shouldDrop(sc));
}

TEST(SpamScorer, RestoredNamesSkipWarmUp) {
  SpamScorer before, after;
  nmNew(before, 1000, "Alice");
  moveNames(before, 1000, after, 5);
  after.setMode(SPAM_MODE_DROP);
  after.setThreshold(0);
  uint8_t sc = after.score(10, 0x21, 0x11, 3, 51, "Alice", 5, "hello", 5);
  EXPECT_FALSE(after.isWarming());
  EXPECT_TRUE(after.shouldDrop(sc));
}

TEST(SpamScorer, StateFitsBudget) {
  // ring (4 KB) + new bits + two 4 KB Bloom generations, plus a few scalars
  EXPECT_LE(sizeof(SpamScorer), 12800u);
}

int main(int argc, char **argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
