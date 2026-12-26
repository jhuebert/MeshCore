// Radio2.cpp — second radio preset: config, policy, scheduler and CLI.
// Fork-owned; see RADIO2.md.

#include "Radio2.h"

#include <math.h>
#include <string.h>

#include <Utils.h>

#include "CliUtil.h"
#include "ForkConfig.h"

// ---------------------------------------------------------------- helpers

static const char* actionName(uint8_t a) {
  switch (a) {
    case RADIO2_ACTION_SAME: return "same";
    case RADIO2_ACTION_OTHER: return "other";
    case RADIO2_ACTION_BOTH: return "both";
    case RADIO2_ACTION_DROP: return "drop";
  }
  return "same";
}

static bool actionFromName(const char* s, uint8_t* out) {
  for (uint8_t i = 0; i <= RADIO2_ACTION_DROP; i++) {
    if (strcmp(s, actionName(i)) == 0) { *out = i; return true; }
  }
  return false;
}

static const char* conflictName(Radio2Conflict c) {
  switch (c) {
    case RADIO2_CONFLICT_RXPS: return "radio.rxps";
    case RADIO2_CONFLICT_EXTRA_SF: return "extra.sf";
    case RADIO2_CONFLICT_PRESET: return "preset";
    case RADIO2_CONFLICT_TIMING: return "timing";
    case RADIO2_CONFLICT_SWITCH: return "switch";
    default: return "none";
  }
}

static bool validTuple(float freq, float bw, uint8_t sf, uint8_t cr) {
  if (!isfinite(freq) || !isfinite(bw)) return false;
  return freq >= 150.0f && freq <= 2500.0f &&
         bw >= 7.0f && bw <= 500.0f &&
         sf >= 5 && sf <= 12 && cr >= 5 && cr <= 8;
}

static bool overlaps(const Radio2Profile& a, const Radio2Profile& b) {
  if (a.bw <= 0 || b.bw <= 0) return false;
  // freq is MHz, bandwidth and the guard are kHz.
  return fabsf(a.freq - b.freq) * 1000.0f <
         (a.bw + b.bw) / 2.0f + RADIO2_OVERLAP_GUARD_KHZ;
}

static uint32_t toUs(float v) {
  if (!(v > 0.0f)) return 0;
  if (v > 4000000000.0f) return 0xFFFFFFFFUL;
  return (uint32_t)(v + 0.5f);
}

// Signed variant for bounds, which go negative for pairs too fast to scan:
// the ceiling arithmetic needs the true negative value, not a clamped zero.
static int32_t toUsSigned(float v) {
  if (!(v > -2000000000.0f)) return -2000000000;
  if (v > 2000000000.0f) return 2000000000;
  return (int32_t)(v >= 0.0f ? v + 0.5f : v - 0.5f);
}

static uint32_t preambleSymbols(const Radio2Profile& p) {
  return p.sf <= 8 ? 32 : 16;   // mirrors RadioLibWrapper::preambleLengthForSF()
}

static float symbolUs(const Radio2Profile& p) {
  return ((float)(1UL << p.sf) * 1000.0f) / p.bw;
}

// Visit bounds: a capture window is long enough to latch the sender's preamble,
// and the opposite visit is short enough that the preamble survives to the next
// visit. The bound is signed and evaluated at the given retune estimate.
static void profileTiming(const Radio2Profile& p, float capture_symbols,
                          uint32_t switch_us, uint32_t* capture_us,
                          int32_t* bound_us) {
  float symbol_us = symbolUs(p);
  float capture = capture_symbols * symbol_us;
  float bound = ((float)preambleSymbols(p) - capture_symbols) * symbol_us
                - 2.0f * (float)switch_us - (float)RADIO2_LOOP_MARGIN_US;
  *capture_us = toUs(capture);
  *bound_us = toUsSigned(bound);
}

static uint32_t maxUs(uint32_t a, uint32_t b) { return a > b ? a : b; }
static uint32_t usToMs(uint32_t us) { return (us + 999) / 1000; }

// Floor division by two for possibly negative values (ceiling arithmetic).
static int32_t halfFloor(int32_t v) {
  int64_t x = v;
  return (int32_t)(x >= 0 ? x / 2 : -((-x + 1) / 2));
}

// Symmetric visit lengths. Each visit must lie in its safe interval: at
// least its own capture time, at most the other preset's bound. Callers
// guarantee both intervals are nonempty. Both visits take the shortest common
// safe length, the larger of the two capture times. A shorter visit means more
// visits per preamble, so a packet whose sync word would otherwise fall during
// the other visit still gets another chance to latch. The middle of the
// interval only buys margin below the bound while stretching the scan cycle
// toward the preamble length, which is where real packets are lost. When the
// intervals are disjoint, each visit takes the nearest endpoint, the closest
// duty split that keeps both visits inside their intervals.
static void symmetricVisits(uint32_t primary_capture_us,
                            uint32_t secondary_capture_us,
                            int32_t primary_bound_us,
                            int32_t secondary_bound_us,
                            uint32_t* primary_visit_us,
                            uint32_t* secondary_visit_us) {
  uint32_t overlap_lo = maxUs(primary_capture_us, secondary_capture_us);
  int32_t overlap_hi = primary_bound_us < secondary_bound_us
                           ? primary_bound_us : secondary_bound_us;
  if (overlap_hi >= 0 && overlap_lo <= (uint32_t)overlap_hi) {
    uint32_t visit = overlap_lo;
    *primary_visit_us = visit;
    *secondary_visit_us = visit;
    return;
  }
  if ((int32_t)primary_capture_us > primary_bound_us) {
    // Primary interval sits above the secondary interval.
    *primary_visit_us = primary_capture_us;
    *secondary_visit_us = (uint32_t)primary_bound_us;
  } else {
    *primary_visit_us = (uint32_t)secondary_bound_us;
    *secondary_visit_us = secondary_capture_us;
  }
}

