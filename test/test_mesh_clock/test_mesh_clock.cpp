// Native tests for mesh clock sync (MeshClockSync): batch collection, the
// median/quorum decision, wrap safety, the enabled-flag persistence and the CLI.
// Reach the feature only through its public API exactly as MyMesh would.

#include <gtest/gtest.h>

#include <vector>
#include <stddef.h>

#include <Arduino.h>        // g_mock_millis (NativeShim.h is force-included)
#include <string.h>

#include "MeshClockSync.h"
#include "CliUtil.h"

// Two plausible-but-wrong clocks: the node's own is far behind, and the true
// time carried by adverts is well above any build floor.
static const uint32_t TRUE_NOW  = 1800000000UL;   // 2027-01-15 UTC
static const uint32_t WRONG_NOW = 1700000000UL;   // 2023-11-14 UTC

// the node time the CLI is handed, already formatted as an ISO 8601 UTC
// timestamp ("YYYY-MM-DDTHH:MM:SSZ")
static const char* NOW_TEXT = "2026-11-01T14:05:00Z";

// ------------------------------------------------------------------ helpers

// A distinct advert key per source id: the fingerprint samples pubkey bytes
// 8/14/20/26, so encoding the id there keeps sources distinct.
static void makeKey(uint8_t* key, int id) {
  memset(key, 0, PUB_KEY_SIZE);
  key[8]  = (uint8_t)id;
  key[14] = (uint8_t)(id + 1);
  key[20] = (uint8_t)(id + 2);
  key[26] = (uint8_t)(id + 3);
}

static void feed(MeshClockSync& c, int id, uint32_t advert_ts, uint32_t local_now) {
  uint8_t key[PUB_KEY_SIZE];
  makeKey(key, id);
  c.onAdvert(advert_ts, key, local_now, g_mock_millis);
}

// Hand-craft a v1 /meshclock record (enabled flag only, as the shipped
// firmware wrote it). `path` lets a test place one at the backup path.
static void writeV1File(NativeFS& fs, uint8_t enabled, const char* path) {
  std::vector<uint8_t> rec = { 1, enabled, 0, 0 };
  uint16_t crc = crc16_ccitt(rec.data(), 2);
  memcpy(&rec[2], &crc, 2);
  fs.files[path] = rec;
}

// ------------------------------------------------------------------ fixture

struct ClockTest : public ::testing::Test {
  NativeFS fs;
  MeshClockSync clock;

  uint32_t set_calls = 0;
  uint32_t set_epoch = 0;

  static void onSet(void* ctx, uint32_t epoch) {
    ClockTest* self = (ClockTest*)ctx;
    self->set_calls++;
    self->set_epoch = epoch;
  }

  void SetUp() override {
    g_mock_millis = 1000;
    clock.setClockFn(onSet, this);
  }
  void TearDown() override { g_mock_millis = 0; }

  // flush a dirty save: edits mark the config dirty, loop() writes it once
  // LAZY_SAVE_DELAY_MS has passed
  void flushSave() {
    g_mock_millis += LAZY_SAVE_DELAY_MS + 1;
    clock.loop(&fs, g_mock_millis);
  }
};

// ------------------------------------------------------------------ defaults

TEST_F(ClockTest, DefaultsAreDisabledAndEmpty) {
  EXPECT_FALSE(clock.isEnabled());
  EXPECT_EQ(clock.getSampleCount(), 0);
  EXPECT_EQ(clock.getLastResult(), MeshClockSync::IDLE);

  clock.begin(&fs);   // no config file: defaults survive
  EXPECT_FALSE(clock.isEnabled());
  EXPECT_EQ(clock.getSampleCount(), 0);
  EXPECT_EQ(clock.getLastResult(), MeshClockSync::IDLE);
}

// ------------------------------------------------------------ build epoch

TEST(ClockSyncBuildEpoch, ParsesAReasonableDate) {
  // Read the value through buildFloor(), buildEpoch()'s sole production caller.
  // Calling buildEpoch() directly here expands this TU's own __TIME__, which can
  // differ from MeshClockSync.cpp's by a second when the two TUs compile apart
  // (each call is folded per-TU at -O1).
  const uint32_t e = MeshClockSync::buildFloor();
  EXPECT_GT(e, 1735689600UL);   // after 2025-01-01
  EXPECT_LT(e, 4102444800UL);   // before 2100-01-01
}

// ------------------------------------------------------------ persistence

TEST_F(ClockTest, EnableRoundTrips) {
  clock.setEnabled(true);
  EXPECT_TRUE(clock.isEnabled());
  flushSave();

  MeshClockSync loaded;
  loaded.begin(&fs);
  EXPECT_TRUE(loaded.isEnabled());

  loaded.setEnabled(false);
  g_mock_millis += LAZY_SAVE_DELAY_MS + 1;
  loaded.loop(&fs, g_mock_millis);

  MeshClockSync reloaded;
  reloaded.begin(&fs);
  EXPECT_FALSE(reloaded.isEnabled());
}

TEST_F(ClockTest, SameValueSetIsNoOp) {
  clock.setEnabled(false);   // already disabled: no dirty write
  flushSave();
  EXPECT_FALSE(fs.exists(MESHCLOCK_CFG_FILE));
}

TEST_F(ClockTest, SaveOnlyWhenDirtyAndDue) {
  clock.setEnabled(true);
  clock.loop(&fs, g_mock_millis);   // dirty but not due yet
  EXPECT_FALSE(fs.exists(MESHCLOCK_CFG_FILE));
  flushSave();
  EXPECT_TRUE(fs.exists(MESHCLOCK_CFG_FILE));
}

TEST_F(ClockTest, CorruptedCrcRejected) {
  clock.setEnabled(true);
  flushSave();
  fs.files[MESHCLOCK_CFG_FILE][109] ^= 0x01;   // CRC high byte
  MeshClockSync loaded;
  loaded.begin(&fs);
  EXPECT_FALSE(loaded.isEnabled());
}

TEST_F(ClockTest, BadVersionRejected) {
  clock.setEnabled(true);
  flushSave();
  fs.files[MESHCLOCK_CFG_FILE][0] = 99;
  MeshClockSync loaded;
  loaded.begin(&fs);
  EXPECT_FALSE(loaded.isEnabled());
}

TEST_F(ClockTest, BadEnabledFlagRejected) {
  clock.setEnabled(true);
  flushSave();
  // patch the flag and recompute the CRC, so the enabled-range check is what
  // rejects the record rather than the checksum
  std::vector<uint8_t>& rec = fs.files[MESHCLOCK_CFG_FILE];
  rec[1] = 2;
  uint16_t crc = crc16_ccitt(rec.data(), offsetof(MeshClockCfg, crc));
  memcpy(&rec[108], &crc, 2);
  MeshClockSync loaded;
  loaded.begin(&fs);
  EXPECT_FALSE(loaded.isEnabled());
}

TEST_F(ClockTest, TruncatedFileRejected) {
  clock.setEnabled(true);
  flushSave();
  fs.files[MESHCLOCK_CFG_FILE].resize(2);   // short of the record
  MeshClockSync loaded;
  loaded.begin(&fs);
  EXPECT_FALSE(loaded.isEnabled());
}

TEST_F(ClockTest, OverlongFileRejected) {
  clock.setEnabled(true);
  flushSave();
  fs.files[MESHCLOCK_CFG_FILE].push_back(0);   // record must be exactly the record size
  MeshClockSync loaded;
  loaded.begin(&fs);
  EXPECT_FALSE(loaded.isEnabled());
}

