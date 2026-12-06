// MeshClockSync.cpp, see MeshClockSync.h for the design overview and
// MESHCLOCK.md for the user manual.

#include "MeshClockSync.h"
#include "BuildEpoch.h"
#include "CliUtil.h"

#include <stddef.h>

// Fingerprint: 4 bytes sampled from the advert pubkey at fixed offsets clear of
// the vanity zones at both ends. This is deliberately a private copy, not shared
// with AdvertRateLimiter: keeping clock sync self-contained is what makes it
// deletable if upstream adds its own clock feature. A 4-byte collision just
// drops the second key's vote for one batch (rare; accepted rather than widening
// the fingerprint and spending RAM).
static const uint8_t MESHCLOCK_KEY_OFFSETS[4] = { 8, 14, 20, 26 };

// Strict plausibility floor: an advert timestamp before this firmware's build
// timestamp cannot contribute a vote. buildEpoch() interprets the compiler's
// local __DATE__/__TIME__ as UTC; no grace is subtracted, so earlier timestamps
// are always refused.
uint32_t MeshClockSync::buildFloor() {
  return meshclock::buildEpoch();
}

MeshClockSync::MeshClockSync() {
  reset();
}

// The knob pair must satisfy the same rule the compile-time defaults do:
// quorum within [2, slots], batch size within the array the samples are sized
// for. One definition, shared by the setters, the CLI and the loader, so a
// value no route can produce is a value no route can apply.
static bool validSlots(uint8_t slots, uint8_t min_agree) {
  if (slots < MESHCLOCK_SLOTS_MIN || slots > MESHCLOCK_SLOTS) return false;
  if (min_agree < 2 || min_agree > slots) return false;
  return true;
}

// Zero tolerance would deadlock consensus outright (no advert ever lands
// within zero seconds of another), so it is the one value refused; the
// deadband has no such floor, 0 means the clock always steps.
static bool validTolerance(uint16_t tolerance) {
  return tolerance >= 1;
}

static bool validTimeout(uint16_t hours) {
  return hours >= MESHCLOCK_TIMEOUT_MIN_HOURS && hours <= MESHCLOCK_TIMEOUT_MAX_HOURS;
}

static bool validMode(uint8_t mode) {
  return mode <= (uint8_t)MeshClockSync::MODE_AUTO;
}

// Shared decision math over predicted "now" candidates: median (not mean, so
// a minority of wrong clocks cannot drag the result), inlier count (answers
// "is there a cluster?" without a standard deviation an extreme value would
// inflate) and the min/max/median deltas against the node clock. The batch
// lifecycle stays with the callers (mesh fills to slots, trusted is
// latest-per-key); this is deliberately the only shared part.
struct MeshClockEval {
  uint32_t median;
  int inliers;
  int32_t median_delta;
  int32_t min_delta;
  int32_t max_delta;
};

static void evalCandidates(const uint32_t* cand, int n, uint32_t local_now,
                           uint16_t tolerance, MeshClockEval& out) {
  uint32_t sorted[MESHCLOCK_SLOTS];
  memcpy(sorted, cand, n * sizeof(uint32_t));
  for (int i = 1; i < n; i++) {   // small insertion sort
    uint32_t v = sorted[i];
    int j = i - 1;
    while (j >= 0 && sorted[j] > v) { sorted[j + 1] = sorted[j]; j--; }
    sorted[j + 1] = v;
  }
  out.median = sorted[n / 2];   // odd count: the middle value; even: the upper-middle

  out.inliers = 0;
  out.min_delta = (int32_t)(cand[0] - local_now);
  out.max_delta = out.min_delta;
  for (int i = 0; i < n; i++) {
    const uint32_t d = cand[i] > out.median ? cand[i] - out.median : out.median - cand[i];
    if (d <= tolerance) out.inliers++;
    const int32_t delta = (int32_t)(cand[i] - local_now);   // exact within ±68 years
    if (delta < out.min_delta) out.min_delta = delta;
    if (delta > out.max_delta) out.max_delta = delta;
  }
  out.median_delta = (int32_t)(out.median - local_now);
}

// The state a fresh node starts in: disabled, empty batch, no decision yet,
// knobs at the compile-time defaults. One definition, so construction and
// reload cannot drift apart.
void MeshClockSync::reset() {
  memset(samples, 0, sizeof(samples));
  memset(trusted_samples, 0, sizeof(trusted_samples));
  memset(trusted_keys, 0, sizeof(trusted_keys));
  memset(replay_high, 0, sizeof(replay_high));
  memset(replay_heard, 0, sizeof(replay_heard));
  memset(trusted_recent_mono, 0, sizeof(trusted_recent_mono));
  memset(trusted_recent, 0, sizeof(trusted_recent));
  count = 0;
  enabled = false;
  mode = MODE_MESH;
  timeout_hours = MESHCLOCK_TIMEOUT_HOURS;
  trusted_count = 0;
  src_state = SRC_MESH;
  trusted_heard = false;
  last_trusted_mono = 0;
  first_trusted_mono = 0;
  last_mono_ms = 0;
  slots = MESHCLOCK_SLOTS;
  min_agree = MESHCLOCK_MIN_AGREE;
  tolerance = MESHCLOCK_TOLERANCE_SECS;
  min_diff = MESHCLOCK_MIN_DIFF_SECS;
  last_result = IDLE;
  last_delta = 0;
  stats_has = false;
  stats_median_delta = 0;
  stats_min_delta = 0;
  stats_max_delta = 0;
  stats_inliers = 0;
  save_flag.reset();   // a reset supersedes any edit still waiting to be written
}