// Longest packet the preset can carry, using MeshCore's maximum on-air length
// (payload + path + header/transport) with an explicit header and payload CRC.
// Once a receive has started the scheduler must not switch away (that
// guarantees a lost packet); this is the upper bound on how long one packet
// may keep the other preset waiting. Low-data-rate optimization is assumed on
// for SF11/12, which over-estimates rather than under-estimates the bound.
static uint32_t profileMaxAirtimeUs(const Radio2Profile& p) {
  static constexpr uint32_t kMaxOnAirBytes = MAX_PACKET_PAYLOAD + MAX_PATH_SIZE + 6;
  float symbol_us = symbolUs(p);
  uint32_t de = p.sf >= 11 ? 1 : 0;
  float num = 8.0f * (float)kMaxOnAirBytes - 4.0f * (float)p.sf + 28.0f + 16.0f;
  float den = 4.0f * (float)(p.sf - 2 * de);
  uint32_t payload_symbols = 8 + (uint32_t)ceilf(num / den) * (uint32_t)p.cr;
  float symbols = (float)preambleSymbols(p) + 4.25f + (float)payload_symbols;
  return toUs(symbols * symbol_us);
}

static uint32_t visitUsFor(const Radio2Timing& t, uint8_t profile) {
  return profile == RADIO_PROFILE_SECONDARY ? t.secondary_visit_us
                                            : t.primary_visit_us;
}

// ---------------------------------------------------------------- lifecycle

Radio2::Radio2(Radio2Device& dev) : device(dev) {
  resetToDefaults();
}

void Radio2::resetToDefaults() {
  memset(&cfg, 0, sizeof(cfg));
  memcpy(cfg.magic, RADIO2_CFG_MAGIC, 4);
  cfg.version = RADIO2_CFG_VERSION;
  cfg.enabled = 0;
  cfg.policy_primary = RADIO2_ACTION_SAME;
  cfg.policy_secondary = RADIO2_ACTION_SAME;
  cfg.advert = RADIO2_ADVERT_PRIMARY;
  memset(&primary, 0, sizeof(primary));
  memset(&secondary, 0, sizeof(secondary));

  active = false;
  paused = false;
  battery_hold = false;
  pending_apply = false;
  pending_apply_at_ms = 0;
  conflict_state = RADIO2_CONFLICT_NONE;
  current = RADIO_PROFILE_PRIMARY;
  phase_end_ms = 0;
  rx_deadline_ms = 0;
  switch_est_us = RADIO2_SWITCH_US;
  switch_failures = 0;

  rx_primary = rx_secondary = tx_primary = tx_secondary = 0;
  both = 0;
  switch_errors = 0;
  save_flag.reset();
}

void Radio2::begin(FILESYSTEM* fs) {
  load(fs);
}

void Radio2::setPrimary(float freq, float bw, uint8_t sf, uint8_t cr) {
  primary.freq = freq;
  primary.bw = bw;
  primary.sf = sf;
  primary.cr = cr;
}

bool Radio2::start(bool rxps_enabled, bool extra_sf_enabled) {
  active = false;
  paused = false;
  pending_apply = false;
  if (!cfg.enabled) {
    conflict_state = RADIO2_CONFLICT_NONE;
    return false;
  }
  if (battery_hold) {
    conflict_state = RADIO2_CONFLICT_NONE;
    return false;
  }
  conflict_state = evaluate(rxps_enabled, extra_sf_enabled);
  if (conflict_state != RADIO2_CONFLICT_NONE) return false;

  active = true;
  current = RADIO_PROFILE_PRIMARY;
  switch_failures = 0;
  scheduleFromNow();
  return true;
}

void Radio2::pauseForPrimaryChange() {
  paused = true;
  rx_deadline_ms = 0;
  if (active && current != RADIO_PROFILE_PRIMARY) {
    switchTo(RADIO_PROFILE_PRIMARY, false);   // loop() retries if busy
  }
}

void Radio2::resumeAfterPrimaryChange(bool rxps_enabled, bool extra_sf_enabled) {
  paused = false;
  if (battery_hold || !cfg.enabled) {
    active = false;
    if (!cfg.enabled) conflict_state = RADIO2_CONFLICT_NONE;
    return;
  }
  conflict_state = evaluate(rxps_enabled, extra_sf_enabled);
  if (conflict_state != RADIO2_CONFLICT_NONE) {
    active = false;
    return;
  }
  if (!active) {
    active = true;
    current = RADIO_PROFILE_PRIMARY;
  }
  switch_failures = 0;
  scheduleFromNow();
}