TEST_F(ClockTest, BackupRecoveredAndRepaired) {
  clock.setEnabled(true);
  flushSave();   // canonical: enabled
  clock.setEnabled(false);
  flushSave();   // canonical: disabled; backup: enabled

  fs.files[MESHCLOCK_CFG_FILE][0] = 99;   // corrupt the canonical
  MeshClockSync loaded;
  loaded.begin(&fs);
  EXPECT_TRUE(loaded.isEnabled());   // recovered from the backup

  std::vector<uint8_t> before = fs.files[MESHCLOCK_CFG_FILE];
  loaded.loop(&fs, g_mock_millis);
  EXPECT_EQ(fs.files[MESHCLOCK_CFG_FILE], before) << "repair save must wait out the lazy delay";
  g_mock_millis += LAZY_SAVE_DELAY_MS + 1;
  loaded.loop(&fs, g_mock_millis);
  ASSERT_NE(fs.files[MESHCLOCK_CFG_FILE], before);

  MeshClockSync reloaded;
  reloaded.begin(&fs);
  EXPECT_TRUE(reloaded.isEnabled());
}

// ------------------------------------------------------------ collection

TEST_F(ClockTest, RejectsBeforeBuildFloor) {
  clock.setEnabled(true);
  const uint32_t floor = MeshClockSync::buildFloor();

  feed(clock, 0, floor - 1, TRUE_NOW);   // before the firmware existed
  EXPECT_EQ(clock.getSampleCount(), 0);

  feed(clock, 1, 1715770351UL, TRUE_NOW);   // 15 May 2024 fallback clock
  EXPECT_EQ(clock.getSampleCount(), 0);
}

TEST_F(ClockTest, TimestampAtFloorAccepted) {
  clock.setEnabled(true);
  const uint32_t floor = MeshClockSync::buildFloor();

  feed(clock, 0, floor, TRUE_NOW);
  EXPECT_EQ(clock.getSampleCount(), 1);   // at the floor is not before it
  feed(clock, 1, floor - 1, TRUE_NOW);
  EXPECT_EQ(clock.getSampleCount(), 1);   // rejected
}

TEST_F(ClockTest, OneVotePerSource) {
  clock.setEnabled(true);
  uint8_t key[PUB_KEY_SIZE];
  makeKey(key, 5);
  clock.onAdvert(TRUE_NOW, key, WRONG_NOW, g_mock_millis);
  clock.onAdvert(TRUE_NOW + 10, key, WRONG_NOW, g_mock_millis);   // same source: dropped
  EXPECT_EQ(clock.getSampleCount(), 1);
}

TEST_F(ClockTest, DisabledIgnoresAdverts) {
  feed(clock, 0, TRUE_NOW, WRONG_NOW);
  EXPECT_EQ(clock.getSampleCount(), 0);
}

// ------------------------------------------------------------ decisions

TEST_F(ClockTest, FullyAgreeingBatchSetsClock) {
  clock.setEnabled(true);
  for (int i = 0; i < MESHCLOCK_SLOTS - 1; i++) feed(clock, i, TRUE_NOW, WRONG_NOW);
  EXPECT_EQ(clock.getSampleCount(), MESHCLOCK_SLOTS - 1);
  EXPECT_EQ(set_calls, 0u);   // decides only when the batch fills

  feed(clock, MESHCLOCK_SLOTS - 1, TRUE_NOW, WRONG_NOW);
  EXPECT_EQ(set_calls, 1u);
  EXPECT_EQ(set_epoch, TRUE_NOW);
  EXPECT_EQ(clock.getLastResult(), MeshClockSync::SET_CLOCK);
  EXPECT_EQ(clock.getSampleCount(), 0);   // batch cleared after the decision
}

TEST_F(ClockTest, MedianIgnoresMinorityOutliers) {
  clock.setEnabled(true);
  for (int i = 0; i < MESHCLOCK_SLOTS - 3; i++) feed(clock, i, TRUE_NOW, WRONG_NOW);
  for (int i = MESHCLOCK_SLOTS - 3; i < MESHCLOCK_SLOTS; i++) {
    feed(clock, i, TRUE_NOW + 10000000UL, WRONG_NOW);   // wildly wrong minority
  }
  EXPECT_EQ(set_calls, 1u);
  EXPECT_EQ(set_epoch, TRUE_NOW);   // majority value, not dragged to the outliers
}

TEST_F(ClockTest, QuorumNotMetClears) {
  clock.setEnabled(true);
  const int outliers = MESHCLOCK_SLOTS - (MESHCLOCK_MIN_AGREE - 1);
  for (int i = 0; i < MESHCLOCK_MIN_AGREE - 1; i++) feed(clock, i, TRUE_NOW, WRONG_NOW);
  for (int i = 0; i < outliers; i++) {
    feed(clock, MESHCLOCK_MIN_AGREE - 1 + i, TRUE_NOW + 5000000UL, WRONG_NOW);
  }
  EXPECT_EQ(set_calls, 0u);
  EXPECT_EQ(clock.getLastResult(), MeshClockSync::NO_CONSENSUS);
  EXPECT_EQ(clock.getSampleCount(), 0);
}

TEST_F(ClockTest, CloseEnoughIsInSync) {
  clock.setEnabled(true);
  const uint32_t local = TRUE_NOW;
  for (int i = 0; i < MESHCLOCK_SLOTS; i++) feed(clock, i, local + 10, local);
  EXPECT_EQ(set_calls, 0u);
  EXPECT_EQ(clock.getLastResult(), MeshClockSync::IN_SYNC);
  EXPECT_EQ(clock.getLastDeltaSecs(), 10);
  EXPECT_EQ(clock.getSampleCount(), 0);
}

// The deadband is "within 60 s", so a difference of exactly
// MESHCLOCK_MIN_DIFF_SECS is still in sync (the knob is the minimum
// difference that counts as out of sync).
TEST_F(ClockTest, TheDeadbandBoundaryIsInclusive) {
  clock.setEnabled(true);
  const uint32_t local = TRUE_NOW;
  for (int i = 0; i < MESHCLOCK_SLOTS; i++) {
    feed(clock, i, local + MESHCLOCK_MIN_DIFF_SECS, local);
  }
  EXPECT_EQ(set_calls, 0u);
  EXPECT_EQ(clock.getLastResult(), MeshClockSync::IN_SYNC);

  // one second more is out of sync: the clock is stepped
  for (int i = 0; i < MESHCLOCK_SLOTS; i++) {
    feed(clock, i, local + MESHCLOCK_MIN_DIFF_SECS + 1, local);
  }
  EXPECT_EQ(set_calls, 1u);
  EXPECT_EQ(clock.getLastResult(), MeshClockSync::SET_CLOCK);
}

TEST_F(ClockTest, NegativeOffsetReconstructsAcrossWrap) {
  clock.setEnabled(true);
  // within 2^31 of the build floor, so it survives the signed floor check, but
  // local + offset still wraps around UINT32_MAX
  const uint32_t target = 3800000000UL;   // ~2090 UTC
  const uint32_t local = target + 500;    // local clock ahead, so offsets wrap
  for (int i = 0; i < MESHCLOCK_SLOTS; i++) feed(clock, i, target, local);
  EXPECT_EQ(set_calls, 1u);
  EXPECT_EQ(set_epoch, target);
  EXPECT_EQ(clock.getLastDeltaSecs(), -500);
}