void MeshClockSync::begin(FILESYSTEM* fs) {
  load(fs);
}

void MeshClockSync::loop(FILESYSTEM* fs, uint32_t mono_ms) {
  last_mono_ms = mono_ms;
  // Failover is checked here, not in onAdvert(): by definition no trusted
  // advert is arriving to trigger it. Unsigned subtraction is correct across
  // the millis() wrap far below half its period (the maximum timeout is
  // about 7 days against a 49 day wrap).
  if (src_state == SRC_TRUSTED && (uint32_t)(mono_ms - last_trusted_mono) > timeoutMs()) {
    src_state = SRC_FALLBACK;
  }
  if (save_flag.due()) save(fs);
}

void MeshClockSync::setClockFn(void (*fn)(void* ctx, uint32_t epoch), void* ctx) {
  set_fn = fn;
  set_ctx = ctx;
}

void MeshClockSync::setEnabled(bool on) {
  if (enabled == on) return;   // no-op: no dirty write
  enabled = on;
  clear();                     // a stale batch must not survive an off->on toggle
  markDirty();
}

bool MeshClockSync::setSlots(uint8_t new_slots, uint8_t new_min_agree) {
  if (!validSlots(new_slots, new_min_agree)) return false;
  if (slots == new_slots && min_agree == new_min_agree) return true;   // no-op: no dirty write
  slots = new_slots;
  min_agree = new_min_agree;
  clear();   // samples gathered under the old quorum must not decide under the new one
  markDirty();
  return true;
}

bool MeshClockSync::setTolerance(uint16_t new_tolerance, uint16_t new_min_diff) {
  if (!validTolerance(new_tolerance)) return false;
  if (tolerance == new_tolerance && min_diff == new_min_diff) return true;   // no-op
  tolerance = new_tolerance;
  min_diff = new_min_diff;
  clear();   // samples gathered under the old window must not decide under the new one
  markDirty();
  return true;
}

void MeshClockSync::clearTrustedSamples() {
  for (int i = 0; i < MESHCLOCK_TRUSTED_MAX; i++) trusted_samples[i].heard = false;
}

void MeshClockSync::clearTrustedStore() {
  clearTrustedSamples();
  memset(replay_high, 0, sizeof(replay_high));
  memset(replay_heard, 0, sizeof(replay_heard));
}

void MeshClockSync::resetSourceState() {
  src_state = SRC_MESH;
  trusted_heard = false;
  last_trusted_mono = 0;
  first_trusted_mono = 0;
}

bool MeshClockSync::setMode(Mode new_mode) {
  if (mode == new_mode) return true;   // no-op: no dirty write
  mode = new_mode;
  clear();   // samples gathered under the old mode must not decide under the new one
  clearTrustedStore();
  resetSourceState();
  markDirty();
  return true;
}

bool MeshClockSync::setTimeoutHours(uint16_t hours) {
  if (!validTimeout(hours)) return false;
  if (timeout_hours == hours) return true;   // no-op
  timeout_hours = hours;
  clearTrustedStore();
  resetSourceState();
  markDirty();
  return true;
}

bool MeshClockSync::addTrustedKey(const uint8_t* key) {
  for (int i = 0; i < trusted_count; i++) {
    if (memcmp(trusted_keys[i], key, PUB_KEY_SIZE) == 0) return false;   // duplicate
  }
  if (trusted_count >= MESHCLOCK_TRUSTED_MAX) return false;   // full
  memcpy(trusted_keys[trusted_count], key, PUB_KEY_SIZE);
  trusted_count++;
  clearTrustedStore();
  resetSourceState();
  markDirty();
  return true;
}

bool MeshClockSync::delTrustedKey(int idx) {
  if (idx < 0 || idx >= trusted_count) return false;
  for (int i = idx + 1; i < trusted_count; i++) {
    memcpy(trusted_keys[i - 1], trusted_keys[i], PUB_KEY_SIZE);
  }
  trusted_count--;
  memset(trusted_keys[trusted_count], 0, PUB_KEY_SIZE);
  clearTrustedStore();
  resetSourceState();
  markDirty();
  return true;
}

void MeshClockSync::clearTrustedKeys() {
  if (trusted_count == 0) return;   // no-op: no dirty write
  trusted_count = 0;
  memset(trusted_keys, 0, sizeof(trusted_keys));
  clearTrustedStore();
  resetSourceState();
  markDirty();
}

int MeshClockSync::findTrustedKey(const uint8_t* pub_key) const {
  if (mode == MODE_MESH) return -1;   // the list only matters in trusted/auto
  for (int i = 0; i < trusted_count; i++) {
    if (memcmp(trusted_keys[i], pub_key, PUB_KEY_SIZE) == 0) return i;
  }
  return -1;
}

int MeshClockSync::getActiveTrustedCount() const {
  int n = 0;
  for (int i = 0; i < trusted_count; i++) {
    if (trusted_recent[i] &&
        (uint32_t)(last_mono_ms - trusted_recent_mono[i]) <= timeoutMs()) {
      n++;
    }
  }
  return n;
}