void Radio2::setBatteryHold(bool hold, bool rxps_enabled, bool extra_sf_enabled) {
  if (battery_hold == hold) return;
  battery_hold = hold;
  rx_deadline_ms = 0;
  if (hold) {
    active = false;
    conflict_state = RADIO2_CONFLICT_NONE;
    return;
  }
  if (paused || !cfg.enabled) {
    active = false;
    if (!cfg.enabled) conflict_state = RADIO2_CONFLICT_NONE;
    return;
  }
  conflict_state = evaluate(rxps_enabled, extra_sf_enabled);
  if (conflict_state != RADIO2_CONFLICT_NONE) {
    active = false;
    return;
  }
  active = true;
  switch_failures = 0;
  scheduleFromNow();
}

// ---------------------------------------------------------------- policy

static bool radio2Crossable(const mesh::Packet* pkt) {
  switch (pkt->getPayloadType()) {
    case PAYLOAD_TYPE_ADVERT:
      return true;
    case PAYLOAD_TYPE_GRP_TXT:
    case PAYLOAD_TYPE_GRP_DATA:
      return pkt->isRouteFlood();
    default:
      return false;
  }
}

Radio2Action Radio2::actionFor(uint8_t origin, const mesh::Packet* pkt) const {
  Radio2Action configured = origin == RADIO_PROFILE_SECONDARY
      ? (Radio2Action)cfg.policy_secondary : (Radio2Action)cfg.policy_primary;
  if (!radio2Crossable(pkt) && configured != RADIO2_ACTION_DROP) {
    return RADIO2_ACTION_SAME;
  }
  return configured;
}

uint8_t Radio2::targetFor(Radio2Action action, uint8_t origin) const {
  switch (action) {
    case RADIO2_ACTION_OTHER: return origin ^ 1;
    case RADIO2_ACTION_SAME:
    case RADIO2_ACTION_BOTH:
    case RADIO2_ACTION_DROP:
    default: return origin;
  }
}

uint8_t Radio2::replyProfile(uint8_t origin) const {
  return origin == RADIO_PROFILE_SECONDARY ? RADIO_PROFILE_SECONDARY
                                           : RADIO_PROFILE_PRIMARY;
}

// ---------------------------------------------------------------- timing

bool Radio2::timing(Radio2Timing* out) const {
  if (out == NULL) return false;
  memset(out, 0, sizeof(*out));
  if (!validTuple(primary.freq, primary.bw, primary.sf, primary.cr)) return false;
  if (!validTuple(secondary.freq, secondary.bw, secondary.sf, secondary.cr)) return false;

  float capture_symbols = device.captureCostSymbols();
  int32_t primary_bound_l, secondary_bound_l;
  profileTiming(primary, capture_symbols, switch_est_us,
                &out->primary_capture_us, &primary_bound_l);
  profileTiming(secondary, capture_symbols, switch_est_us,
                &out->secondary_capture_us, &secondary_bound_l);
  out->primary_bound_us = primary_bound_l > 0 ? (uint32_t)primary_bound_l : 0;
  out->secondary_bound_us = secondary_bound_l > 0 ? (uint32_t)secondary_bound_l : 0;
  out->primary_max_airtime_us = profileMaxAirtimeUs(primary);
  out->secondary_max_airtime_us = profileMaxAirtimeUs(secondary);
  out->switch_learned_us = switch_est_us;

  // Feasibility ceiling: the largest retune estimate at which both safe
  // intervals stay nonempty. Each bound falls by 2 us per us of estimate, so
  // a slack of s us at the learned estimate buys s/2 of headroom.
  int32_t slack_p = primary_bound_l - (int32_t)out->secondary_capture_us;
  int32_t slack_s = secondary_bound_l - (int32_t)out->primary_capture_us;
  int32_t ceiling_p = (int32_t)switch_est_us + halfFloor(slack_p);
  int32_t ceiling_s = (int32_t)switch_est_us + halfFloor(slack_s);
  int32_t ceiling = ceiling_p < ceiling_s ? ceiling_p : ceiling_s;
  out->lossy = ceiling < (int32_t)switch_est_us;
  if (ceiling < 0) return false;

  // Visits use the learned estimate capped at the ceiling: a radio that has
  // learned slower than this pair wants keeps scanning at the ceiling
  // (lossy) instead of oscillating in and out of conflict=timing.
  uint32_t used = (int32_t)switch_est_us > ceiling ? (uint32_t)ceiling : switch_est_us;
  int32_t round_up = 2 * ((int32_t)switch_est_us - (int32_t)used);
  symmetricVisits(out->primary_capture_us, out->secondary_capture_us,
                  primary_bound_l + round_up, secondary_bound_l + round_up,
                  &out->primary_visit_us, &out->secondary_visit_us);
  return true;
}

// Adapt the retune estimate to one measured retune. The bound math needs a
// worst-case retune time, so the estimate tracks the recent upper envelope:
// it jumps immediately to a slower sample, then releases slowly toward
// faster ones. The state is a single bounded integer with a memory of a few
// hundred retunes, so long uptimes cannot accumulate error or drift, and
// micros() wraparound is handled by the caller's unsigned subtraction.
void Radio2::noteRetuneSample(uint32_t sample_us) {
  if (sample_us > RADIO2_SWITCH_SANITY_MAX_US) return;   // a stall, not a retune
  uint32_t q = ((sample_us + RADIO2_SWITCH_QUANTUM_US - 1) /
                RADIO2_SWITCH_QUANTUM_US) *
               RADIO2_SWITCH_QUANTUM_US;
  if (q == 0) q = RADIO2_SWITCH_QUANTUM_US;
  if (q > switch_est_us) {
    switch_est_us = q;
  } else if (q < switch_est_us) {
    switch_est_us -= (switch_est_us - q + RADIO2_SWITCH_DECAY_DIV - 1) /
                     RADIO2_SWITCH_DECAY_DIV;
  }
}