TEST_F(ClockTest, ClockStepMidBatchFailsConsensus) {
  clock.setEnabled(true);
  const uint32_t l1 = TRUE_NOW;
  const uint32_t l2 = l1 + 1000;   // external step, larger than the tolerance

  // MIN_AGREE-1 stale samples, then fresh ones: the stale cluster cannot reach
  // quorum (see the documented mid-batch-step limitation)
  for (int i = 0; i < MESHCLOCK_MIN_AGREE - 1; i++) feed(clock, i, TRUE_NOW, l1);
  for (int i = MESHCLOCK_MIN_AGREE - 1; i < MESHCLOCK_SLOTS; i++) feed(clock, i, TRUE_NOW, l2);

  EXPECT_EQ(set_calls, 0u);
  EXPECT_EQ(clock.getLastResult(), MeshClockSync::NO_CONSENSUS);
  EXPECT_EQ(clock.getSampleCount(), 0);
}

TEST_F(ClockTest, ResetClearsBatchAndFlag) {
  clock.setEnabled(true);
  feed(clock, 0, TRUE_NOW, WRONG_NOW);
  EXPECT_EQ(clock.getSampleCount(), 1);
  clock.reset();
  EXPECT_FALSE(clock.isEnabled());
  EXPECT_EQ(clock.getSampleCount(), 0);
  EXPECT_EQ(clock.getLastResult(), MeshClockSync::IDLE);
}

// ------------------------------------------------------------------ CLI

TEST_F(ClockTest, CliSurface) {
  char reply[CLI_REPLY_MAX];

  meshClockCLI(clock, NOW_TEXT, "", reply);
  EXPECT_STREQ(reply, "off mode=mesh src=none slots=22/33 tol=60/60 timeout=72h now=2026-11-01T14:05:00Z");

  meshClockCLI(clock, NOW_TEXT, "on", reply);
  EXPECT_STREQ(reply, "OK - mesh clock sync on");
  EXPECT_TRUE(clock.isEnabled());

  meshClockCLI(clock, NOW_TEXT, "", reply);
  EXPECT_STREQ(reply, "on mode=mesh src=mesh samples=0/33 last=idle slots=22/33 tol=60/60 timeout=72h now=2026-11-01T14:05:00Z");

  meshClockCLI(clock, NOW_TEXT, "bogus", reply);
  EXPECT_STREQ(reply, "Err - clock mesh takes on|off|slots|tolerance|mode|timeout|trusted|stats");

  meshClockCLI(clock, NOW_TEXT, "on extra", reply);
  EXPECT_STREQ(reply, "Err - clock mesh takes on|off|slots|tolerance|mode|timeout|trusted|stats");
  EXPECT_TRUE(clock.isEnabled());   // a refused command changed nothing

  meshClockCLI(clock, NOW_TEXT, "off", reply);
  EXPECT_STREQ(reply, "OK - mesh clock sync off");
  EXPECT_FALSE(clock.isEnabled());
}

TEST_F(ClockTest, CliStatusShowsLastResult) {
  clock.setEnabled(true);
  for (int i = 0; i < MESHCLOCK_SLOTS; i++) feed(clock, i, TRUE_NOW, WRONG_NOW);
  char reply[CLI_REPLY_MAX];
  meshClockCLI(clock, NOW_TEXT, "", reply);
  EXPECT_STREQ(reply, "on mode=mesh src=mesh samples=0/33 last=set(+100000000s) slots=22/33 tol=60/60 timeout=72h now=2026-11-01T14:05:00Z");
}

// ---------------------------------------------------- runtime tuning knobs

TEST_F(ClockTest, DefaultsAreCompileTimeValues) {
  EXPECT_EQ(clock.getSlots(), MESHCLOCK_SLOTS);
  EXPECT_EQ(clock.getMinAgree(), MESHCLOCK_MIN_AGREE);
  EXPECT_EQ(clock.getToleranceSecs(), MESHCLOCK_TOLERANCE_SECS);
  EXPECT_EQ(clock.getMinDiffSecs(), MESHCLOCK_MIN_DIFF_SECS);
}

TEST_F(ClockTest, SlotsRoundTrips) {
  clock.setSlots(15, 10);
  EXPECT_EQ(clock.getSlots(), 15);
  EXPECT_EQ(clock.getMinAgree(), 10);
  flushSave();

  MeshClockSync loaded;
  loaded.begin(&fs);
  EXPECT_EQ(loaded.getSlots(), 15);
  EXPECT_EQ(loaded.getMinAgree(), 10);
  // a knob that was never touched survives with its compile-time default
  EXPECT_EQ(loaded.getToleranceSecs(), MESHCLOCK_TOLERANCE_SECS);
}

TEST_F(ClockTest, ToleranceRoundTrips) {
  clock.setTolerance(300, 200);
  EXPECT_EQ(clock.getToleranceSecs(), 300);
  EXPECT_EQ(clock.getMinDiffSecs(), 200);
  flushSave();

  MeshClockSync loaded;
  loaded.begin(&fs);
  EXPECT_EQ(loaded.getToleranceSecs(), 300);
  EXPECT_EQ(loaded.getMinDiffSecs(), 200);
  EXPECT_EQ(loaded.getSlots(), MESHCLOCK_SLOTS);
}

TEST_F(ClockTest, SlotsRejectsBadValues) {
  EXPECT_FALSE(clock.setSlots(MESHCLOCK_SLOTS_MIN - 1, 2));   // below the floor
  EXPECT_FALSE(clock.setSlots(MESHCLOCK_SLOTS + 1, 2));       // above the array
  EXPECT_FALSE(clock.setSlots(15, 1));                        // quorum too small
  EXPECT_FALSE(clock.setSlots(15, 16));                       // quorum exceeds slots
  EXPECT_EQ(clock.getSlots(), MESHCLOCK_SLOTS);               // unchanged
  EXPECT_EQ(clock.getMinAgree(), MESHCLOCK_MIN_AGREE);
  // a same-value "set" is a no-op, not an error, and writes nothing
  flushSave();
  EXPECT_FALSE(fs.exists(MESHCLOCK_CFG_FILE));
}

TEST_F(ClockTest, ToleranceRejectsBadValues) {
  EXPECT_FALSE(clock.setTolerance(0, 60));   // zero tolerance deadlocks consensus
  EXPECT_TRUE(clock.setTolerance(1, 0));     // a 0 deadband is meaningful: always step
  EXPECT_EQ(clock.getToleranceSecs(), 1);
  EXPECT_EQ(clock.getMinDiffSecs(), 0);
}

TEST_F(ClockTest, SlotsChangeDropsInflightBatch) {
  clock.setEnabled(true);
  feed(clock, 0, TRUE_NOW, WRONG_NOW);
  feed(clock, 1, TRUE_NOW, WRONG_NOW);
  ASSERT_EQ(clock.getSampleCount(), 2);
  clock.setSlots(15, 10);
  EXPECT_EQ(clock.getSampleCount(), 0);
}

TEST_F(ClockTest, ToleranceChangeDropsInflightBatch) {
  clock.setEnabled(true);
  feed(clock, 0, TRUE_NOW, WRONG_NOW);
  ASSERT_EQ(clock.getSampleCount(), 1);
  clock.setTolerance(300, 300);
  EXPECT_EQ(clock.getSampleCount(), 0);
}

TEST_F(ClockTest, LoweredCapFillsAndDecides) {
  clock.setEnabled(true);
  clock.setSlots(3, 2);
  feed(clock, 0, TRUE_NOW, WRONG_NOW);
  feed(clock, 1, TRUE_NOW, WRONG_NOW);
  EXPECT_EQ(set_calls, 0u);   // decides only when the lowered cap fills

  feed(clock, 2, TRUE_NOW, WRONG_NOW);
  EXPECT_EQ(set_calls, 1u);
  EXPECT_EQ(set_epoch, TRUE_NOW);
  EXPECT_EQ(clock.getLastResult(), MeshClockSync::SET_CLOCK);
}