// ---------------------------------------------------------------- collection

bool MeshClockSync::hasSource(const uint8_t* fp) const {
  // linear scan: count <= slots (<= MESHCLOCK_SLOTS), so it is cheaper than any
  // index and needs no extra state
  for (int i = 0; i < count; i++) {
    if (memcmp(samples[i].fp, fp, 4) == 0) return true;
  }
  return false;
}

void MeshClockSync::onAdvert(uint32_t advert_ts, const uint8_t* pub_key, uint32_t local_now, uint32_t mono_ms) {
  if (!enabled) return;

  // signed comparison of a modular difference: correct across the 2038 wrap
  if ((int32_t)(advert_ts - buildFloor()) < 0) return;

  last_mono_ms = mono_ms;

  const int tidx = findTrustedKey(pub_key);
  if (tidx >= 0) {
    // Replay guard: flood repeats carry the same timestamp, so anything not
    // newer than the highest seen from this key is a repeat (or a replay).
    if (replay_heard[tidx] && (int32_t)(advert_ts - replay_high[tidx]) <= 0) return;
    replay_heard[tidx] = true;
    replay_high[tidx] = advert_ts;
    if (!trusted_heard) first_trusted_mono = mono_ms;
    trusted_heard = true;
    last_trusted_mono = mono_ms;
    trusted_recent[tidx] = true;
    trusted_recent_mono[tidx] = mono_ms;
    trusted_samples[tidx].offset = advert_ts - local_now;   // uint32 wrap
    trusted_samples[tidx].advert_ts = advert_ts;
    trusted_samples[tidx].mono_ms = mono_ms;
    trusted_samples[tidx].heard = true;

    if (evaluateTrusted(local_now, mono_ms)) return;   // claimed: the advert that reclaimed must not seed the new mesh batch with its stale offset
    if (mode == MODE_TRUSTED) return;   // non-deciding trusted adverts never enter the mesh batch
  } else if (mode == MODE_TRUSTED) {
    return;   // only pinned keys vote in trusted mode
  }

  uint8_t fp[4];
  for (int i = 0; i < 4; i++) fp[i] = pub_key[MESHCLOCK_KEY_OFFSETS[i]];
  if (hasSource(fp)) return;   // one vote per source per batch

  memcpy(samples[count].fp, fp, sizeof(fp));
  samples[count].offset = advert_ts - local_now;   // uint32 wrap
  count++;

  if (count == slots) {
    // While trusted owns the clock the batch still fills and is evaluated for
    // its statistics, but it may not step.
    evaluate(local_now, mode == MODE_MESH || src_state != SRC_TRUSTED);
  }
}

// ---------------------------------------------------------------- decision

void MeshClockSync::evaluate(uint32_t local_now, bool allow_step) {
  // Reconstruct each source's predicted current UTC: local_now + offset. Because
  // the local clock advances at ~real rate even while wrong, local_now now minus
  // local_now at receipt equals the real elapsed time, so every sample predicts
  // the same "now", samples taken hours apart still cluster. That is why no
  // per-sample uptime and no collection window are needed.
  uint32_t cand[MESHCLOCK_SLOTS];
  for (int i = 0; i < count; i++) cand[i] = local_now + samples[i].offset;

  MeshClockEval ev;
  evalCandidates(cand, count, local_now, tolerance, ev);

  // Recorded on every evaluation, before the floor and quorum gates, so the
  // stats command shows the batch that just failed as well as the one that
  // stepped. Silent batches (trusted primary in auto) record here too.
  stats_has = true;
  stats_median_delta = ev.median_delta;
  stats_min_delta = ev.min_delta;
  stats_max_delta = ev.max_delta;
  stats_inliers = ev.inliers;

  if (!allow_step) {   // silent batch while trusted is primary: stats only
    clear();
    return;
  }

  // defensive floor check on the result
  if ((int32_t)(ev.median - buildFloor()) < 0) {
    last_result = NO_CONSENSUS;
    clear();
    return;
  }

  if (ev.inliers < min_agree) {
    last_result = NO_CONSENSUS;
    clear();
    return;
  }

  // deadband vs the node's own clock: a difference of min_diff or less is in
  // sync (the knob is the minimum difference that counts as out of sync, and
  // MESHCLOCK.md says "within 60 s" for the default)
  const uint32_t d = ev.median > local_now ? ev.median - local_now : local_now - ev.median;
  last_delta = ev.median_delta;
  if (d <= min_diff) {
    last_result = IN_SYNC;
    clear();
    return;
  }

  if (set_fn == NULL) {
    // no clock service wired: the decision cannot be carried out, and nothing
    // is claimed either way
    clear();
    return;
  }
  set_fn(set_ctx, ev.median);
  last_result = SET_CLOCK;
  clear();
  clearTrustedSamples();   // any step clears both stores
}

