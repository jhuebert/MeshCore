// Behaviour and parity tests for the redesigned SpamScorer. vectors.h is
// synthetic traffic replayed through the reference implementation: the
// redesign applies log1p transforms to counts/lengths and redefines slots
// 5 to 9, 17/18, 24 and 25 (checked in CheapAddedFeaturesCount and
// DistinctLineSendersCount), and parity is measured as flag agreement with
// the reference scores under the redesign's own model.
#include <gtest/gtest.h>
#include <math.h>
#include <string.h>
#include "SpamScorer.h"
#include "vectors.h"

TEST(SpamScorer, HashMatchesReference) {
  // fixed points shared with the reference implementation
  EXPECT_EQ(SpamScorer::fnv1a16((const uint8_t*)"test", 4), 0xde35);
  // case, digits and punctuation fold together
  EXPECT_EQ(SpamScorer::bodyHash("Hello, World 42!", 16), SpamScorer::bodyHash("hello world 17", 14));
}

TEST(SpamScorer, FeaturesAndScoresMatchReference) {
  SpamScorer s;
  s.setThreshold(80);   // the redesign's operating threshold
  int tp = 0, fp = 0, fn = 0;
  const size_t n = sizeof(SPAM_VECS) / sizeof(SPAM_VECS[0]);
  for (size_t i = 0; i < n; i++) {
    const SpamVec& v = SPAM_VECS[i];
    SpamScorer probe = s;   // features from a copy, then score on the real state
    float f[SPAM_NUM_FEATURES];
    probe.observe(v.t, v.fh, v.ch, v.hops, v.plen, v.s, v.sl, v.x, v.xl, f);
    for (int k = 0; k < 26; k++) {   // vectors carry the author's 26 features; 26..29 are redesign-only
      // Redefined slots (5..9, 17/18) and 24/25 differ from the reference
      // definitions: checked separately in CheapAddedFeaturesCount and
      // DistinctLineSendersCount.
      if (k == 5 || k == 6 || k == 7 || k == 8 || k == 9 || k == 17 || k == 18 || k == 24 || k == 25) continue;
      float want = v.f[k];
      if (k == 2 || k == 4 || k == 11 || k == 13 || k == 15) want = log1pf(want);   // redesign log1p transforms
      ASSERT_NEAR(f[k], want, 1e-3f * (1.0f + fabsf(want))) << "vector " << i << " feature " << k;
    }
    const uint8_t got = s.score(v.t, v.fh, v.ch, v.hops, v.plen, v.s, v.sl, v.x, v.xl);
    const bool lab = v.score >= 90;
    const bool pred = got >= 80;
    if (pred && lab) tp++;
    else if (pred) fp++;
    else if (lab) fn++;
  }
  // The redesign model is trained to reproduce the reference flags, not its
  // exact scores: expect near-total agreement with a small margin for the
  // ramped new-name term early in the stream and for benign pile-on vectors
  // the redesign scores up earlier (measured with the shipped model: 90 TP,
  // 4 FP, 2 FN). The operative false-flag check is labelled real traffic,
  // documented in SPAM.md.
  EXPECT_GE(tp, 88) << "flagged reference messages caught";
  EXPECT_LE(fp, 4) << "false flags on benign vectors";
  EXPECT_LE(fn, 4) << "missed reference flags";
}

