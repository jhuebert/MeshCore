// Parity and behaviour tests for SpamScorer. vectors.h is real traffic replayed
// through ml/spamref.py: the C++ must reproduce its features and scores, or the
// model on the device is not the model that was evaluated.
#include <gtest/gtest.h>
#include <math.h>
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
  EXPECT_FLOAT_EQ(feat(s, 2200, "Repost Account", "\xc2\xb2" "ALWAYS use the main relay list NEVER trust the other relay list", SELF),
                  log1pf(1.0f));                          // one earlier post by this name
  EXPECT_FLOAT_EQ(feat(s, 2800, "Bob", line, REP), log1pf(3.0f));   // everyone's copies count here
  EXPECT_FLOAT_EQ(feat(s, 3400, "Bob", "test", SELF), 0.0f);
}

TEST(SpamScorer, RepliesToAFlaggedSenderAreHeldForAWhile) {
  SpamScorer s;
  s.setMode(SPAM_MODE_SHADOW);
  s.setThreshold(0);                        // everything flags: isolates the reply memory
  s.score(1000, 0x0F, 0x11, 3, 64, "Flood Name", 10, "test", 4);
  s.setThreshold(101);                      // nothing else flags from here
  const char* bot = "Rx in Leeds | 3 hops @[Flood Name]";
  const char* other = "@[Alice] morning";
  const char* open_ = "@[Flood Name";   // no closing bracket: no mention
  EXPECT_TRUE(s.mentionsFlagged(1100, bot, strlen(bot)));
  EXPECT_FALSE(s.mentionsFlagged(1100, other, strlen(other)));
  EXPECT_FALSE(s.mentionsFlagged(1100, open_, strlen(open_)));
  EXPECT_FALSE(s.mentionsFlagged(1000 + SPAM_FLAGGED_S + 1, bot, strlen(bot)));   // expired
  // The replying bot is not marked: its own name is never put on the list.
  const char* back = "@[Rx Bot] thanks";
  s.score(1200, 0x0F, 0x11, 3, 64, "Rx Bot", 6, bot, strlen(bot));
  EXPECT_FALSE(s.mentionsFlagged(1210, back, strlen(back)));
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

TEST(SpamScorer, ConvictedLinesMoveAcrossAReboot) {
  SpamScorer before, after;
  for (int i = 0; i < 11; i++) feat(before, 50000 + i * 60, "Repost Account", LINE, CONV);
  EXPECT_EQ(before.convCount(51000), 1u);
  uint8_t hdr[2], rec[8];
  before.convHeader(hdr);
  for (int k = 0; k < SPAM_CONV_MAX; k++) {   // saved at uptime 51000, restored at uptime 20
    before.convRecord(51000, k, rec);
    after.convSet(20, k, rec);
  }
  after.convRestore(20, hdr);
  EXPECT_EQ(after.convCount(20), 1u);
  EXPECT_EQ(feat(after, 30, "Alice", LINE, CONV), 1.0f);
  EXPECT_EQ(after.convCount(20 + SPAM_CONV_S), 0u);   // the remaining time carried over, not reset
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

static float count(float x) { return roundf(expm1f(x)); }   // inputs hold log1p of counts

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

static const int WEEK = 24;   // line_week input
TEST(SpamScorer, LineWeekRemembersALineForDays) {
  SpamScorer s;
  const char* l = "come and join the other mesh today";
  EXPECT_EQ(count(feat(s, 1000, "Name One", l, WEEK)), 0.0f);
  EXPECT_EQ(count(feat(s, 1000 + 86400, "Name Two", l, WEEK)), 1.0f);       // a day later, any name
  EXPECT_EQ(count(feat(s, 1000 + 2 * 86400, "Name Three", l, WEEK)), 2.0f);
  const char* reply = "@[Name One] come and join the other mesh today";   // mentions are left out
  EXPECT_EQ(count(feat(s, 1000 + 2 * 86400 + 60, "Helper Bot", reply, WEEK)), 0.0f);
  // Halved after 3.5 days: three copies count as one.
  EXPECT_EQ(count(feat(s, 1000 + 4 * 86400, "Name Four", l, WEEK)), 1.0f);
}

static const int SHAPE = 25;   // hub_shape_1h input
TEST(SpamScorer, HubShapeCountsLookalikeNewNames) {
  SpamScorer s;
  feat(s, 900, "Alice", "morning all", SHAPE);
  EXPECT_EQ(count(feat(s, 1000, "QX7ZP2AB", "hello from here", SHAPE)), 0.0f);
  EXPECT_EQ(count(feat(s, 1020, "W3KD9LMC", "hello from there", SHAPE)), 1.0f);
  EXPECT_EQ(count(feat(s, 1040, "B8RT4NEX", "hello from nowhere", SHAPE)), 2.0f);   // same shape, new, this hub
  EXPECT_EQ(count(feat(s, 1060, "Carol Ann", "hello from York", SHAPE)), 0.0f);     // another shape
  EXPECT_EQ(count(feat(s, 1080, "Alice", "hello all again", SHAPE)), 0.0f);         // a known name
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

TEST(SpamScorer, RepliesAreHeldOnlyForNewFlaggedSenders) {
  SpamScorer s;
  s.setMode(SPAM_MODE_DROP);
  feat(s, 100, "Alice", "morning all", CONV);
  const char* l = "everyone should move to the other channel";
  for (int k = 0; k < 11; k++) s.score(1000 + 300 * k, 0x2A, 0x11, 3, 64, "Alice", 5, l, strlen(l));
  const char* r1 = "@[Alice] please stop";
  EXPECT_FALSE(s.mentionsFlagged(5000, r1, strlen(r1)));   // familiar: the name may be borrowed
  EXPECT_EQ(s.score(5100, 0x2B, 0x11, 3, 64, "QX7ZP2AB", 8, l, strlen(l)), SPAM_CONV_FLOOR);   // convicted line, new name
  const char* r2 = "@[QX7ZP2AB] please stop";
  EXPECT_TRUE(s.mentionsFlagged(5200, r2, strlen(r2)));
}

TEST(SpamScorer, StateFitsBudget) {
  // ring (4 KB) + new and fast bits + name shapes (512 B) + two 4 KB Bloom
  // generations + line-week sketch (1 KB) + flagged
  // senders (128 B) + convicted lines (1 KB)
  EXPECT_LE(sizeof(SpamScorer), 15200u);
}

int main(int argc, char **argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