bool MeshClockSync::evaluateTrusted(uint32_t local_now, uint32_t mono_ms) {
  // Active set: pinned keys heard within the timeout of this decision, on the
  // monotonic clock. A sample older than the timeout never decides.
  uint32_t cand[MESHCLOCK_TRUSTED_MAX];
  int active = 0;
  for (int i = 0; i < trusted_count; i++) {
    if (trusted_samples[i].heard &&
        (uint32_t)(mono_ms - trusted_samples[i].mono_ms) <= timeoutMs()) {
      cand[active++] = local_now + trusted_samples[i].offset;
    }
  }
  if (active == 0) return false;

  // A configured key that is neither active nor dead is pending: it has never
  // been heard and the timeout since the first trusted advert has not yet
  // passed. A single active key waits for pending keys instead of stepping
  // alone, so the first advert of a multi-key set cannot outvote the rest;
  // two agreeing active keys are a majority and may decide with one pending.
  // Once every non-active key is dead (heard before and now stale, or never
  // heard a timeout after the first trusted advert) a single active key
  // degrades to single-key trust instead of holding a drifting clock.
  int pending = 0;
  for (int i = 0; i < trusted_count; i++) {
    const bool fresh = trusted_samples[i].heard &&
                       (uint32_t)(mono_ms - trusted_samples[i].mono_ms) <= timeoutMs();
    if (fresh) continue;
    if (replay_heard[i]) continue;   // heard before and now stale: dead
    if (trusted_heard && (uint32_t)(mono_ms - first_trusted_mono) > timeoutMs()) continue;   // never heard, silent a full timeout: dead
    pending++;
  }
  if (active == 1 && pending > 0) return false;   // wait for the pending keys
  // Quorum min(2, active) over the active set: one active key steps alone
  // once no key is pending, two must both agree, three need a majority.
  const int quorum = active < 2 ? active : 2;

  MeshClockEval ev;
  evalCandidates(cand, active, local_now, tolerance, ev);

  if ((int32_t)(ev.median - buildFloor()) < 0) {
    last_result = NO_CONSENSUS;
    return false;
  }
  if (ev.inliers < quorum) {
    last_result = NO_CONSENSUS;
    return false;   // no reclaim: auto stays on the mesh median meanwhile
  }

  const uint32_t d = ev.median > local_now ? ev.median - local_now : local_now - ev.median;
  last_delta = ev.median_delta;
  if (d <= min_diff) {
    last_result = IN_SYNC;
    src_state = SRC_TRUSTED;   // reclaim: trusted owns the clock from here
    clear();   // samples gathered under the old clock must not decide under the new one
    return true;
  }

  if (set_fn == NULL) {
    clear();
    clearTrustedSamples();
    return false;
  }
  set_fn(set_ctx, ev.median);
  last_result = SET_CLOCK;
  src_state = SRC_TRUSTED;
  clear();
  clearTrustedSamples();   // any step clears both stores
  return true;
}

// ---------------------------------------------------------------- persistence

// Format-level validity of a v3 record: version, an enabled flag of 0/1, a
// known mode, the shared knob rules, the timeout range, the trusted count and
// the CRC. Shared by the file validator, the staged-save writeback check and
// load(), so no route can admit a record another refuses.
static bool clockRecordValid(const MeshClockCfg& rec) {
  if (rec.version != MESHCLOCK_CFG_VERSION) return false;
  if (rec.enabled > 1) return false;
  if (!validMode(rec.mode)) return false;
  if (!validSlots(rec.slots, rec.min_agree)) return false;
  if (!validTolerance(rec.tolerance)) return false;
  if (!validTimeout(rec.timeout_hours)) return false;
  if (rec.trusted_count > MESHCLOCK_TRUSTED_MAX) return false;
  return rec.crc == crc16_ccitt((const uint8_t*)&rec, offsetof(MeshClockCfg, crc));
}

// A v2 record (enabled plus knobs only, no mode/timeout/list): the format the
// previous firmware wrote. Still read as a migration source by load(), the
// flag and knobs carry, mode takes mesh, the list is empty and the timeout
// takes the default, and the next save writes v3.
static bool clockRecordValidV2(const MeshClockCfgV2& rec) {
  if (rec.version != 2) return false;
  if (rec.enabled > 1) return false;
  if (!validSlots(rec.slots, rec.min_agree)) return false;
  if (!validTolerance(rec.tolerance)) return false;
  return rec.crc == crc16_ccitt((const uint8_t*)&rec, offsetof(MeshClockCfgV2, crc));
}

// A v1 record (enabled flag only, no knobs): the format the feature shipped
// with. Still read as a last-resort source by load(), the flag carries, the
// knobs take the compile-time defaults, and the next save writes v3, so a
// config written by the shipped firmware is never lost.
struct MeshClockCfgV1 {
  uint8_t  version;   // 1
  uint8_t  enabled;   // 0/1
  uint16_t crc;       // crc16_ccitt over the version + enabled bytes
};
static_assert(sizeof(MeshClockCfgV1) == 4, "clock v1 record must stay 4 bytes");

static bool clockRecordValidV1(const MeshClockCfgV1& rec) {
  if (rec.version != 1) return false;
  if (rec.enabled > 1) return false;
  return rec.crc == crc16_ccitt((const uint8_t*)&rec, offsetof(MeshClockCfgV1, crc));
}