// ---------------------------------------------------------------- scheduler

void Radio2::scheduleFromNow() {
  Radio2Timing t;
  if (!timing(&t)) return;
  rx_deadline_ms = 0;
  phase_end_ms = millis() + usToMs(visitUsFor(t, current));
}

bool Radio2::switchTo(uint8_t profile, bool abort_receive, bool force) {
  if (profile == current && !force) return true;
  if (profile == RADIO_PROFILE_SECONDARY && !cfg.enabled) return false;
  // A complete packet is never abandoned: let core read it first.
  if (device.hasCompletedReceive()) return false;
  // A receive in progress is only abandoned when the caller explicitly asks.
  if (!abort_receive && device.isReceiveInProgress()) return false;

  const Radio2Profile& p = profile == RADIO_PROFILE_PRIMARY ? primary : secondary;
  uint32_t retune_start_us = micros();
  bool retuned = device.retune(p.freq, p.bw, p.sf, p.cr, abort_receive);
  uint32_t sample_us = (uint32_t)(micros() - retune_start_us);
  if (!retuned) {
    switch_failures++;
    switch_errors++;
    if (switch_failures >= RADIO2_MAX_SWITCH_FAILURES) {
      active = false;   // stay primary; a config change re-enables attempts
      conflict_state = RADIO2_CONFLICT_SWITCH;
    }
    return false;
  }
  noteRetuneSample(sample_us);
  switch_failures = 0;
  conflict_state = RADIO2_CONFLICT_NONE;
  current = profile;
  return true;
}

bool Radio2::selectTxProfile(uint8_t profile) {
  // Off (or disabled after failures): only the primary radio is valid. A
  // secondary-target packet falls back to it; while a retune back is pending,
  // wait so nothing is ever transmitted on the wrong preset.
  if (!active || battery_hold) return current == RADIO_PROFILE_PRIMARY;
  // A paused scanner only permits the primary preset: a queued secondary-target
  // packet must not retune the radio away from a temporary primary change.
  if (paused) return current == RADIO_PROFILE_PRIMARY;
  if (current == profile) return true;
  if (device.hasCompletedReceive() || device.isReceiveInProgress()) return false;
  if (!switchTo(profile, false)) return current == profile;   // busy or failed: retry
  scheduleFromNow();
  return true;
}

void Radio2::loop(FILESYSTEM* fs, bool quiet) {
  if (!fork_managed && save_flag.due()) save(fs);

  uint32_t now = millis();

  // The delay lets a remote reply leave on the old preset. A reply that is
  // never acknowledged would hold the queue forever, so bound the quiet wait.
  const int32_t apply_age = (int32_t)(now - pending_apply_at_ms);
  if (pending_apply && apply_age >= 0 &&
      (quiet || apply_age >= (int32_t)RADIO2_APPLY_MAX_QUIET_WAIT_MS)) {
    if (applyPending()) pending_apply = false;
  }

  if (battery_hold) {
    active = false;
    if (current != RADIO_PROFILE_PRIMARY) switchTo(RADIO_PROFILE_PRIMARY, false);
    return;
  }
  if (paused) {
    if (current != RADIO_PROFILE_PRIMARY) switchTo(RADIO_PROFILE_PRIMARY, false);
    return;
  }
  if (!active) {
    // A disabled scanner still has to get the radio back to primary, unless a
    // deferred apply is deliberately waiting for the command reply to go out.
    if (!pending_apply && current != RADIO_PROFILE_PRIMARY) {
      switchTo(RADIO_PROFILE_PRIMARY, false);
    }
    return;
  }
  if (!device.isInRecvMode()) return;        // TX (or idle): never abort it
  if (device.hasCompletedReceive()) return;  // let core read the packet
  if ((int32_t)(now - phase_end_ms) < 0) return;

  Radio2Timing t;
  if (!timing(&t)) {
    active = false;
    conflict_state = RADIO2_CONFLICT_TIMING;
    return;
  }

  // Visit ended: switch to the other preset, identically in both directions.
  // A receive in progress is never abandoned until it has had a full longest
  // packet's airtime on the current preset: switching away mid-packet
  // guarantees its loss, and the bound keeps one stuck receive (a false
  // preamble on noise) from holding the other preset indefinitely.
  const uint8_t other = current == RADIO_PROFILE_SECONDARY
                            ? RADIO_PROFILE_PRIMARY : RADIO_PROFILE_SECONDARY;
  bool abort_receive = false;
  if (device.isReceiveInProgress()) {
    if (rx_deadline_ms == 0) {
      uint32_t max_airtime_us = current == RADIO_PROFILE_SECONDARY
                                    ? t.secondary_max_airtime_us
                                    : t.primary_max_airtime_us;
      rx_deadline_ms = now + usToMs(max_airtime_us) + 1;
    }
    if ((int32_t)(now - rx_deadline_ms) < 0) {
      phase_end_ms = now + 1;
      return;
    }
    abort_receive = true;   // deadline passed: abandon the stuck receive
  } else {
    rx_deadline_ms = 0;
  }
  if (switchTo(other, abort_receive)) {
    // scheduleFromNow() recomputes timing after the retune just measured
    // (an upward attack lands on this switch) and starts the visit clock
    // when the radio actually begins listening on the new preset, matching
    // the dwell the capture and bound formulas describe.
    scheduleFromNow();
  } else if (active) {
    phase_end_ms = now + RADIO2_SWITCH_RETRY_MS;
  }
}