TEST_F(ClockTest, ToleranceGatesInlierCount) {
  clock.setEnabled(true);
  clock.setSlots(5, 4);
  clock.setTolerance(5, 0);
  for (int i = 0; i < 2; i++) feed(clock, i, TRUE_NOW, WRONG_NOW);
  for (int i = 2; i < 5; i++) feed(clock, i, TRUE_NOW + 100, WRONG_NOW);
  // tight window: only the three T+100 sources count as inliers on the median T+100
  EXPECT_EQ(set_calls, 0u);
  EXPECT_EQ(clock.getLastResult(), MeshClockSync::NO_CONSENSUS);
  EXPECT_EQ(clock.getSampleCount(), 0);

  // loose window: all five count as inliers and the quorum is met
  clock.setTolerance(200, 0);   // also drops the batch; re-feed
  for (int i = 0; i < 2; i++) feed(clock, i, TRUE_NOW, WRONG_NOW);
  for (int i = 2; i < 5; i++) feed(clock, i, TRUE_NOW + 100, WRONG_NOW);
  EXPECT_EQ(set_calls, 1u);
  EXPECT_EQ(set_epoch, TRUE_NOW + 100);   // the median of the five
}

TEST_F(ClockTest, DeadbandZeroAlwaysSteps) {
  clock.setEnabled(true);
  clock.setTolerance(60, 0);   // deadband 0: any difference is out of sync
  for (int i = 0; i < MESHCLOCK_SLOTS; i++) feed(clock, i, TRUE_NOW + 5, TRUE_NOW);
  EXPECT_EQ(set_calls, 1u);
  EXPECT_EQ(set_epoch, TRUE_NOW + 5);
}

// ---------------------------------------------------- v1/v2 -> v3 migration

TEST_F(ClockTest, V1ConfigMigrates) {
  writeV1File(fs, /*enabled=*/1, MESHCLOCK_CFG_FILE);
  clock.begin(&fs);
  EXPECT_TRUE(clock.isEnabled());
  EXPECT_EQ(clock.getSlots(), MESHCLOCK_SLOTS);   // knobs take the defaults
  EXPECT_EQ(clock.getMinAgree(), MESHCLOCK_MIN_AGREE);
  EXPECT_EQ(clock.getToleranceSecs(), MESHCLOCK_TOLERANCE_SECS);
  EXPECT_EQ(clock.getMinDiffSecs(), MESHCLOCK_MIN_DIFF_SECS);

  flushSave();   // the migration save writes v3
  ASSERT_EQ(fs.files[MESHCLOCK_CFG_FILE].size(), 110u);
  EXPECT_EQ(fs.files[MESHCLOCK_CFG_FILE][0], MESHCLOCK_CFG_VERSION);

  MeshClockSync loaded;
  loaded.begin(&fs);
  EXPECT_TRUE(loaded.isEnabled());   // the migrated record loads as v3
}

TEST_F(ClockTest, V1DisabledFlagCarries) {
  writeV1File(fs, /*enabled=*/0, MESHCLOCK_CFG_FILE);
  clock.begin(&fs);
  EXPECT_FALSE(clock.isEnabled());
  flushSave();
  ASSERT_EQ(fs.files[MESHCLOCK_CFG_FILE].size(), 110u);
  EXPECT_EQ(fs.files[MESHCLOCK_CFG_FILE][1], 0);
}

TEST_F(ClockTest, CorruptV1CanonicalFallsBackToV1Backup) {
  // the v1 path on its own: canonical v1 fails the CRC check, the backup is a
  // good v1, same recovery the v2 path gets, through the same machinery
  std::vector<uint8_t> bad = { 1, 1, 0, 0 };
  uint16_t crc = crc16_ccitt(bad.data(), 2);
  memcpy(&bad[2], &crc, 2);
  bad[3] ^= 0xFF;   // break the CRC
  fs.files[MESHCLOCK_CFG_FILE] = bad;
  writeV1File(fs, /*enabled=*/1, MESHCLOCK_CFG_FILE ".bak");

  MeshClockSync loaded;
  loaded.begin(&fs);
  EXPECT_TRUE(loaded.isEnabled());   // recovered from the v1 backup
}

TEST_F(ClockTest, CorruptV3FallsBackToV1Backup) {
  writeV1File(fs, /*enabled=*/1, MESHCLOCK_CFG_FILE);
  clock.begin(&fs);   // loads v1, marks dirty for the migration save
  flushSave();        // v3 canonical promoted; the v1 bytes move to the backup
  ASSERT_EQ(fs.files[MESHCLOCK_CFG_FILE].size(), 110u);

  // corrupt the canonical with a CRC-valid but impossible knob pair
  std::vector<uint8_t>& rec = fs.files[MESHCLOCK_CFG_FILE];
  rec[3] = 5;   // slots
  rec[4] = 9;   // min_agree > slots
  uint16_t crc = crc16_ccitt(rec.data(), 108);
  memcpy(&rec[108], &crc, 2);

  MeshClockSync loaded;
  loaded.begin(&fs);
  EXPECT_TRUE(loaded.isEnabled());   // recovered from the v1 backup
}

TEST_F(ClockTest, InvalidV3RecordRejected) {
  clock.setEnabled(true);
  clock.setSlots(5, 3);
  flushSave();   // no backup existed before this first save
  ASSERT_EQ(fs.files[MESHCLOCK_CFG_FILE].size(), 110u);

  std::vector<uint8_t>& rec = fs.files[MESHCLOCK_CFG_FILE];
  rec[4] = 9;   // min_agree 9 > slots 5, with a matching CRC
  uint16_t crc = crc16_ccitt(rec.data(), 108);
  memcpy(&rec[108], &crc, 2);

  MeshClockSync loaded;
  loaded.begin(&fs);
  EXPECT_FALSE(loaded.isEnabled());   // nothing usable: defaults
  EXPECT_EQ(loaded.getSlots(), MESHCLOCK_SLOTS);
}

TEST_F(ClockTest, InvalidV3TrustedFieldsRejected) {
  clock.setEnabled(true);
  clock.setMode(MeshClockSync::MODE_AUTO);
  clock.setTimeoutHours(36);
  uint8_t key[PUB_KEY_SIZE];
  makeKey(key, 1);
  ASSERT_TRUE(clock.addTrustedKey(key));
  flushSave();
  ASSERT_EQ(fs.files[MESHCLOCK_CFG_FILE].size(), 110u);
  const std::vector<uint8_t> good = fs.files[MESHCLOCK_CFG_FILE];

  // Each mutation recomputes the CRC, so the field range check (not the
  // checksum) is what rejects the record. Offsets follow MeshClockCfg:
  // mode 2, trusted_count 5, tolerance 6, timeout_hours 10.
  struct Case { const char* name; int off; uint8_t val; int off2; uint8_t val2; };
  const Case cases[] = {
    { "unknown mode",       2, 3,   0, 0 },
    { "trusted count > max", 5, 4,   0, 0 },
    { "zero tolerance",     6, 0,   7, 0 },
    { "timeout below range", 10, 0,  0, 0 },
    { "timeout above range", 10, 169, 11, 0 },
  };
  for (const Case& c : cases) {
    std::vector<uint8_t> rec = good;
    rec[c.off] = c.val;
    if (c.off2 != 0) rec[c.off2] = c.val2;
    uint16_t crc = crc16_ccitt(rec.data(), 108);
    memcpy(&rec[108], &crc, 2);
    fs.files[MESHCLOCK_CFG_FILE] = rec;

    MeshClockSync loaded;
    loaded.begin(&fs);
    EXPECT_FALSE(loaded.isEnabled()) << c.name;
    EXPECT_EQ(loaded.getMode(), MeshClockSync::MODE_MESH) << c.name;
    EXPECT_EQ(loaded.getTimeoutHours(), MESHCLOCK_TIMEOUT_HOURS) << c.name;
    EXPECT_EQ(loaded.getTrustedCount(), 0) << c.name;
  }
}