static bool clockWriteFile(File& f, void* ctx) {
  const MeshClockSync& c = *(const MeshClockSync*)ctx;
  MeshClockCfg rec;
  memset(&rec, 0, sizeof(rec));
  rec.version = MESHCLOCK_CFG_VERSION;
  rec.enabled = c.isEnabled() ? 1 : 0;
  rec.mode = (uint8_t)c.getMode();
  rec.slots = (uint8_t)c.getSlots();
  rec.min_agree = (uint8_t)c.getMinAgree();
  rec.tolerance = (uint16_t)c.getToleranceSecs();
  rec.min_diff = (uint16_t)c.getMinDiffSecs();
  rec.timeout_hours = (uint16_t)c.getTimeoutHours();
  rec.trusted_count = (uint8_t)c.getTrustedCount();
  for (int i = 0; i < rec.trusted_count; i++) {
    memcpy(rec.trusted_keys[i], c.getTrustedKey(i), PUB_KEY_SIZE);
  }
  rec.crc = crc16_ccitt((const uint8_t*)&rec, offsetof(MeshClockCfg, crc));
  return f.write((const uint8_t*)&rec, sizeof(rec)) == sizeof(rec);
}

static bool clockValidateFile(File& f, void* ctx) {
  (void)ctx;
  MeshClockCfg rec;
  if (f.read((uint8_t*)&rec, sizeof(rec)) != sizeof(rec)) return false;
  uint8_t extra;
  if (f.read(&extra, 1) != 0) return false;   // record must be exactly sizeof(rec)
  return clockRecordValid(rec);
}

static bool clockValidateFileV2(File& f, void* ctx) {
  (void)ctx;
  MeshClockCfgV2 rec;
  if (f.read((uint8_t*)&rec, sizeof(rec)) != sizeof(rec)) return false;
  uint8_t extra;
  if (f.read(&extra, 1) != 0) return false;   // record must be exactly sizeof(rec)
  return clockRecordValidV2(rec);
}

static bool clockValidateFileV1(File& f, void* ctx) {
  (void)ctx;
  MeshClockCfgV1 rec;
  if (f.read((uint8_t*)&rec, sizeof(rec)) != sizeof(rec)) return false;
  uint8_t extra;
  if (f.read(&extra, 1) != 0) return false;   // record must be exactly sizeof(rec)
  return clockRecordValidV1(rec);
}

// usableFn for the staged save's canonical check only: accepts any format
// this firmware can load (v1, v2 or v3), so an older config is kept as the
// backup of the migration save rather than discarded for being old. The
// readback check for what this firmware writes stays strict (clockValidateFile).
static bool clockValidateFileAnyFormat(File& f, void* ctx) {
  (void)ctx;
  uint8_t ver;
  if (f.read(&ver, 1) != 1) return false;
  if (ver == 1) {
    MeshClockCfgV1 rec;
    rec.version = ver;
    if (f.read(((uint8_t*)&rec) + 1, sizeof(rec) - 1) != sizeof(rec) - 1) return false;
    uint8_t extra;
    if (f.read(&extra, 1) != 0) return false;
    return clockRecordValidV1(rec);
  }
  if (ver == 2) {
    MeshClockCfgV2 rec;
    rec.version = ver;
    if (f.read(((uint8_t*)&rec) + 1, sizeof(rec) - 1) != sizeof(rec) - 1) return false;
    uint8_t extra;
    if (f.read(&extra, 1) != 0) return false;
    return clockRecordValidV2(rec);
  }
  if (ver == MESHCLOCK_CFG_VERSION) {
    MeshClockCfg rec;
    rec.version = ver;
    if (f.read(((uint8_t*)&rec) + 1, sizeof(rec) - 1) != sizeof(rec) - 1) return false;
    uint8_t extra;
    if (f.read(&extra, 1) != 0) return false;
    return clockRecordValid(rec);
  }
  return false;
}

void MeshClockSync::save(FILESYSTEM* fs) {
  // Staged save: scratch file, read back, keep the previous good file as a
  // backup, then promote, the same transaction every persisted config here uses.
  bool ok = saveStaged(fs, MESHCLOCK_CFG_FILE, clockWriteFile, this,
                       clockValidateFile, NULL, clockValidateFileAnyFormat, NULL);
  if (ok) save_flag.clear();
  else save_flag.retryLater();
}