bool Radio2::applyPending() {
  if (battery_hold) {
    pending_apply = false;
    active = false;
    conflict_state = RADIO2_CONFLICT_NONE;
    return true;
  }
  if (!cfg.enabled) {
    active = false;
    conflict_state = RADIO2_CONFLICT_NONE;
    return true;   // the !active branch retunes to primary when quiet
  }
  Radio2Timing t;
  if (!timing(&t)) {
    conflict_state = RADIO2_CONFLICT_TIMING;
    active = false;
    return true;
  }
  conflict_state = RADIO2_CONFLICT_NONE;
  bool was_active = active;
  active = true;
  switch_failures = 0;
  if (current == RADIO_PROFILE_SECONDARY &&
      !switchTo(RADIO_PROFILE_SECONDARY, false, true)) {
    active = was_active;
    return false;   // busy: retry on a later loop pass
  }
  scheduleFromNow();
  return true;
}

uint32_t Radio2::getSleepMs() {
  // A deferred apply is a deadline like any other: without it the MCU may take
  // the stock (30 s) sleep and turn radio2 on/off far later than documented.
  if (pending_apply) {
    int32_t delta = (int32_t)(pending_apply_at_ms - millis());
    if (delta <= 0) return 1;
    return (uint32_t)delta < RADIO2_SLEEP_MAX_MS ? (uint32_t)delta : RADIO2_SLEEP_MAX_MS;
  }
  if (!active || paused || battery_hold) {
    // Nothing is being scanned, but a retune back to primary may still be owed
    // (e.g. a disable that landed while a receive was in progress). Wake for
    // it instead of taking the stock sleep with the radio off-home.
    return current != RADIO_PROFILE_PRIMARY ? RADIO2_SWITCH_RETRY_MS : 0;
  }
  if (!device.isInRecvMode() || device.hasCompletedReceive() ||
      device.isReceiveInProgress()) {
    return 1;   // wake soon; never sleep through a packet
  }
  int32_t delta = (int32_t)(phase_end_ms - millis());
  if (delta <= 0) return 1;
  return (uint32_t)delta < RADIO2_SLEEP_MAX_MS ? (uint32_t)delta : RADIO2_SLEEP_MAX_MS;
}

// ---------------------------------------------------------------- counters

void Radio2::noteRx(uint8_t profile) {
  if (profile == RADIO_PROFILE_SECONDARY) rx_secondary++;
  else rx_primary++;
}

void Radio2::noteTx(uint8_t profile) {
  if (profile == RADIO_PROFILE_SECONDARY) tx_secondary++;
  else tx_primary++;
}

// ---------------------------------------------------------------- config

Radio2Conflict Radio2::evaluate(bool rxps_enabled, bool extra_sf_enabled) const {
  if (rxps_enabled) return RADIO2_CONFLICT_RXPS;
  if (extra_sf_enabled) return RADIO2_CONFLICT_EXTRA_SF;
  if (!validTuple(secondary.freq, secondary.bw, secondary.sf, secondary.cr)) {
    return RADIO2_CONFLICT_PRESET;
  }
  if (overlaps(primary, secondary)) return RADIO2_CONFLICT_PRESET;
  Radio2Timing t;
  return timing(&t) ? RADIO2_CONFLICT_NONE : RADIO2_CONFLICT_TIMING;
}

Radio2SetResult Radio2::setPreset(float freq, float bw, uint8_t sf, uint8_t cr) {
  Radio2Profile candidate = { freq, bw, sf, cr };
  if (!validTuple(freq, bw, sf, cr)) return RADIO2_SET_BAD_PRESET;
  if (overlaps(primary, candidate)) return RADIO2_SET_OVERLAP;

  // Validate the pair off to the side: a refused preset leaves the live one
  // byte-for-byte unchanged.
  Radio2Profile saved = secondary;
  secondary = candidate;
  Radio2Timing t;
  bool usable = timing(&t);
  secondary = saved;
  if (!usable) return RADIO2_SET_UNSCANNABLE;

  secondary = candidate;
  cfg.enabled = 1;
  cfg.freq_mhz = freq;
  cfg.bw_khz = bw;
  cfg.sf = sf;
  cfg.cr = cr;
  switch_failures = 0;
  pending_apply = true;
  pending_apply_at_ms = millis() + RADIO2_APPLY_DELAY_MS;
  markDirty();
  return RADIO2_SET_OK;
}

void Radio2::setEnabled(bool on) {
  cfg.enabled = on ? 1 : 0;
  switch_failures = 0;
  pending_apply = true;
  pending_apply_at_ms = millis() + RADIO2_APPLY_DELAY_MS;
  markDirty();
}

void Radio2::setPolicy(uint8_t primary, uint8_t secondary) {
  uint8_t pa = primary <= RADIO2_ACTION_DROP ? primary : RADIO2_ACTION_SAME;
  uint8_t sa = secondary <= RADIO2_ACTION_DROP ? secondary : RADIO2_ACTION_SAME;
  if (cfg.policy_primary == pa && cfg.policy_secondary == sa) return;
  cfg.policy_primary = pa;
  cfg.policy_secondary = sa;
  markDirty();
}