// --------------------------------------------------------------- CLI knobs

TEST_F(ClockTest, CliSlotsSetsAndPersists) {
  char reply[CLI_REPLY_MAX];
  meshClockCLI(clock, NOW_TEXT, "slots 15 10", reply);
  EXPECT_STREQ(reply, "OK - mesh clock slots 15/10");
  EXPECT_EQ(clock.getSlots(), 15);
  EXPECT_EQ(clock.getMinAgree(), 10);

  flushSave();
  MeshClockSync loaded;
  loaded.begin(&fs);
  EXPECT_EQ(loaded.getSlots(), 15);
  EXPECT_EQ(loaded.getMinAgree(), 10);

  // the status line shows the configured pair
  meshClockCLI(loaded, NOW_TEXT, "on", reply);
  meshClockCLI(loaded, NOW_TEXT, "", reply);
  EXPECT_STREQ(reply, "on mode=mesh src=mesh samples=0/15 last=idle slots=10/15 tol=60/60 timeout=72h now=2026-11-01T14:05:00Z");
}

TEST_F(ClockTest, CliSlotsValidation) {
  char reply[CLI_REPLY_MAX];
  meshClockCLI(clock, NOW_TEXT, "slots", reply);
  EXPECT_STREQ(reply, "Err - clock mesh takes on|off|slots|tolerance|mode|timeout|trusted|stats");
  meshClockCLI(clock, NOW_TEXT, "slots 15", reply);
  EXPECT_STREQ(reply, "Err - clock mesh takes on|off|slots|tolerance|mode|timeout|trusted|stats");
  meshClockCLI(clock, NOW_TEXT, "slots 15 10 3", reply);
  EXPECT_STREQ(reply, "Err - clock mesh takes on|off|slots|tolerance|mode|timeout|trusted|stats");
  meshClockCLI(clock, NOW_TEXT, "slots 2 2", reply);
  EXPECT_STREQ(reply, "Err - slots must be 3..33");
  meshClockCLI(clock, NOW_TEXT, "slots 34 22", reply);
  EXPECT_STREQ(reply, "Err - slots must be 3..33");
  meshClockCLI(clock, NOW_TEXT, "slots 15 16", reply);
  EXPECT_STREQ(reply, "Err - min-agree must be 2..15");
  meshClockCLI(clock, NOW_TEXT, "slots 15 1", reply);
  EXPECT_STREQ(reply, "Err - min-agree must be 2..15");
  meshClockCLI(clock, NOW_TEXT, "slots banana 10", reply);
  EXPECT_STREQ(reply, "Err - clock mesh takes on|off|slots|tolerance|mode|timeout|trusted|stats");
  meshClockCLI(clock, NOW_TEXT, "slots 15 banana", reply);
  EXPECT_STREQ(reply, "Err - clock mesh takes on|off|slots|tolerance|mode|timeout|trusted|stats");
  EXPECT_EQ(clock.getSlots(), MESHCLOCK_SLOTS);   // nothing was applied
}

TEST_F(ClockTest, CliToleranceSetsAndPersists) {
  char reply[CLI_REPLY_MAX];
  meshClockCLI(clock, NOW_TEXT, "tolerance 300 0", reply);
  EXPECT_STREQ(reply, "OK - mesh clock tolerance 300/0");
  EXPECT_EQ(clock.getToleranceSecs(), 300);
  EXPECT_EQ(clock.getMinDiffSecs(), 0);

  flushSave();
  MeshClockSync loaded;
  loaded.begin(&fs);
  EXPECT_EQ(loaded.getToleranceSecs(), 300);
  EXPECT_EQ(loaded.getMinDiffSecs(), 0);
}

TEST_F(ClockTest, CliToleranceValidation) {
  char reply[CLI_REPLY_MAX];
  meshClockCLI(clock, NOW_TEXT, "tolerance", reply);
  EXPECT_STREQ(reply, "Err - clock mesh takes on|off|slots|tolerance|mode|timeout|trusted|stats");
  meshClockCLI(clock, NOW_TEXT, "tolerance 300", reply);
  EXPECT_STREQ(reply, "Err - clock mesh takes on|off|slots|tolerance|mode|timeout|trusted|stats");
  meshClockCLI(clock, NOW_TEXT, "tolerance 0 60", reply);
  EXPECT_STREQ(reply, "Err - tolerance must be 1..65535 seconds");
  meshClockCLI(clock, NOW_TEXT, "tolerance 65536 60", reply);
  EXPECT_STREQ(reply, "Err - tolerance must be 1..65535 seconds");
  meshClockCLI(clock, NOW_TEXT, "tolerance 60 65536", reply);
  EXPECT_STREQ(reply, "Err - min-diff must be 0..65535 seconds");
  meshClockCLI(clock, NOW_TEXT, "tolerance 300 300 1", reply);
  EXPECT_STREQ(reply, "Err - clock mesh takes on|off|slots|tolerance|mode|timeout|trusted|stats");
  meshClockCLI(clock, NOW_TEXT, "tolerance banana 300", reply);
  EXPECT_STREQ(reply, "Err - clock mesh takes on|off|slots|tolerance|mode|timeout|trusted|stats");
  EXPECT_EQ(clock.getToleranceSecs(), MESHCLOCK_TOLERANCE_SECS);   // untouched
}

TEST_F(ClockTest, CliStatusShowsKnobsWhenOff) {
  char reply[CLI_REPLY_MAX];
  meshClockCLI(clock, NOW_TEXT, "slots 15 10", reply);
  meshClockCLI(clock, NOW_TEXT, "", reply);
  EXPECT_STREQ(reply, "off mode=mesh src=none slots=10/15 tol=60/60 timeout=72h now=2026-11-01T14:05:00Z");
}

// ------------------------------------------------------------- trusted mode

// Trusted helpers: a trusted key is the full makeKey() key, and feedAt()
// drives the monotonic clock explicitly for timeout tests.
static void feedAt(MeshClockSync& c, int id, uint32_t advert_ts, uint32_t local_now, uint32_t mono) {
  uint8_t key[PUB_KEY_SIZE];
  makeKey(key, id);
  c.onAdvert(advert_ts, key, local_now, mono);
}

static void addTrusted(MeshClockSync& c, int id) {
  uint8_t key[PUB_KEY_SIZE];
  makeKey(key, id);
  c.addTrustedKey(key);
}

static const uint32_t MONO0 = 1000000UL;

TEST_F(ClockTest, TrustedSingleStepsAlone) {
  clock.setEnabled(true);
  clock.setMode(MeshClockSync::MODE_TRUSTED);
  addTrusted(clock, 1);
  feedAt(clock, 1, TRUE_NOW, WRONG_NOW, MONO0);
  EXPECT_EQ(set_calls, 1u);
  EXPECT_EQ(set_epoch, TRUE_NOW);
  EXPECT_EQ(clock.getLastResult(), MeshClockSync::SET_CLOCK);
  EXPECT_EQ(clock.getSourceState(), MeshClockSync::SRC_TRUSTED);
  EXPECT_EQ(clock.getSampleCount(), 0);          // mesh batch never collects in trusted mode
}