void MeshClockSync::load(FILESYSTEM* fs) {
  reset();   // the file decides everything below; nothing survives from before

  char path[64];
  PersistLoadSource src = chooseConfigToLoad(fs, MESHCLOCK_CFG_FILE, clockValidateFile, NULL,
                                             path, sizeof(path));
  if (src != PERSIST_LOAD_NONE) {
    File file = fsOpenRead(fs, path);
    if (!file) return;

    MeshClockCfg rec;
    const bool ok = file.read((uint8_t*)&rec, sizeof(rec)) == sizeof(rec);
    file.close();
    if (!ok) return;
    if (!clockRecordValid(rec)) return;   // chooseConfigToLoad validated it; re-verify anyway

    enabled = (rec.enabled == 1);
    mode = (Mode)rec.mode;
    slots = rec.slots;
    min_agree = rec.min_agree;
    tolerance = rec.tolerance;
    min_diff = rec.min_diff;
    timeout_hours = rec.timeout_hours;
    trusted_count = rec.trusted_count;
    memcpy(trusted_keys, rec.trusted_keys, sizeof(trusted_keys));

    // Loaded from the backup, so put a good canonical file back at the next
    // opportunity; the backup stays valid meanwhile.
    if (src == PERSIST_LOAD_RECOVERED) markDirty();
    return;
  }

  // No usable v3 record anywhere: migrate a v2 one if it exists. The flag and
  // knobs carry; mode takes mesh, the list is empty and the timeout takes the
  // default (reset() above), and the v2 bytes stay as the migration backup.
  src = chooseConfigToLoad(fs, MESHCLOCK_CFG_FILE, clockValidateFileV2, NULL,
                           path, sizeof(path));
  if (src != PERSIST_LOAD_NONE) {
    File file = fsOpenRead(fs, path);
    if (!file) return;

    MeshClockCfgV2 rec;
    const bool ok = file.read((uint8_t*)&rec, sizeof(rec)) == sizeof(rec);
    file.close();
    if (!ok) return;
    if (!clockRecordValidV2(rec)) return;   // re-verify anyway

    enabled = (rec.enabled == 1);
    slots = rec.slots;
    min_agree = rec.min_agree;
    tolerance = rec.tolerance;
    min_diff = rec.min_diff;
    markDirty();   // nothing was read into mode/timeout/list: reset() holds the defaults
    return;
  }

  // No usable v2 record either: migrate a v1 one if it exists (the format
  // the feature shipped with). The enabled flag carries; the knobs take the
  // compile-time defaults (reset() above), and the v1 bytes stay as the
  // backup of the migrated save.
  src = chooseConfigToLoad(fs, MESHCLOCK_CFG_FILE, clockValidateFileV1, NULL,
                           path, sizeof(path));
  if (src == PERSIST_LOAD_NONE) return;   // nothing usable: keep the defaults
  File file = fsOpenRead(fs, path);
  if (!file) return;

  MeshClockCfgV1 rec;
  const bool ok = file.read((uint8_t*)&rec, sizeof(rec)) == sizeof(rec);
  file.close();
  if (!ok) return;
  if (!clockRecordValidV1(rec)) return;   // re-verify anyway

  enabled = (rec.enabled == 1);
  markDirty();   // nothing was read into the knobs: reset() holds the defaults
}

// ---------------------------------------------------------------- CLI

#define MESHCLOCK_USAGE "Err - clock mesh takes on|off|slots|tolerance|mode|timeout|trusted|stats"

static const char* clockModeName(MeshClockSync::Mode mode) {
  switch (mode) {
    case MeshClockSync::MODE_TRUSTED: return "trusted";
    case MeshClockSync::MODE_AUTO: return "auto";
    default: return "mesh";
  }
}

static const char* clockSrcName(MeshClockSync& c) {
  if (!c.isEnabled()) return "none";
  if (c.getMode() == MeshClockSync::MODE_MESH) return "mesh";
  if (c.getMode() == MeshClockSync::MODE_TRUSTED) {
    return c.getSourceState() == MeshClockSync::SRC_TRUSTED ? "trusted" : "none";
  }
  return c.getSourceState() == MeshClockSync::SRC_TRUSTED ? "trusted" : "mesh";
}

static void clockStatus(MeshClockSync& c, const char* now, char* reply) {
  CliBuf buf(reply, CLI_REPLY_MAX);
  if (c.isEnabled()) {
    buf.add("on mode=%s src=%s trusted=%d samples=%d/%d last=",
            clockModeName(c.getMode()), clockSrcName(c), c.getActiveTrustedCount(),
            c.getSampleCount(), c.getSlots());
    switch (c.getLastResult()) {
      case MeshClockSync::SET_CLOCK:
        buf.add("set(%+lds)", (long)c.getLastDeltaSecs());
        break;
      case MeshClockSync::IN_SYNC: {
        long d = (long)c.getLastDeltaSecs();
        if (d < 0) d = -d;
        buf.add("in-sync(%lds)", d);
        break;
      }
      case MeshClockSync::NO_CONSENSUS:
        buf.add("no-consensus");
        break;
      default:
        buf.add("idle");
        break;
    }
  } else {
    buf.add("off mode=%s src=%s trusted=%d",
            clockModeName(c.getMode()), clockSrcName(c), c.getActiveTrustedCount());
  }
  // One append point: the time and the configured knobs show in both states
  // and cannot drift between them. slots= is quorum over capacity, so it
  // shares the batch-size denominator with samples=.
  buf.add(" slots=%d/%d tol=%d/%d timeout=%dh now=%s", c.getMinAgree(), c.getSlots(),
          c.getToleranceSecs(), c.getMinDiffSecs(), c.getTimeoutHours(), now);
}

static void clockStats(MeshClockSync& c, char* reply) {
  if (!c.hasMeshStats()) {
    strcpy(reply, "none");
    return;
  }
  // Last evaluated mesh batch only, signed deltas throughout: the quorum and
  // tolerance to read it against are already in the status line's slots=/tol=.
  snprintf(reply, CLI_REPLY_MAX, "median=%+lds range=%+lds/%+lds inliers=%d",
           (long)c.getMeshMedianDelta(), (long)c.getMeshMinDelta(),
           (long)c.getMeshMaxDelta(), c.getMeshInliers());
}