void Radio2::setAdvert(uint8_t advert) {
  uint8_t a = advert == RADIO2_ADVERT_BOTH ? RADIO2_ADVERT_BOTH : RADIO2_ADVERT_PRIMARY;
  if (cfg.advert == a) return;
  cfg.advert = a;
  markDirty();
}

// ---------------------------------------------------------------- persistence

static bool radio2ValidateRecord(const Radio2CfgRecord& rec) {
  if (memcmp(rec.magic, RADIO2_CFG_MAGIC, 4) != 0) return false;
  if (rec.version != RADIO2_CFG_VERSION) return false;
  if (rec.enabled > 1) return false;
  if (rec.policy_primary > RADIO2_ACTION_DROP ||
      rec.policy_secondary > RADIO2_ACTION_DROP) return false;
  if (rec.advert > RADIO2_ADVERT_BOTH) return false;

  bool zero = rec.freq_mhz == 0.0f && rec.bw_khz == 0.0f && rec.sf == 0 && rec.cr == 0;
  if (rec.enabled) {
    return validTuple(rec.freq_mhz, rec.bw_khz, rec.sf, rec.cr);
  }
  return zero || validTuple(rec.freq_mhz, rec.bw_khz, rec.sf, rec.cr);
}

static bool radio2WriteFile(File& f, void* ctx) {
  Radio2& r = *(Radio2*)ctx;
  Radio2CfgRecord rec;
  memset(&rec, 0, sizeof(rec));
  memcpy(rec.magic, RADIO2_CFG_MAGIC, 4);
  rec.version = RADIO2_CFG_VERSION;
  rec.enabled = r.isEnabled() ? 1 : 0;
  rec.policy_primary = r.getPolicyPrimary();
  rec.policy_secondary = r.getPolicySecondary();
  rec.advert = r.getAdvert();
  const Radio2Profile& p = r.getSecondaryProfile();
  rec.freq_mhz = p.freq;
  rec.bw_khz = p.bw;
  rec.sf = p.sf;
  rec.cr = p.cr;

  uint8_t buf[RADIO2_CFG_RECORD_BYTES];
  memcpy(buf, &rec, RADIO2_CFG_PAYLOAD_BYTES);
  uint16_t crc = crc16_ccitt(buf, RADIO2_CFG_PAYLOAD_BYTES);
  memcpy(&buf[RADIO2_CFG_PAYLOAD_BYTES], &crc, 2);
  return f.write(buf, RADIO2_CFG_RECORD_BYTES) == RADIO2_CFG_RECORD_BYTES;
}

static bool radio2ValidateFile(File& f, void* ctx) {
  (void)ctx;
  uint8_t buf[RADIO2_CFG_RECORD_BYTES];
  if (f.read(buf, RADIO2_CFG_RECORD_BYTES) != RADIO2_CFG_RECORD_BYTES) return false;
  uint16_t stored, computed;
  memcpy(&stored, &buf[RADIO2_CFG_PAYLOAD_BYTES], 2);
  computed = crc16_ccitt(buf, RADIO2_CFG_PAYLOAD_BYTES);
  if (stored != computed) return false;
  Radio2CfgRecord rec;
  memcpy(&rec, buf, sizeof(rec));
  return radio2ValidateRecord(rec);
}

void Radio2::save(FILESYSTEM* fs) {
  bool ok = saveStaged(fs, RADIO2_CFG_FILE, radio2WriteFile, this,
                       radio2ValidateFile, NULL, radio2ValidateFile, NULL);
  if (ok) save_flag.clear();
  else save_flag.retryLater();
}

// --- unified fork-store codec (see ForkConfig.h) ---
// Fields: 1 enabled, 2 policy primary, 3 policy secondary, 4 advert,
// 5 sf, 6 cr (all u8), 7 freq MHz and 8 bw kHz (float). Decoding assembles
// the same record the legacy loader validates, then applies it the same way.

bool Radio2::forkWrite(ForkWriter& out) {
  return out.u8f(1, cfg.enabled) &&
         out.u8f(2, cfg.policy_primary) &&
         out.u8f(3, cfg.policy_secondary) &&
         out.u8f(4, cfg.advert) &&
         out.u8f(5, secondary.sf) &&
         out.u8f(6, secondary.cr) &&
         out.floatf(7, secondary.freq) &&
         out.floatf(8, secondary.bw);
}

bool Radio2::forkRead(ForkReader& in, uint32_t endPos, bool apply) {
  Radio2CfgRecord rec;
  memset(&rec, 0, sizeof(rec));
  memcpy(rec.magic, RADIO2_CFG_MAGIC, 4);
  rec.version = RADIO2_CFG_VERSION;
  rec.policy_primary = RADIO2_ACTION_SAME;
  rec.policy_secondary = RADIO2_ACTION_SAME;
  rec.advert = RADIO2_ADVERT_PRIMARY;
  uint16_t id;
  uint16_t len;
  while (in.nextField(endPos, id, len)) {
    switch (id) {
      case 1: if (!in.u8Value(len, rec.enabled)) return false; break;
      case 2: if (!in.u8Value(len, rec.policy_primary)) return false; break;
      case 3: if (!in.u8Value(len, rec.policy_secondary)) return false; break;
      case 4: if (!in.u8Value(len, rec.advert)) return false; break;
      case 5: if (!in.u8Value(len, rec.sf)) return false; break;
      case 6: if (!in.u8Value(len, rec.cr)) return false; break;
      case 7: if (!in.floatValue(len, rec.freq_mhz)) return false; break;
      case 8: if (!in.floatValue(len, rec.bw_khz)) return false; break;
      default: if (!in.skip(len)) return false; break;
    }
  }
  if (in.failed() || !radio2ValidateRecord(rec)) {
    if (apply) resetToDefaults();
    return false;
  }
  if (apply) {
    resetToDefaults();
    applyRecord(rec);
  }
  return true;
}