TEST_F(ClockTest, TrustedIgnoresNonTrusted) {
  clock.setEnabled(true);
  clock.setMode(MeshClockSync::MODE_TRUSTED);
  addTrusted(clock, 1);
  feedAt(clock, 2, TRUE_NOW, WRONG_NOW, MONO0);   // a different full key
  EXPECT_EQ(set_calls, 0u);
  EXPECT_EQ(clock.getSampleCount(), 0);
  EXPECT_EQ(clock.getSourceState(), MeshClockSync::SRC_MESH);
}

TEST_F(ClockTest, TrustedFingerprintCollisionDoesNotCount) {
  clock.setEnabled(true);
  clock.setMode(MeshClockSync::MODE_TRUSTED);
  addTrusted(clock, 1);
  // Same fingerprint bytes as key 1, different elsewhere: not the pinned key.
  uint8_t key[PUB_KEY_SIZE];
  makeKey(key, 1);
  key[0] = 0xAA;
  clock.onAdvert(TRUE_NOW, key, WRONG_NOW, MONO0);
  EXPECT_EQ(set_calls, 0u);
  EXPECT_EQ(clock.getSourceState(), MeshClockSync::SRC_MESH);
}

TEST_F(ClockTest, TrustedEachAdvertStepsOnItsOwn) {
  clock.setEnabled(true);
  clock.setMode(MeshClockSync::MODE_TRUSTED);
  addTrusted(clock, 1);
  addTrusted(clock, 2);
  // No waiting for the second key and no agreement sought: the first
  // trusted advert steps alone, even though key 2 has never been heard.
  feedAt(clock, 1, TRUE_NOW, WRONG_NOW, MONO0);
  EXPECT_EQ(set_calls, 1u);
  EXPECT_EQ(set_epoch, TRUE_NOW);
  // A later trusted advert that disagrees beyond the deadband wins in turn:
  // last heard is the clock, so a broken pin drags followers until the
  // next trusted advert supersedes it.
  feedAt(clock, 2, TRUE_NOW + 100000, TRUE_NOW, MONO0 + 1000);
  EXPECT_EQ(set_calls, 2u);
  EXPECT_EQ(set_epoch, TRUE_NOW + 100000);
}

TEST_F(ClockTest, TrustedAgreeingSourcesDoNotThrash) {
  clock.setEnabled(true);
  clock.setMode(MeshClockSync::MODE_TRUSTED);
  addTrusted(clock, 1);
  addTrusted(clock, 2);
  // Both sources sit inside the min_diff deadband of the local clock, so
  // neither steps it: accurate pinned sources never fight.
  feedAt(clock, 1, TRUE_NOW + 10, TRUE_NOW, MONO0);
  EXPECT_EQ(set_calls, 0u);
  EXPECT_EQ(clock.getLastResult(), MeshClockSync::IN_SYNC);
  feedAt(clock, 2, TRUE_NOW + 20, TRUE_NOW, MONO0 + 1000);
  EXPECT_EQ(set_calls, 0u);
  EXPECT_EQ(clock.getLastResult(), MeshClockSync::IN_SYNC);
  EXPECT_EQ(clock.getSourceState(), MeshClockSync::SRC_TRUSTED);
}

TEST_F(ClockTest, TrustedDeadbandDoesNotStep) {
  clock.setEnabled(true);
  clock.setMode(MeshClockSync::MODE_AUTO);
  addTrusted(clock, 1);
  // The trusted advert is within min_diff of local: in-sync, no step. Like
  // any trusted decision it clears the mesh batch, so no mesh sample
  // gathered before it can decide under a later source state.
  feedAt(clock, 9, TRUE_NOW + 10, TRUE_NOW, MONO0);   // mesh source 9 collects
  ASSERT_EQ(clock.getSampleCount(), 1);
  feedAt(clock, 1, TRUE_NOW + 10, TRUE_NOW, MONO0 + 1000);
  EXPECT_EQ(set_calls, 0u);
  EXPECT_EQ(clock.getLastResult(), MeshClockSync::IN_SYNC);
  EXPECT_EQ(clock.getSourceState(), MeshClockSync::SRC_TRUSTED);
  EXPECT_EQ(clock.getSampleCount(), 0);
}

TEST_F(ClockTest, TrustedReplayIgnored) {
  clock.setEnabled(true);
  clock.setMode(MeshClockSync::MODE_TRUSTED);
  addTrusted(clock, 1);
  feedAt(clock, 1, TRUE_NOW, WRONG_NOW, MONO0);
  ASSERT_EQ(set_calls, 1u);
  // A flood repeat of the same advert (same timestamp) must not re-step.
  feedAt(clock, 1, TRUE_NOW, TRUE_NOW, MONO0 + 1000);
  EXPECT_EQ(set_calls, 1u);
  // An older captured advert must not roll the clock back.
  feedAt(clock, 1, TRUE_NOW - 1000, TRUE_NOW, MONO0 + 2000);
  EXPECT_EQ(set_calls, 1u);
}

TEST_F(ClockTest, TrustedStepClearsMeshBatch) {
  clock.setEnabled(true);
  clock.setMode(MeshClockSync::MODE_AUTO);
  addTrusted(clock, 1);
  feedAt(clock, 9, TRUE_NOW, WRONG_NOW, MONO0);   // mesh sample in flight
  ASSERT_EQ(clock.getSampleCount(), 1);
  feedAt(clock, 1, TRUE_NOW, WRONG_NOW, MONO0 + 1000);
  EXPECT_EQ(set_calls, 1u);
  EXPECT_EQ(clock.getSampleCount(), 0);   // mesh samples gathered under the old clock are gone
}

TEST_F(ClockTest, AutoBootUsesMeshUntilTrustedHeard) {
  clock.setEnabled(true);
  clock.setMode(MeshClockSync::MODE_AUTO);
  addTrusted(clock, 1);
  clock.setSlots(3, 2);
  // No trusted advert yet: the mesh median may step, as before.
  for (int i = 0; i < 3; i++) feedAt(clock, 10 + i, TRUE_NOW, WRONG_NOW, MONO0 + i);
  EXPECT_EQ(set_calls, 1u);
  EXPECT_EQ(set_epoch, TRUE_NOW);
}

TEST_F(ClockTest, AutoSilentMeshDoesNotStepButRecordsStats) {
  clock.setEnabled(true);
  clock.setMode(MeshClockSync::MODE_AUTO);
  addTrusted(clock, 1);
  clock.setSlots(3, 2);
  feedAt(clock, 1, TRUE_NOW + 10, TRUE_NOW, MONO0);   // trusted in-sync: claims the clock
  ASSERT_EQ(clock.getSourceState(), MeshClockSync::SRC_TRUSTED);
  // This mesh batch would step if it were allowed; while trusted is primary
  // it fills, records stats, and clears without stepping.
  for (int i = 0; i < 3; i++) feedAt(clock, 10 + i, TRUE_NOW + 1000, TRUE_NOW, MONO0 + 1000 + i);
  EXPECT_EQ(set_calls, 0u);
  EXPECT_TRUE(clock.hasMeshStats());
  EXPECT_EQ(clock.getMeshMedianDelta(), 1000);
  EXPECT_EQ(clock.getMeshInliers(), 3);
  char reply[CLI_REPLY_MAX];
  meshClockCLI(clock, NOW_TEXT, "stats", reply);
  EXPECT_STREQ(reply, "median=+1000s range=+1000s/+1000s inliers=3");
}