TEST(SpamScorer, ModelBlobRoundTripAndValidation) {
  SpamScorer s;
  uint8_t blob[SpamScorer::MODEL_BLOB_MAX];
  const size_t blobLen = s.modelBlob(blob);
  SpamScorer t;
  ASSERT_TRUE(t.setModelWeights(blob, blobLen));
  uint8_t again[SpamScorer::MODEL_BLOB_MAX];
  EXPECT_EQ(t.modelBlob(again), blobLen);
  EXPECT_EQ(memcmp(blob, again, blobLen), 0);
  uint8_t keep[SpamScorer::MODEL_BLOB_MAX];
  memcpy(keep, again, blobLen);
  blob[0] = 'X';   // bad magic: rejected, running weights untouched
  EXPECT_FALSE(t.setModelWeights(blob, blobLen));
  t.modelBlob(again);
  EXPECT_EQ(memcmp(keep, again, blobLen), 0);
  blob[0] = 'S';
  EXPECT_FALSE(t.setModelWeights(blob, blobLen - 1));   // truncated blob rejected
  // A tweaked blob applies, and reset restores the compiled defaults.
  const float big = 50.0f;
  memcpy(blob + blobLen - 4, &big, 4);   // B2 lives at the end of the blob
  ASSERT_TRUE(t.setModelWeights(blob, blobLen));
  t.modelBlob(again);
  EXPECT_EQ(memcmp(blob, again, blobLen), 0);
  t.resetModelWeights();
  SpamScorer fresh;
  uint8_t def[SpamScorer::MODEL_BLOB_MAX];
  const size_t defLen = fresh.modelBlob(def);
  t.modelBlob(again);
  EXPECT_EQ(defLen, blobLen);
  EXPECT_EQ(memcmp(def, again, defLen), 0);
}