void Radio2::applyRecord(const Radio2CfgRecord& rec) {
  cfg = rec;
  secondary.freq = rec.freq_mhz;
  secondary.bw = rec.bw_khz;
  secondary.sf = rec.sf;
  secondary.cr = rec.cr;
}

void Radio2::load(FILESYSTEM* fs) {
  resetToDefaults();
  save_flag.reset();

  char path[64];
  PersistLoadSource src = chooseConfigToLoad(fs, RADIO2_CFG_FILE, radio2ValidateFile, NULL,
                                             path, sizeof(path));
  if (src == PERSIST_LOAD_NONE) return;
  File file = fsOpenRead(fs, path);
  if (!file) return;

  uint8_t buf[RADIO2_CFG_RECORD_BYTES];
  if (file.read(buf, RADIO2_CFG_RECORD_BYTES) != RADIO2_CFG_RECORD_BYTES) {
    file.close();
    return;
  }
  file.close();

  uint16_t stored, computed;
  memcpy(&stored, &buf[RADIO2_CFG_PAYLOAD_BYTES], 2);
  computed = crc16_ccitt(buf, RADIO2_CFG_PAYLOAD_BYTES);
  if (stored != computed) return;

  Radio2CfgRecord rec;
  memcpy(&rec, buf, sizeof(rec));
  if (!radio2ValidateRecord(rec)) return;

  applyRecord(rec);

  if (src == PERSIST_LOAD_RECOVERED) markDirty();
}

// ---------------------------------------------------------------- CLI


static void radio2Status(Radio2& r, char* reply) {
  const Radio2Profile& p = r.getSecondaryProfile();
  char preset[40];
  snprintf(preset, sizeof(preset), "%g,%g,%u,%u", p.freq, p.bw, (unsigned)p.sf,
           (unsigned)p.cr);
  if (!r.isEnabled()) {
    snprintf(reply, CLI_REPLY_MAX, "off; preset=%s", preset);
    return;
  }
  if (!r.isScanning()) {
    if (r.isBatteryHeld()) {
      snprintf(reply, CLI_REPLY_MAX, "off; battery; preset=%s", preset);
    } else if (r.hasPendingApply()) {
      snprintf(reply, CLI_REPLY_MAX, "on; apply=pending; at=%s; preset=%s",
               r.currentProfile() == RADIO_PROFILE_SECONDARY ? "radio2" : "primary",
               preset);
    } else if (r.isPaused()) {
      snprintf(reply, CLI_REPLY_MAX, "off; paused; preset=%s", preset);
    } else {
      snprintf(reply, CLI_REPLY_MAX, "off; conflict=%s; preset=%s",
               conflictName(r.conflict()), preset);
    }
    return;
  }

  // Keep this line short: it is cut to CLI_REPLY_MAX, and the preset at the end
  // must survive on long-uptime nodes whose counters have grown digits.
  char line[256];
  CliBuf buf(line, sizeof(line));
  buf.add("on");
  if (r.hasPendingApply()) buf.add("; apply=pending");
  buf.add("; at=%s", r.currentProfile() == RADIO_PROFILE_SECONDARY ? "radio2" : "primary");
  buf.add("; swf=%lu", (unsigned long)r.getSwitchErrors());
  buf.add("; rx=%lu/%lu", (unsigned long)r.getRxPrimary(),
          (unsigned long)r.getRxSecondary());
  buf.add("; tx=%lu/%lu", (unsigned long)r.getTxPrimary(),
          (unsigned long)r.getTxSecondary());
  buf.add("; both=%lu", (unsigned long)r.getBoth());
  buf.add("; preset=%s", preset);
  cliCutReply(reply, CLI_REPLY_MAX, line);
}

static void radio2TimingReply(Radio2& r, char* reply) {
  Radio2Timing t;
  if (!r.timing(&t)) {
    if (t.primary_capture_us == 0 && t.secondary_capture_us == 0) {
      snprintf(reply, CLI_REPLY_MAX, "unusable: no preset configured");
    } else if (t.secondary_capture_us > t.primary_bound_us) {
      snprintf(reply, CLI_REPLY_MAX,
               "unusable: secondary capture %lums > primary-safe %lums",
               (unsigned long)(t.secondary_capture_us / 1000),
               (unsigned long)(t.primary_bound_us / 1000));
    } else {
      snprintf(reply, CLI_REPLY_MAX,
               "unusable: primary capture %lums > secondary-safe %lums",
               (unsigned long)(t.primary_capture_us / 1000),
               (unsigned long)(t.secondary_bound_us / 1000));
    }
    return;
  }
  uint32_t total = t.primary_visit_us + t.secondary_visit_us;
  unsigned pct = total > 0
      ? (unsigned)((uint64_t)t.primary_visit_us * 100 / total) : 50;
  snprintf(reply, CLI_REPLY_MAX,
           "primary=%lums; secondary=%lums; split=%u/%u; switch=%lums%s",
           (unsigned long)(t.primary_visit_us / 1000),
           (unsigned long)(t.secondary_visit_us / 1000), pct, 100 - pct,
           (unsigned long)((t.switch_learned_us + 999) / 1000),
           t.lossy ? "; lossy" : "");
}