TEST_F(ClockTest, AutoTimeoutFailsOverToMesh) {
  clock.setEnabled(true);
  clock.setMode(MeshClockSync::MODE_AUTO);
  addTrusted(clock, 1);
  clock.setSlots(3, 2);
  clock.setTimeoutHours(1);
  feedAt(clock, 1, TRUE_NOW + 10, TRUE_NOW, MONO0);   // trusted claims the clock
  ASSERT_EQ(clock.getSourceState(), MeshClockSync::SRC_TRUSTED);
  // Just under the timeout: still trusted, mesh stays silent.
  clock.loop(&fs, MONO0 + 3600UL * 1000UL - 1);
  EXPECT_EQ(clock.getSourceState(), MeshClockSync::SRC_TRUSTED);
  // Past the timeout with all pinned keys silent: back to mesh, which may step.
  clock.loop(&fs, MONO0 + 3600UL * 1000UL + 1);
  EXPECT_EQ(clock.getSourceState(), MeshClockSync::SRC_MESH);
  for (int i = 0; i < 3; i++) feedAt(clock, 10 + i, TRUE_NOW + 5000, TRUE_NOW, MONO0 + 3600UL * 1000UL + 100 + i);
  EXPECT_EQ(set_calls, 1u);
  EXPECT_EQ(set_epoch, TRUE_NOW + 5000);
}

TEST_F(ClockTest, AutoOneTrustedGoingSilentDoesNotFailOver) {
  clock.setEnabled(true);
  clock.setMode(MeshClockSync::MODE_AUTO);
  addTrusted(clock, 1);
  addTrusted(clock, 2);
  clock.setTimeoutHours(1);
  feedAt(clock, 1, TRUE_NOW + 10, TRUE_NOW, MONO0);
  feedAt(clock, 2, TRUE_NOW + 10, TRUE_NOW, MONO0 + 1000);   // both claim the clock
  ASSERT_EQ(clock.getSourceState(), MeshClockSync::SRC_TRUSTED);
  // Only key 1 keeps advertising; key 2 goes silent indefinitely. The node
  // must stay on trusted and never fail over while key 1 is heard.
  for (int round = 0; round < 5; round++) {
    const uint32_t mono = MONO0 + 1000 + (uint32_t)round * 3600UL * 1000UL;
    clock.loop(&fs, mono);
    EXPECT_EQ(clock.getSourceState(), MeshClockSync::SRC_TRUSTED);
    const uint32_t local = TRUE_NOW + (uint32_t)round * 3600UL;
    feedAt(clock, 1, local + 10, local, mono + 500);   // newer advert each round (replay guard)
    EXPECT_EQ(clock.getSourceState(), MeshClockSync::SRC_TRUSTED);
  }
  EXPECT_EQ(set_calls, 0u);   // always in sync, never stepped
}

TEST_F(ClockTest, StatsRecordedOnNoConsensus) {
  clock.setEnabled(true);
  clock.setSlots(3, 2);
  // All three disagree: no consensus, but the stats describe this batch.
  feedAt(clock, 1, TRUE_NOW, WRONG_NOW, MONO0);
  feedAt(clock, 2, TRUE_NOW + 100000, WRONG_NOW, MONO0 + 1);
  feedAt(clock, 3, TRUE_NOW + 200000, WRONG_NOW, MONO0 + 2);
  EXPECT_EQ(clock.getLastResult(), MeshClockSync::NO_CONSENSUS);
  EXPECT_TRUE(clock.hasMeshStats());
  EXPECT_EQ(clock.getMeshMedianDelta(), (int32_t)(TRUE_NOW + 100000 - WRONG_NOW));
  EXPECT_EQ(clock.getMeshMinDelta(), (int32_t)(TRUE_NOW - WRONG_NOW));
  EXPECT_EQ(clock.getMeshMaxDelta(), (int32_t)(TRUE_NOW + 200000 - WRONG_NOW));
  EXPECT_EQ(clock.getMeshInliers(), 1);   // only the median itself
  char reply[CLI_REPLY_MAX];
  meshClockCLI(clock, NOW_TEXT, "stats", reply);
  EXPECT_STREQ(reply, "median=+100100000s range=+100000000s/+100200000s inliers=1");
}

TEST_F(ClockTest, StatsNoneBeforeAnyBatch) {
  char reply[CLI_REPLY_MAX];
  meshClockCLI(clock, NOW_TEXT, "stats", reply);
  EXPECT_STREQ(reply, "none");
  clock.setEnabled(true);
  clock.setMode(MeshClockSync::MODE_TRUSTED);
  addTrusted(clock, 1);
  feedAt(clock, 1, TRUE_NOW + 10, TRUE_NOW, MONO0);   // trusted only, no mesh batch
  meshClockCLI(clock, NOW_TEXT, "stats", reply);
  EXPECT_STREQ(reply, "none");
}

TEST_F(ClockTest, MetaConfigChangesClearTrustedAndResetSource) {
  clock.setEnabled(true);
  clock.setMode(MeshClockSync::MODE_AUTO);
  addTrusted(clock, 1);
  feedAt(clock, 1, TRUE_NOW + 10, TRUE_NOW, MONO0);
  ASSERT_EQ(clock.getSourceState(), MeshClockSync::SRC_TRUSTED);
  // Removing the key must stop it deciding and drop back to mesh state.
  clock.delTrustedKey(0);
  EXPECT_EQ(clock.getSourceState(), MeshClockSync::SRC_MESH);
  feedAt(clock, 1, TRUE_NOW + 5000, TRUE_NOW, MONO0 + 1000);
  EXPECT_EQ(set_calls, 0u) << "a removed key must never decide as trusted";
  EXPECT_EQ(clock.getSampleCount(), 1);   // it is just a mesh sample now
  // Changing the timeout also resets the source state.
  addTrusted(clock, 1);
  feedAt(clock, 1, TRUE_NOW + 10, TRUE_NOW, MONO0 + 2000);
  ASSERT_EQ(clock.getSourceState(), MeshClockSync::SRC_TRUSTED);
  clock.setTimeoutHours(48);
  EXPECT_EQ(clock.getSourceState(), MeshClockSync::SRC_MESH);
}

TEST_F(ClockTest, TrustedRoundTrips) {
  clock.setEnabled(true);
  clock.setMode(MeshClockSync::MODE_AUTO);
  clock.setTimeoutHours(36);
  addTrusted(clock, 1);
  addTrusted(clock, 2);
  flushSave();
  MeshClockSync loaded;
  loaded.begin(&fs);
  EXPECT_EQ(loaded.getMode(), MeshClockSync::MODE_AUTO);
  EXPECT_EQ(loaded.getTimeoutHours(), 36);
  ASSERT_EQ(loaded.getTrustedCount(), 2);
  uint8_t key[PUB_KEY_SIZE];
  makeKey(key, 1);
  EXPECT_EQ(memcmp(loaded.getTrustedKey(0), key, PUB_KEY_SIZE), 0);
  makeKey(key, 2);
  EXPECT_EQ(memcmp(loaded.getTrustedKey(1), key, PUB_KEY_SIZE), 0);
}