// List pinned keys from `start`, following `filter chan list`: entries are
// appended whole, a truncated listing ends with `; next=N` naming the first
// index not shown, and `trusted del` takes an index, so a key cut off by
// truncation must still be reachable.
static void clockTrustedList(MeshClockSync& c, int start, char* reply) {
  const int n = c.getTrustedCount();
  if (n == 0) {
    strcpy(reply, "no trusted keys");
    return;
  }
  if (start >= n) {
    snprintf(reply, CLI_REPLY_MAX, "Err - start index %d is past the last trusted key (%d)",
             start, n - 1);
    return;
  }

  char entry[80];   // "<idx>:<64 hex>", plus a leading space
  // pass 1: the plain listing, so a list that fits is unchanged
  CliBuf buf(reply, CLI_REPLY_MAX);
  int i = start;
  bool complete = true;
  for (; i < n; i++) {
    char hex[PUB_KEY_SIZE * 2 + 1];
    const uint8_t* key = c.getTrustedKey(i);
    for (int b = 0; b < PUB_KEY_SIZE; b++) {
      snprintf(hex + b * 2, 3, "%02x", key[b]);
    }
    snprintf(entry, sizeof(entry), "%s%d:%s", (i > start) ? " " : "", i, hex);
    if ((int)strlen(entry) >= buf.remain()) { complete = false; break; }
    buf.addStr(entry);
  }
  if (complete) return;

  // pass 2: re-list with room held back for the continuation marker
  CliBuf page(reply, CLI_REPLY_MAX);   // includes room held back for "; next=NN" + NUL
  i = start;
  for (; i < n; i++) {
    char hex[PUB_KEY_SIZE * 2 + 1];
    const uint8_t* key = c.getTrustedKey(i);
    for (int b = 0; b < PUB_KEY_SIZE; b++) {
      snprintf(hex + b * 2, 3, "%02x", key[b]);
    }
    snprintf(entry, sizeof(entry), "%s%d:%s", (i > start) ? " " : "", i, hex);
    if ((int)(strlen(entry) + 10) >= page.remain()) break;   // keep room for the marker
    page.addStr(entry);
  }
  page.add("; next=%d", i);   // resume here
}

static void clockTrustedCLI(MeshClockSync& clock, char* p, char* reply) {
  char* sub = nextToken(&p);
  if (sub == NULL) {
    strcpy(reply, MESHCLOCK_USAGE);
    return;
  }
  if (strcmp(sub, "add") == 0) {
    char* tok = nextToken(&p);
    if (tok == NULL) {
      strcpy(reply, MESHCLOCK_USAGE);
      return;
    }
    uint8_t key[PUB_KEY_SIZE];
    if (strlen(tok) != PUB_KEY_SIZE * 2 ||
        cliDecodeHex(tok, strlen(tok), key, sizeof(key)) != PUB_KEY_SIZE) {
      strcpy(reply, "Err - pubkey must be 64 hex chars");
      return;
    }
    if (!cliNoExtra(p, reply, MESHCLOCK_USAGE)) return;
    for (int i = 0; i < clock.getTrustedCount(); i++) {
      if (memcmp(clock.getTrustedKey(i), key, PUB_KEY_SIZE) == 0) {
        strcpy(reply, "Err - trusted key already present");
        return;
      }
    }
    if (clock.getTrustedCount() >= MESHCLOCK_TRUSTED_MAX) {
      strcpy(reply, "Err - trusted list is full");
      return;
    }
    clock.addTrustedKey(key);   // prevalidated above; never claim applied otherwise
    strcpy(reply, "OK - mesh clock trusted added");
  } else if (strcmp(sub, "del") == 0) {
    char* tok = nextToken(&p);
    long idx;
    if (!parseIntRange(tok, 0, 255, &idx)) {
      strcpy(reply, MESHCLOCK_USAGE);
      return;
    }
    if (!cliNoExtra(p, reply, MESHCLOCK_USAGE)) return;
    if (!clock.delTrustedKey((int)idx)) {
      if (clock.getTrustedCount() == 0) {
        strcpy(reply, "Err - no trusted keys");
      } else {
        snprintf(reply, CLI_REPLY_MAX, "Err - trusted index must be 0..%d",
                 clock.getTrustedCount() - 1);
      }
      return;
    }
    snprintf(reply, CLI_REPLY_MAX, "OK - mesh clock trusted deleted %ld", idx);
  } else if (strcmp(sub, "clear") == 0) {
    if (!cliNoExtra(p, reply, MESHCLOCK_USAGE)) return;
    clock.clearTrustedKeys();
    strcpy(reply, "OK - mesh clock trusted cleared");
  } else if (strcmp(sub, "list") == 0) {
    char* tok = nextToken(&p);
    long start = 0;
    if (tok != NULL) {
      if (!parseIntRange(tok, 0, 255, &start)) {
        strcpy(reply, MESHCLOCK_USAGE);
        return;
      }
      if (!cliNoExtra(p, reply, MESHCLOCK_USAGE)) return;
    }
    clockTrustedList(clock, (int)start, reply);
  } else {
    strcpy(reply, MESHCLOCK_USAGE);
  }
}

