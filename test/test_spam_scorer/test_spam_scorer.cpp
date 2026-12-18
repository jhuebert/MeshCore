// test_spam_scorer.cpp: native tests for SpamScorer (SpamGuard-lite).
// The parity vectors are generated from the Python reference used to tune
// thresholds and fixed-point weights.

#include <gtest/gtest.h>

#include <stdio.h>
#include <string.h>

#include "SpamScorer.h"
#include "vectors.h"

namespace {

void warmUp(SpamScorer& s, uint32_t t0) {
  for (int i = 0; i < 130; i++) {
    char name[16];
    snprintf(name, sizeof(name), "Warm%03d", i);
    s.evaluate(t0 + (uint32_t)i * 10, (uint8_t)(1 + (i % 40)), 0x7A,
               name, strlen(name), "Hi", 2);
  }
}

}  // namespace

TEST(SpamScorer, StateFitsBudget) {
  EXPECT_LE(SpamScorer::stateSize(), (size_t)4096);
  EXPECT_GT(SpamScorer::stateSize(), (size_t)1024);
}

TEST(SpamScorer, DefaultsAndConfig) {
  SpamScorer s;
  EXPECT_EQ(s.getMode(), SpamScorer::MODE_OFF);
  EXPECT_EQ(s.getThreshold(), 80);
  EXPECT_EQ(s.getScored(), 0u);
  EXPECT_EQ(s.getFlagged(), 0u);
  EXPECT_EQ(s.getDropped(), 0u);
  EXPECT_TRUE(s.isWarming());
  EXPECT_EQ(s.warmRemainingSeconds(1000), 6u * 3600u);

  s.setMode(SpamScorer::MODE_SHADOW);
  EXPECT_EQ(s.getMode(), SpamScorer::MODE_SHADOW);
  s.setMode(99);
  EXPECT_EQ(s.getMode(), SpamScorer::MODE_OFF);
  s.setMode(SpamScorer::MODE_DROP);
  s.setThreshold(0);
  EXPECT_EQ(s.getThreshold(), 1);
  s.setThreshold(255);
  EXPECT_EQ(s.getThreshold(), 100);
  s.setThreshold(70);
  EXPECT_EQ(s.getThreshold(), 70);
}

TEST(SpamScorer, MatchesPythonVectors) {
  SpamScorer s;
  s.setMode(SpamScorer::MODE_SHADOW);
  size_t flagged = 0;
  for (size_t i = 0; i < sizeof(SPAM_VECS) / sizeof(SPAM_VECS[0]); i++) {
    const SpamVec& v = SPAM_VECS[i];
    uint8_t score = s.evaluate(v.t, v.fh, v.ch, v.sender, strlen(v.sender),
                               v.text, strlen(v.text));
    EXPECT_EQ(score, v.score) << "vector " << i << " sender=" << v.sender
                              << " text=" << v.text;
    if (score >= s.getThreshold()) flagged++;
  }
  EXPECT_EQ(s.getScored(), (uint32_t)(sizeof(SPAM_VECS) / sizeof(SPAM_VECS[0])));
  EXPECT_EQ(s.getFlagged(), (uint32_t)flagged);
  EXPECT_EQ(s.getDropped(), 0u);   // shadow mode never drops
}

TEST(SpamScorer, WarmupSuppressesDropsUntilNamesLearned) {
  SpamScorer s;
  s.setMode(SpamScorer::MODE_DROP);
  const char* line = "Free solar panel quote today visit example.com now";
  // A campaign during warm-up still scores and counts flags, but never drops.
  const char* names[3] = { "Xy7k2m9q", "Qz9Xr2Lm", "p3Vn8Kt4" };
  for (int i = 0; i < 3; i++) {
    uint8_t score = s.evaluate(1000u + (uint32_t)i * 30u, (uint8_t)(10 + i), 0x7A,
                               names[i], strlen(names[i]), line, strlen(line));
    if (i == 2) {
      EXPECT_EQ(score, 100);
      EXPECT_TRUE(s.isWarming());
      EXPECT_FALSE(s.shouldDrop(score));
    }
  }
  EXPECT_EQ(s.getDropped(), 0u);

  // Reach 128 learned names. Once warm-up completes drops are allowed.
  warmUp(s, 5000u);
  EXPECT_FALSE(s.isWarming());
  uint8_t score = s.evaluate(9000u, 20, 0x7A, "NewName", 7, line, strlen(line));
  EXPECT_EQ(score, 100);
  EXPECT_TRUE(s.shouldDrop(score));
  s.noteDropped();
  EXPECT_EQ(s.getDropped(), 1u);
}

TEST(SpamScorer, DenseRepeatFloorsFiveCopiesInFifteenMinutes) {
  SpamScorer s;
  s.setMode(SpamScorer::MODE_DROP);
  warmUp(s, 1000u);
  const char* line = "Roads are icy near the old bridge, take care everyone";
  uint8_t score = 0;
  for (int i = 0; i < 5; i++) {
    score = s.evaluate(9000u + (uint32_t)i * 200u, 55, 0x7A, "Xy7k2m9q", 8, line, strlen(line));
    if (i < 4) EXPECT_LT(score, 100) << "copy " << i;
  }
  EXPECT_EQ(score, 100);
  EXPECT_TRUE(s.shouldDrop(score));
}

TEST(SpamScorer, HubRandomNamesFloorAtTwoNewRandomNames) {
  SpamScorer s;
  s.setMode(SpamScorer::MODE_DROP);
  warmUp(s, 1000u);
  const char* text1 = "solar battery claim your prize at example.org right now";
  const char* text2 = "gadget antenna claim now at https://spam.example/deal";
  uint8_t first = s.evaluate(9000u, 60, 0x7A, "Xy7k2m9q", 8, text1, strlen(text1));
  uint8_t second = s.evaluate(9030u, 60, 0x7A, "Qz9Xr2Lm", 8, text2, strlen(text2));
  EXPECT_LT(first, 100);
  EXPECT_EQ(second, 100);
}

TEST(SpamScorer, ShadowNeverDrops) {
  SpamScorer s;
  s.setMode(SpamScorer::MODE_SHADOW);
  warmUp(s, 1000u);
  const char* line = "Repeat the same line over and over again";
  uint8_t score = 0;
  for (int i = 0; i < 12; i++) {
    score = s.evaluate(9000u + (uint32_t)i * 15u, 30, 0x7B, "Xy7k2m9q", 8,
                       line, strlen(line));
  }
  EXPECT_EQ(score, 100);
  EXPECT_FALSE(s.shouldDrop(score));
  EXPECT_EQ(s.getDropped(), 0u);
}

TEST(SpamScorer, CountersResetAndStateReset) {
  SpamScorer s;
  s.setMode(SpamScorer::MODE_SHADOW);
  s.setThreshold(90);
  warmUp(s, 1000u);
  s.resetCounters();
  EXPECT_EQ(s.getScored(), 0u);
  EXPECT_EQ(s.getFlagged(), 0u);
  s.evaluate(9000u, 1, 0x7A, "User001", 7, "Good morning mesh", 17);
  EXPECT_GT(s.getScored(), 0u);

  s.resetAll();
  EXPECT_EQ(s.getMode(), SpamScorer::MODE_OFF);
  EXPECT_EQ(s.getThreshold(), 80);
  EXPECT_EQ(s.getScored(), 0u);
  EXPECT_TRUE(s.isWarming());
}

int main(int argc, char **argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