TEST_F(ClockTest, V2ConfigMigratesToMeshDefaults) {
  // Hand-craft a v2 record (enabled plus knobs, no mode/timeout/list).
  std::vector<uint8_t> rec = { 2, 1, 15, 10, 0, 0, 0, 0, 0, 0 };
  // tolerance 300 (0x012c LE), min_diff 200 (0xc8) at offsets 4..7
  rec[4] = 0x2C; rec[5] = 0x01; rec[6] = 0xC8; rec[7] = 0x00;
  uint16_t crc = crc16_ccitt(rec.data(), 8);
  memcpy(&rec[8], &crc, 2);
  fs.files[MESHCLOCK_CFG_FILE] = rec;
  clock.begin(&fs);
  EXPECT_TRUE(clock.isEnabled());
  EXPECT_EQ(clock.getSlots(), 15);
  EXPECT_EQ(clock.getMinAgree(), 10);
  EXPECT_EQ(clock.getToleranceSecs(), 300);
  EXPECT_EQ(clock.getMinDiffSecs(), 200);
  EXPECT_EQ(clock.getMode(), MeshClockSync::MODE_MESH);
  EXPECT_EQ(clock.getTimeoutHours(), MESHCLOCK_TIMEOUT_HOURS);
  EXPECT_EQ(clock.getTrustedCount(), 0);
  flushSave();   // the migration save writes v3
  ASSERT_EQ(fs.files[MESHCLOCK_CFG_FILE].size(), 110u);
  EXPECT_EQ(fs.files[MESHCLOCK_CFG_FILE][0], MESHCLOCK_CFG_VERSION);
  MeshClockSync loaded;
  loaded.begin(&fs);
  EXPECT_EQ(loaded.getSlots(), 15);
  EXPECT_EQ(loaded.getMode(), MeshClockSync::MODE_MESH);
}

TEST_F(ClockTest, CliModeAndTimeout) {
  char reply[CLI_REPLY_MAX];
  meshClockCLI(clock, NOW_TEXT, "mode trusted", reply);
  EXPECT_STREQ(reply, "OK - mesh clock mode trusted");
  EXPECT_EQ(clock.getMode(), MeshClockSync::MODE_TRUSTED);
  meshClockCLI(clock, NOW_TEXT, "mode banana", reply);
  EXPECT_STREQ(reply, "Err - clock mesh takes on|off|slots|tolerance|mode|timeout|trusted|stats");
  meshClockCLI(clock, NOW_TEXT, "timeout 36", reply);
  EXPECT_STREQ(reply, "OK - mesh clock timeout 36h");
  EXPECT_EQ(clock.getTimeoutHours(), 36);
  meshClockCLI(clock, NOW_TEXT, "timeout 0", reply);
  EXPECT_STREQ(reply, "Err - timeout must be 1..168 hours");
  meshClockCLI(clock, NOW_TEXT, "timeout 169", reply);
  EXPECT_STREQ(reply, "Err - timeout must be 1..168 hours");
  meshClockCLI(clock, NOW_TEXT, "timeout banana", reply);
  EXPECT_STREQ(reply, "Err - clock mesh takes on|off|slots|tolerance|mode|timeout|trusted|stats");
  EXPECT_EQ(clock.getTimeoutHours(), 36);   // nothing applied on a bad value
  meshClockCLI(clock, NOW_TEXT, "", reply);
  EXPECT_STREQ(reply, "off mode=trusted src=none slots=22/33 tol=60/60 timeout=36h now=2026-11-01T14:05:00Z");
}

TEST_F(ClockTest, CliTrustedListAddDelClear) {
  char reply[CLI_REPLY_MAX];
  meshClockCLI(clock, NOW_TEXT, "trusted list", reply);
  EXPECT_STREQ(reply, "no trusted keys");
  uint8_t key[PUB_KEY_SIZE];
  char hex[65];
  for (int id = 1; id <= 3; id++) {
    makeKey(key, id);
    for (int b = 0; b < PUB_KEY_SIZE; b++) snprintf(hex + b * 2, 3, "%02x", key[b]);
    char cmd[96];
    snprintf(cmd, sizeof(cmd), "trusted add %s", hex);
    meshClockCLI(clock, NOW_TEXT, cmd, reply);
    EXPECT_STREQ(reply, "OK - mesh clock trusted added");
  }
  EXPECT_EQ(clock.getTrustedCount(), 3);
  // Duplicate and full list are refused whole.
  makeKey(key, 1);
  for (int b = 0; b < PUB_KEY_SIZE; b++) snprintf(hex + b * 2, 3, "%02x", key[b]);
  char cmd[96];
  snprintf(cmd, sizeof(cmd), "trusted add %s", hex);
  meshClockCLI(clock, NOW_TEXT, cmd, reply);
  EXPECT_STREQ(reply, "Err - trusted key already present");
  makeKey(key, 4);
  for (int b = 0; b < PUB_KEY_SIZE; b++) snprintf(hex + b * 2, 3, "%02x", key[b]);
  snprintf(cmd, sizeof(cmd), "trusted add %s", hex);
  meshClockCLI(clock, NOW_TEXT, cmd, reply);
  EXPECT_STREQ(reply, "Err - trusted list is full");
  // Bad hex.
  meshClockCLI(clock, NOW_TEXT, "trusted add xyz", reply);
  EXPECT_STREQ(reply, "Err - pubkey must be 64 hex chars");
  // List paginates: 66 chars per entry, only two fit one reply.
  meshClockCLI(clock, NOW_TEXT, "trusted list", reply);
  EXPECT_NE(strstr(reply, "; next=2"), nullptr) << reply;
  EXPECT_LT(strlen(reply), (size_t)CLI_REPLY_MAX);
  char expected[160];
  makeKey(key, 1);
  char hex1[65];
  for (int b = 0; b < PUB_KEY_SIZE; b++) snprintf(hex1 + b * 2, 3, "%02x", key[b]);
  makeKey(key, 2);
  char hex2[65];
  for (int b = 0; b < PUB_KEY_SIZE; b++) snprintf(hex2 + b * 2, 3, "%02x", key[b]);
  snprintf(expected, sizeof(expected), "0:%s 1:%s; next=2", hex1, hex2);
  EXPECT_STREQ(reply, expected);
  meshClockCLI(clock, NOW_TEXT, "trusted list 2", reply);
  makeKey(key, 3);
  char hex3[65];
  for (int b = 0; b < PUB_KEY_SIZE; b++) snprintf(hex3 + b * 2, 3, "%02x", key[b]);
  snprintf(expected, sizeof(expected), "2:%s", hex3);
  EXPECT_STREQ(reply, expected);
  meshClockCLI(clock, NOW_TEXT, "trusted list 3", reply);
  EXPECT_STREQ(reply, "Err - start index 3 is past the last trusted key (2)");
  // Delete shifts, clear empties.
  meshClockCLI(clock, NOW_TEXT, "trusted del 0", reply);
  EXPECT_STREQ(reply, "OK - mesh clock trusted deleted 0");
  EXPECT_EQ(clock.getTrustedCount(), 2);
  makeKey(key, 2);
  EXPECT_EQ(memcmp(clock.getTrustedKey(0), key, PUB_KEY_SIZE), 0);
  meshClockCLI(clock, NOW_TEXT, "trusted del 9", reply);
  EXPECT_STREQ(reply, "Err - trusted index must be 0..1");
  meshClockCLI(clock, NOW_TEXT, "trusted clear", reply);
  EXPECT_STREQ(reply, "OK - mesh clock trusted cleared");
  EXPECT_EQ(clock.getTrustedCount(), 0);
  meshClockCLI(clock, NOW_TEXT, "trusted list", reply);
  EXPECT_STREQ(reply, "no trusted keys");
}

TEST_F(ClockTest, CliStatusTrustedExample) {
  clock.setEnabled(true);
  clock.setMode(MeshClockSync::MODE_AUTO);
  addTrusted(clock, 1);
  feedAt(clock, 1, TRUE_NOW + 4, TRUE_NOW, MONO0);   // in-sync trusted advert
  char reply[CLI_REPLY_MAX];
  meshClockCLI(clock, NOW_TEXT, "", reply);
  EXPECT_STREQ(reply, "on mode=auto src=trusted samples=0/33 last=in-sync(4s) slots=22/33 tol=60/60 timeout=72h now=2026-11-01T14:05:00Z");
}

int main(int argc, char **argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