static bool parseFloatToken(const char* tok, float* out) {
  if (tok == NULL || tok[0] == 0) return false;
  errno = 0;
  char* end;
  float v = strtof(tok, &end);
  if (end == tok || *end != 0 || errno == ERANGE || !isfinite(v)) return false;
  *out = v;
  return true;
}

static void radio2SetPreset(Radio2& r, const char* tuple, bool rxps_enabled,
                            bool extra_sf_enabled, char* reply) {
  char scratch[48];
  if (!cliCopyCommand(scratch, sizeof(scratch), tuple)) {
    strcpy(reply, cliErrValue);
    return;
  }
  const char* parts[5];
  int n = mesh::Utils::parseTextParts(scratch, parts, 5);
  if (n != 4) {
    strcpy(reply, cliErrValue);
    return;
  }

  float freq, bw;
  long sf, cr;
  if (!parseFloatToken(parts[0], &freq) || !parseFloatToken(parts[1], &bw) ||
      !parseIntRange(parts[2], 5, 12, &sf) || !parseIntRange(parts[3], 5, 8, &cr)) {
    strcpy(reply, cliErrValue);
    return;
  }
  if (rxps_enabled) {
    strcpy(reply, cliErrState);
    return;
  }
  if (extra_sf_enabled) {
    strcpy(reply, cliErrState);
    return;
  }

  switch (r.setPreset(freq, bw, (uint8_t)sf, (uint8_t)cr)) {
    case RADIO2_SET_OK: {
      const Radio2Profile& p = r.getSecondaryProfile();
      snprintf(reply, CLI_REPLY_MAX, "OK - radio2 %g,%g,%u,%u",
               p.freq, p.bw, (unsigned)p.sf, (unsigned)p.cr);
      break;
    }
    case RADIO2_SET_OVERLAP:
      strcpy(reply, cliErrState);
      break;
    case RADIO2_SET_UNSCANNABLE:
      strcpy(reply, cliErrValue);
      break;
    default:
      strcpy(reply, cliErrValue);
      break;
  }
}

void radio2CLI(Radio2& r, bool rxps_enabled, bool extra_sf_enabled,
               const char* command, char* reply) {
  char scratch[128];
  if (!cliPrepare(command, scratch, sizeof(scratch), reply)) return;

  CliCursor args(scratch);
  char* sub = args.next();
  if (sub == NULL || strcmp(sub, "status") == 0) {
    if (!args.noExtra(reply, cliErrUsage)) return;
    radio2Status(r, reply);
    return;
  }
  if (strcmp(sub, "timing") == 0) {
    if (!args.noExtra(reply, cliErrUsage)) return;
    radio2TimingReply(r, reply);
    return;
  }
  if (strcmp(sub, "off") == 0) {
    if (!args.noExtra(reply, cliErrUsage)) return;
    r.setEnabled(false);
    snprintf(reply, CLI_REPLY_MAX, "OK - radio2 off");
    return;
  }
  if (strcmp(sub, "policy") == 0) {
    char* a = args.next();
    if (a == NULL) {
      snprintf(reply, CLI_REPLY_MAX, "> primary=%s,secondary=%s",
               actionName(r.getPolicyPrimary()), actionName(r.getPolicySecondary()));
      return;
    }
    char* b = args.next();
    uint8_t pa, sa;
    if (!actionFromName(a, &pa) || (b != NULL && !actionFromName(b, &sa))) {
      strcpy(reply, cliErrValue);
      return;
    }
    if (b == NULL) sa = pa;
    if (!args.noExtra(reply, cliErrUsage)) return;
    r.setPolicy(pa, sa);
    snprintf(reply, CLI_REPLY_MAX, "OK - radio2 policy primary=%s,secondary=%s",
             actionName(pa), actionName(sa));
    return;
  }
  if (strcmp(sub, "advert") == 0) {
    char* a = args.next();
    if (a == NULL) {
      snprintf(reply, CLI_REPLY_MAX, "> %s",
               r.getAdvert() == RADIO2_ADVERT_BOTH ? "both" : "primary");
      return;
    }
    if (strcmp(a, "primary") != 0 && strcmp(a, "both") != 0) {
      strcpy(reply, cliErrValue);
      return;
    }
    if (!args.noExtra(reply, cliErrUsage)) return;
    r.setAdvert(strcmp(a, "both") == 0 ? RADIO2_ADVERT_BOTH : RADIO2_ADVERT_PRIMARY);
    snprintf(reply, CLI_REPLY_MAX, "OK - radio2 advert %s", a);
    return;
  }

  // Anything else is a preset tuple. nextToken() only split on spaces, so the
  // token still holds the whole comma list. Reject anything after it: a preset
  // command is a complete command line, not a prefix.
  if (!args.noExtra(reply, cliErrUsage)) return;
  radio2SetPreset(r, sub, rxps_enabled, extra_sf_enabled, reply);
}