void meshClockCLI(MeshClockSync& clock, const char* now, const char* command, char* reply) {
  // An oversized command is refused whole rather than acted on as a prefix, and
  // unbalanced quotes are an error rather than a silent misparse.
  char scratch[MAX_PACKET_PAYLOAD + 1];
  if (!cliPrepare(command, scratch, sizeof(scratch), reply)) return;
  char* p = scratch;
  char* cmd = nextToken(&p);

  if (cmd == NULL) {
    if (!cliNoExtra(p, reply, MESHCLOCK_USAGE)) return;
    clockStatus(clock, now, reply);
  } else if (strcmp(cmd, "on") == 0) {
    if (!cliNoExtra(p, reply, MESHCLOCK_USAGE)) return;
    clock.setEnabled(true);
    strcpy(reply, "OK - mesh clock sync on");
  } else if (strcmp(cmd, "off") == 0) {
    if (!cliNoExtra(p, reply, MESHCLOCK_USAGE)) return;
    clock.setEnabled(false);
    strcpy(reply, "OK - mesh clock sync off");
  } else if (strcmp(cmd, "stats") == 0) {
    if (!cliNoExtra(p, reply, MESHCLOCK_USAGE)) return;
    clockStats(clock, reply);
  } else if (strcmp(cmd, "mode") == 0) {
    char* tok = nextToken(&p);
    MeshClockSync::Mode new_mode;
    if (tok != NULL && strcmp(tok, "mesh") == 0) {
      new_mode = MeshClockSync::MODE_MESH;
    } else if (tok != NULL && strcmp(tok, "trusted") == 0) {
      new_mode = MeshClockSync::MODE_TRUSTED;
    } else if (tok != NULL && strcmp(tok, "auto") == 0) {
      new_mode = MeshClockSync::MODE_AUTO;
    } else {
      strcpy(reply, MESHCLOCK_USAGE);
      return;
    }
    if (!cliNoExtra(p, reply, MESHCLOCK_USAGE)) return;
    clock.setMode(new_mode);
    snprintf(reply, CLI_REPLY_MAX, "OK - mesh clock mode %s", clockModeName(new_mode));
  } else if (strcmp(cmd, "timeout") == 0) {
    char* tok = nextToken(&p);
    long hours;
    if (!parseIntRange(tok, MESHCLOCK_TIMEOUT_MIN_HOURS, MESHCLOCK_TIMEOUT_MAX_HOURS, &hours)) {
      if (allDigits(tok)) {
        snprintf(reply, CLI_REPLY_MAX, "Err - timeout must be %d..%d hours",
                 MESHCLOCK_TIMEOUT_MIN_HOURS, MESHCLOCK_TIMEOUT_MAX_HOURS);
      } else {
        strcpy(reply, MESHCLOCK_USAGE);
      }
      return;
    }
    if (!cliNoExtra(p, reply, MESHCLOCK_USAGE)) return;
    clock.setTimeoutHours((uint16_t)hours);   // prevalidated above; never claim applied
    snprintf(reply, CLI_REPLY_MAX, "OK - mesh clock timeout %ldh", hours);
  } else if (strcmp(cmd, "trusted") == 0) {
    clockTrustedCLI(clock, p, reply);
  } else if (strcmp(cmd, "slots") == 0) {
    // `clock mesh slots <slots> <min-agree>`: both values required, applied as
    // a pair or not at all
    char* tok = nextToken(&p);
    long s;
    if (!parseIntRange(tok, MESHCLOCK_SLOTS_MIN, MESHCLOCK_SLOTS, &s)) {
      if (allDigits(tok)) {
        snprintf(reply, CLI_REPLY_MAX, "Err - slots must be %d..%d",
                 MESHCLOCK_SLOTS_MIN, MESHCLOCK_SLOTS);
      } else {
        strcpy(reply, MESHCLOCK_USAGE);
      }
      return;
    }
    tok = nextToken(&p);
    long a;
    if (!parseIntRange(tok, 2, s, &a)) {
      if (allDigits(tok)) {
        snprintf(reply, CLI_REPLY_MAX, "Err - min-agree must be 2..%ld", s);
      } else {
        strcpy(reply, MESHCLOCK_USAGE);
      }
      return;
    }
    if (!cliNoExtra(p, reply, MESHCLOCK_USAGE)) return;
    if (!clock.setSlots((uint8_t)s, (uint8_t)a)) {   // prevalidated above; never claim applied
      snprintf(reply, CLI_REPLY_MAX, "Err - min-agree must be 2..%ld", s);
      return;
    }
    snprintf(reply, CLI_REPLY_MAX, "OK - mesh clock slots %ld/%ld", s, a);
  } else if (strcmp(cmd, "tolerance") == 0) {
    // `clock mesh tolerance <tolerance-s> <min-diff-s>`: both values required
    char* tok = nextToken(&p);
    long t;
    if (!parseIntRange(tok, 1, 65535, &t)) {
      if (allDigits(tok)) {
        strcpy(reply, "Err - tolerance must be 1..65535 seconds");
      } else {
        strcpy(reply, MESHCLOCK_USAGE);
      }
      return;
    }
    tok = nextToken(&p);
    long d;
    if (!parseIntRange(tok, 0, 65535, &d)) {
      if (allDigits(tok)) {
        strcpy(reply, "Err - min-diff must be 0..65535 seconds");
      } else {
        strcpy(reply, MESHCLOCK_USAGE);
      }
      return;
    }
    if (!cliNoExtra(p, reply, MESHCLOCK_USAGE)) return;
    if (!clock.setTolerance((uint16_t)t, (uint16_t)d)) {   // prevalidated above; never claim applied
      strcpy(reply, "Err - tolerance must be 1..65535 seconds");
      return;
    }
    snprintf(reply, CLI_REPLY_MAX, "OK - mesh clock tolerance %ld/%ld", t, d);
  } else {
    strcpy(reply, MESHCLOCK_USAGE);
  }
}