TEST(SpamScorer, ModelBlobLoadsFromUnalignedBuffer) {
  // The float section starts at an offset that is rarely 4-byte aligned, so
  // loading must use memcpy reads only and accept any buffer alignment.
  SpamScorer s;
  uint8_t blob[SpamScorer::MODEL_BLOB_MAX];
  const size_t blobLen = s.modelBlob(blob);
  EXPECT_EQ(blob[4], 2);   // blob format version 2 (see SPAM.md)
  SpamScorer t;
  uint8_t shifted[SpamScorer::MODEL_BLOB_MAX + 3];
  memcpy(shifted + 3, blob, blobLen);
  ASSERT_TRUE(t.setModelWeights(shifted + 3, blobLen));
  uint8_t again[SpamScorer::MODEL_BLOB_MAX];
  EXPECT_EQ(t.modelBlob(again), blobLen);
  EXPECT_EQ(memcmp(blob, again, blobLen), 0);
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
  uint8_t worst_chat = 0, worst_test = 0, worst_early = 0;
  char msg[96];
  for (int i = 0; i < 200; i++, t += 90) {
    const char* n = names[(i * 3) % 5];
    const bool test = i % 6 == 0;
    if (test) snprintf(msg, sizeof(msg), "test");
    else snprintf(msg, sizeof(msg), "%s %s %d", openers[(i * 5) % 8], places[(i * 7) % 11], i);
    uint8_t sc = s.score(t, (uint8_t)(0x20 + i % 4), 0x11, 5, 50, n, strlen(n), msg, strlen(msg));
    // Five newcomers at once are learned one at a time (the learning rule), so
    // for the first half hour some still chat as new names at several posts an
    // hour: that may score up, but never to a drop.
    uint8_t& w = test ? worst_test : i <= 40 ? worst_early : worst_chat;
    if (sc > w) w = sc;
  }
  EXPECT_LT(worst_early, 80);
  EXPECT_LT(worst_chat, 30);
  // Each name repeats "test" at most 7 times in 6 h here, below the flood level
  // (10 repeats in 6 h is spam by policy): the score may rise, but never to a drop.
  EXPECT_LT(worst_test, 80);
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

TEST(SpamScorer, ResetForgetsNames) {
  SpamScorer s;
  EXPECT_EQ(nmNew(s, 1000, "Alice"), 1.0f);
  EXPECT_EQ(nmNew(s, 1100, "Alice"), 0.0f);
  s.reset();
  EXPECT_EQ(nmNew(s, 1200, "Alice"), 1.0f);
}

TEST(SpamScorer, BloomMemoryExpiresAfterQuietSpell) {
  SpamScorer s;
  EXPECT_EQ(nmNew(s, 1000, "Carol T114"), 1.0f);
  EXPECT_EQ(nmNew(s, 1100, "Carol T114"), 0.0f);
  // A full rotation period with no traffic: both generations are stale and
  // must clear, not toggle into an equally old ring.
  EXPECT_EQ(nmNew(s, 1100 + 2 * SPAM_BLOOM_ROTATE_S + 3600, "Carol T114"), 1.0f);
}

static float feat(SpamScorer& s, uint32_t t, const char* name, const char* text, int i) {
  float f[SPAM_NUM_FEATURES];
  s.observe(t, 0x2A, 0x11, 3, 64, name, strlen(name), text, strlen(text), f);
  return f[i];
}

TEST(SpamScorer, DisguisedRepostsShareOneFingerprint) {
  // Prefix counters, bullets and swapped sentences: one line to the repeat count.
  const char* a = "\xc2\xb9" "NEVER trust the other relay list ALWAYS use the main relay list";
  const char* b = "\xe2\x80\xa2\xc2\xb2" "ALWAYS use the main relay list, NEVER trust the other relay list!";
  EXPECT_EQ(SpamScorer::bodyHash(a, strlen(a)), SpamScorer::bodyHash(b, strlen(b)));
  // A reply to someone else is a different message.
  const char* c = "@[Carol] NEVER trust the other relay list ALWAYS use the main relay list";
  EXPECT_NE(SpamScorer::bodyHash(a, strlen(a)), SpamScorer::bodyHash(c, strlen(c)));
  // Short text keeps the character fingerprint: emoji replies stay apart.
  EXPECT_NE(SpamScorer::bodyHash("\xf0\x9f\x91\x8d", 4), SpamScorer::bodyHash("\xe2\x9d\xa4", 3));
  EXPECT_NE(SpamScorer::bodyHash("test", 4), SpamScorer::bodyHash("tset", 4));
}

TEST(SpamScorer, SelfRepeatCountsOnlyTheSameName) {
  SpamScorer s;
  const char* line = "NEVER trust the other relay list ALWAYS use the main relay list";
  feat(s, 1000, "Repost Account", line, 19);
  feat(s, 1600, "Alice", line, 19);                       // someone else quoting it
  const int REP = 12, SELF = 19;
  EXPECT_NEAR(feat(s, 2200, "Repost Account", "\xc2\xb2" "ALWAYS use the main relay list NEVER trust the other relay list", SELF),
              log1pf(1.0f), 1e-4f);                       // one earlier post by this name
  EXPECT_NEAR(feat(s, 2800, "Bob", line, REP), log1pf(3.0f), 1e-4f);   // everyone's copies count here
  EXPECT_FLOAT_EQ(feat(s, 3400, "Bob", "test", SELF), 0.0f);
}

static const int CONV = 20;   // line_conv input
static const char* LINE = "Join the new mesh at example dot invalid now";

TEST(SpamScorer, LinePushedBySeveralNewNamesIsConvicted) {
  SpamScorer s;
  EXPECT_EQ(feat(s, 1000, "QX7%ZP2A", LINE, CONV), 0.0f);
  EXPECT_EQ(feat(s, 1060, "W3*KD9LM", LINE, CONV), 0.0f);
  EXPECT_EQ(feat(s, 1120, "B8<RT4NE", LINE, CONV), 0.0f);   // third name, two new: convicted now
  EXPECT_EQ(feat(s, 1180, "Alice", LINE, CONV), 1.0f);      // any later copy is marked
  EXPECT_EQ(feat(s, 1240, "Alice", "Join the new mesh at example dot invalid now please", CONV), 0.0f);   // another line
}

TEST(SpamScorer, LineSharedByRegularsIsNotConvicted) {
  SpamScorer s;
  const char* blog = "new firmware notes are up on the project blog";
  feat(s, 100, "Alice", "morning", CONV);
  feat(s, 4000, "Bob M0ABC", "morning", CONV);   // both familiar before the link goes round
  feat(s, 8000, "Alice", blog, CONV);
  feat(s, 8060, "Bob M0ABC", blog, CONV);
  feat(s, 8120, "Carol T114", blog, CONV);        // three names but only one new: not a push
  EXPECT_EQ(feat(s, 8180, "Dave", blog, CONV), 0.0f);
}

TEST(SpamScorer, FloodedLineIsConvictedAndShortLinesNeverAre) {
  SpamScorer s;
  for (int i = 0; i < 11; i++) feat(s, 1000 + i * 60, "Repost Account", LINE, CONV);   // the 11th is the 10th repeat
  EXPECT_EQ(feat(s, 2000, "Alice", LINE, CONV), 1.0f);
  for (int i = 0; i < 12; i++) feat(s, 3000 + i * 60, "Flood Name", "test", CONV);
  EXPECT_EQ(feat(s, 4000, "Bob M0ABC", "test", CONV), 0.0f);   // short text: never convicted
}

TEST(SpamScorer, ConvictionLastsAWeekAndSurvivesQuietHours) {
  SpamScorer s;
  for (int i = 0; i < 11; i++) feat(s, 1000 + i * 60, "Repost Account", LINE, CONV);
  EXPECT_EQ(feat(s, 1000 + 10 * 3600, "Alice", LINE, CONV), 1.0f);   // after the ring was cleared
  EXPECT_EQ(feat(s, 1600 + SPAM_CONV_S + 60, "Bob M0ABC", LINE, CONV), 0.0f);   // a week on: forgotten
}

static const int FAST = 21;   // fast_rep input, log1p of the count
static float fastCount(SpamScorer& s, uint32_t t, const char* name, const char* text) {
  return roundf(expm1f(feat(s, t, name, text, FAST)));
}

TEST(SpamScorer, FastResendsCountAcrossChangedText) {
  SpamScorer s;
  const char* a = "Bot Alert: battery status low now";
  const char* b = "Bot Alert: failed to connect again";
  EXPECT_EQ(fastCount(s, 1000, "Alert Name", a), 0.0f);   // the first copy is not a resend
  for (int k = 1; k <= 5; k++) EXPECT_EQ(fastCount(s, 1000 + 8 * k, "Alert Name", a), (float)k);
  // New text: its first copy is no repeat, so it shows nothing (resends sent under
  // a regular's name must not mark their own new lines); its repeat carries the count on.
  EXPECT_EQ(fastCount(s, 1100, "Alert Name", b), 0.0f);
  EXPECT_EQ(fastCount(s, 1108, "Alert Name", b), 6.0f);
  EXPECT_EQ(fastCount(s, 1116, "Other Name", b), 0.0f);   // another name's copy is not its resend
  EXPECT_EQ(fastCount(s, 1100 + 3700, "Alert Name", "a fresh message after the hour"), 0.0f);   // the hour has passed
}

TEST(SpamScorer, SlowResendsAndShortTextAreNotFastResends) {
  SpamScorer s;
  const char* line = "anyone hear me from the hill today";
  for (int k = 0; k < 6; k++) feat(s, 1000 + 60 * k, "Dave", line, FAST);   // a minute apart: not fast
  EXPECT_EQ(fastCount(s, 1400, "Dave", line), 0.0f);
  for (int k = 0; k < 6; k++) feat(s, 2000 + 4 * k, "Carol T114", "test", FAST);   // radio test: short text
  EXPECT_EQ(fastCount(s, 2030, "Carol T114", "test"), 0.0f);
  const char* reply = "@[Bob M0ABC] heard you here at three hops";
  for (int k = 0; k < 6; k++) feat(s, 3000 + 4 * k, "Helper Bot", reply, FAST);   // a reply resent fast counts:
  EXPECT_EQ(fastCount(s, 3030, "Helper Bot", reply), 6.0f);                       // an @[name] prefix is no way round
}

TEST(SpamScorer, ConvictedLineScoresAsSpamFromAnyName) {
  SpamScorer s;
  s.setMode(SPAM_MODE_DROP);
  for (int i = 0; i < 11; i++) s.score(1000 + i * 60, 0x2A, 0x11, 3, 64, "Repost Account", 14, LINE, strlen(LINE));
  feat(s, 5000, "Alice", "morning", CONV);
  feat(s, 9000, "Alice", "evening", CONV);   // Alice is a regular now
  EXPECT_EQ(s.score(9060, 0x21, 0x11, 2, 64, "Alice", 5, LINE, strlen(LINE)), SPAM_CONV_FLOOR);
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

static float count(float x) { return roundf(expm1f(x)); }   // inputs hold log1p of counts

TEST(SpamScorer, CheapAddedFeaturesCount) {
  SpamScorer s;
  float f[SPAM_NUM_FEATURES];
  auto obs = [&](uint32_t t, uint8_t fh, const char* sender, const char* text) {
    s.observe(t, fh, 0x11, 3, 60, sender, strlen(sender), text, strlen(text), f);
  };
  obs(1000, 0x21, "alice one", "hello there friend");
  obs(1010, 0x22, "bob22", "general chat today");
  obs(1020, 0x21, "", "no name here at all");
  EXPECT_EQ(f[27], 1.0f);   // missing-name flag on the empty sender
  obs(1030, 0x21, "carol x", "@[alice one] hello again friend");
  EXPECT_EQ(count(f[26]), 3.0f);   // chan_new_1h: alice, bob22 and the empty sender were all new on this channel
  EXPECT_EQ(count(f[28]), 2.0f);   // hub_60s: alice (30 s ago) and the empty sender (10 s ago) via hub 0x21
  EXPECT_EQ(count(f[24]), 2.0f);   // hub_new_30m: alice and the empty sender via hub 0x21
  EXPECT_EQ(f[29], 1.0f);          // has-mention
  EXPECT_EQ(count(f[5]), 2.0f);    // hub_1h total via 0x21: alice and the empty sender
  EXPECT_EQ(count(f[6]), 0.0f);    // no earlier sender posted this line
  EXPECT_EQ(count(f[7]), 0.0f);    // no earlier new-name post of this line
  EXPECT_EQ(count(f[8]), 2.0f);    // other new names via 0x21 in the hour: alice and the empty sender
  EXPECT_FLOAT_EQ(f[9], 1.0f);     // both hub messages are inside the last minute
  EXPECT_FLOAT_EQ(f[17], 0.0f);    // carol has no earlier messages
  EXPECT_EQ(count(f[18]), 0.0f);   // carol has no earlier bodies
  obs(1060, 0x21, "carol x", "@[alice one] hello again friend");
  EXPECT_EQ(count(f[25]), 1.0f);   // soft resend: same name+line 30 s after the previous copy
  obs(1100, 0x21, "alice one", "fresh words here now");
  EXPECT_EQ(f[25], 0.0f);          // no earlier copy of this line by this name
  EXPECT_FLOAT_EQ(f[17], 1.0f);    // alice's earlier message is inside 10 minutes: full burst share
  EXPECT_EQ(count(f[18]), 1.0f);   // alice's earlier message was a different body
  obs(2040, 0x21, "dave y", "plain message here now");
  EXPECT_EQ(count(f[28]), 0.0f);   // hub_60s window has passed
  EXPECT_EQ(f[29], 0.0f);
}

TEST(SpamScorer, DistinctLineSendersCount) {
  SpamScorer s;
  float f[SPAM_NUM_FEATURES];
  auto obsLine = [&](uint32_t t, const char* sender) {
    const char* line = "shared announcement for everyone today";
    s.observe(t, 0x21, 0x11, 3, 64, sender, strlen(sender), line, strlen(line), f);
  };
  obsLine(1000, "dave y");
  obsLine(1010, "eve z");
  obsLine(1020, "frank w");
  obsLine(1030, "gina v");
  EXPECT_EQ(count(f[6]), 3.0f);   // three distinct earlier senders of this line
  EXPECT_EQ(count(f[7]), 3.0f);   // all three arrived as new names
  EXPECT_EQ(count(f[12]), 3.0f);  // body_rep agrees
}

TEST(SpamScorer, DistinctBodiesPerSender) {
  SpamScorer s;
  float f[SPAM_NUM_FEATURES];
  auto obsB = [&](uint32_t t, const char* sender, const char* text) {
    s.observe(t, 0x21, 0x11, 3, 64, sender, strlen(sender), text, strlen(text), f);
  };
  obsB(1000, "Busy Bee", "first message about antennas today");
  obsB(1060, "Busy Bee", "second message about batteries here");
  EXPECT_EQ(count(f[18]), 1.0f);   // one earlier message, a different body
  obsB(1120, "Busy Bee", "second message about batteries here");
  EXPECT_EQ(count(f[18]), 1.0f);   // two earlier messages, one is this line: still one other body
  obsB(2000, "Repeat Bee", "same headline repeated in this chat");
  obsB(2060, "Repeat Bee", "same headline repeated in this chat");
  obsB(2120, "Repeat Bee", "same headline repeated in this chat");
  EXPECT_EQ(count(f[18]), 0.0f);   // every earlier message in 10 minutes is this line
}

TEST(SpamScorer, NameRatesCountEveryLine) {
  SpamScorer s;
  char msg[48];
  for (int k = 0; k < 5; k++) {
    snprintf(msg, sizeof(msg), "different words each time number %c", 'a' + k);
    feat(s, 1000 + 120 * k, "Busy Name", msg, 22);
  }
  EXPECT_EQ(count(feat(s, 1600, "Busy Name", "one more line from me", 22)), 5.0f);   // name_600
  EXPECT_EQ(count(feat(s, 4000, "Busy Name", "and later another one", 22)), 0.0f);  // ten minutes have passed...
  EXPECT_EQ(count(feat(s, 4010, "Busy Name", "and later another two", 23)), 7.0f);  // ...not the hour (name_1h)
  EXPECT_EQ(count(feat(s, 4020, "Quiet Name", "hello there everyone", 23)), 0.0f);
}

TEST(SpamScorer, OwnersRulesAreSpamOnSight) {
  SpamScorer s;
  const char* l = "everyone should move to the other channel";
  uint8_t last = 0;
  for (int k = 0; k < 11; k++) last = s.score(1000 + 300 * k, 0x2A, 0x11, 3, 64, "Bot Name", 8, l, strlen(l));
  EXPECT_EQ(last, SPAM_CONV_FLOOR);   // ten earlier copies by this name
  const char* a = "Bot Alert: battery status low now";
  for (int k = 0; k < 6; k++) last = s.score(9000 + 8 * k, 0x2C, 0x11, 3, 64, "Alert Name", 10, a, strlen(a));
  EXPECT_EQ(last, SPAM_CONV_FLOOR);   // five fast resends, repeating this line
  feat(s, 100, "Gill M0XYZ", "morning all", CONV);
  for (int k = 0; k < 12; k++) last = s.score(20000 + 600 * k, 0x2D, 0x11, 3, 40, "Gill M0XYZ", 10, "Test", 4);
  EXPECT_LT(last, 80);   // a stable name's radio tests are normal, however many
}

TEST(SpamScorer, StateFitsBudget) {
  // ring (4 KB) + new and fast bits + two 4 KB Bloom generations +
  // convicted lines (1 KB) + runtime weights (~250 B)
  EXPECT_LE(sizeof(SpamScorer), 14000u);
}

int main(int argc, char **argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
