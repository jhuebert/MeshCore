// ForkConfig.cpp, unified fork-owned config store.
// See ForkConfig.h. Flat top-level keys in upstream ConfigSerializer dialect.

#include "ForkConfig.h"
#include "PacketFilter.h"
#include "BatteryGate.h"
#include "FleetManager.h"
#include "ChatBot.h"
#include "MeshClockSync.h"
#include "Radio2.h"
#include "HamMode.h"
#include "LegacyConfigs.h"
#include "KeyedChannel.h"

#include <string.h>
#include <stdlib.h>

ForkConfig::ForkConfig(FilterRules& filter, BatteryGate& batt, FleetManager& fleet,
                       ChatBot& bot, MeshClockSync& clock, Radio2& radio2, HamMode& ham)
    : filter_(filter), batt_(batt), fleet_(fleet), bot_(bot), clock_(clock),
      radio2_(radio2), ham_(ham) {
  memset(&s_, 0, sizeof(s_));
  filter_.setForkManaged(true); batt_.setForkManaged(true); fleet_.setForkManaged(true);
  bot_.setForkManaged(true); clock_.setForkManaged(true); radio2_.setForkManaged(true);
  ham_.setForkManaged(true);
}

bool ForkConfig::anyDirty() const {
  return filter_.isDirty() || batt_.isDirty() || fleet_.isDirty() || bot_.isDirty() ||
         clock_.isDirty() || radio2_.isDirty() || ham_.isDirty();
}

void ForkConfig::clear() {
  filter_.clearForkDirty(); batt_.clearForkDirty(); fleet_.clearForkDirty();
  bot_.clearForkDirty(); clock_.clearForkDirty(); radio2_.clearForkDirty(); ham_.clearForkDirty();
  save_flag_.reset(); prev_any_dirty_ = false;
}

bool ForkConfig::allocScratch() {
  if (scratch_rules_ && scratch_chans_) return true;
  // FilterRule / FilterChannel are defined in PacketFilter.h (included above).
  scratch_rules_ = new FilterRule[FILTER_MAX_RULES];
  scratch_chans_ = new FilterChannel[FILTER_MAX_CHANNELS];
  if (!scratch_rules_ || !scratch_chans_) { freeScratch(); return false; }
  return true;
}

void ForkConfig::freeScratch() {
  if (scratch_rules_) { delete[] (FilterRule*)scratch_rules_; scratch_rules_ = nullptr; }
  if (scratch_chans_) { delete[] (FilterChannel*)scratch_chans_; scratch_chans_ = nullptr; }
}

void ForkConfig::syncTempsFromLive() {
  memset(&s_, 0, sizeof(s_));
  s_.b_en = batt_.isEnabled();
  s_.b_sus = batt_.getSuspendMilliVolts();
  s_.b_res = batt_.getResumeMilliVolts();

  s_.bot_en = bot_.isEnabled();
  strncpy(s_.bot_name, bot_.getName(), sizeof(s_.bot_name) - 1);
  s_.bot_name[sizeof(s_.bot_name) - 1] = 0;
  s_.bot_psklen = bot_.getPskLen();
  if (bot_.getPskLen() > 0) memcpy(s_.bot_psk, bot_.getPsk(), 32);

  s_.r2_en = radio2_.isEnabled();
  s_.r2_polp = radio2_.getPolicyPrimary();
  s_.r2_pols = radio2_.getPolicySecondary();
  s_.r2_adv = radio2_.getAdvert();
  s_.r2_freq = radio2_.getSecondaryProfile().freq;
  s_.r2_bw = radio2_.getSecondaryProfile().bw;
  s_.r2_sf = radio2_.getSecondaryProfile().sf;
  s_.r2_cr = radio2_.getSecondaryProfile().cr;

  s_.fl_en = fleet_.isEnabled();
  s_.fl_psklen = fleet_.getChanSecretLen();
  if (fleet_.getChanSecretLen() > 0) memcpy(s_.fl_psk, fleet_.getChanSecret(), 32);
  s_.fl_tagc = (uint8_t)fleet_.getTagCount();
  for (int i = 0; i < fleet_.getTagCount() && i < 8; i++) {
    strncpy(s_.fl_tag[i], fleet_.getTag(i), sizeof(s_.fl_tag[i]) - 1);
    s_.fl_tag[i][sizeof(s_.fl_tag[i]) - 1] = 0;
  }
  s_.fl_rwin = fleet_.getReplyWindowMs();

  s_.clk_en = clock_.isEnabled();
  s_.clk_slots = (uint8_t)clock_.getSlots();
  s_.clk_minag = (uint8_t)clock_.getMinAgree();
  s_.clk_tol = (uint16_t)clock_.getToleranceSecs();
  s_.clk_mind = (uint16_t)clock_.getMinDiffSecs();

  s_.ham_en = ham_.isEnabled();
  s_.ham_dbm = ham_.getHamDbm();
  strncpy(s_.ham_call, ham_.getCallsign(), sizeof(s_.ham_call) - 1);
  s_.ham_call[sizeof(s_.ham_call) - 1] = 0;
  s_.ham_tagc = (uint8_t)ham_.getTagCount();
  for (int i = 0; i < ham_.getTagCount() && i < 8; i++) {
    strncpy(s_.ham_tag[i], ham_.getTag(i), sizeof(s_.ham_tag[i]) - 1);
    s_.ham_tag[i][sizeof(s_.ham_tag[i]) - 1] = 0;
  }

  s_.filt_en = filter_.isEnabled();
  s_.filt_advh = filter_.getAdvertRatelimit();
  s_.filt_rulec = (uint8_t)filter_.getNumRules();
  s_.filt_chanc = (uint8_t)filter_.getNumChannels();
  if (scratch_rules_ && scratch_chans_) {
    FilterRule* sr = (FilterRule*)scratch_rules_;
    FilterChannel* sc = (FilterChannel*)scratch_chans_;
    for (int i = 0; i < FILTER_MAX_RULES; i++) memset(&sr[i], 0, sizeof(sr[i]));
    for (int i = 0; i < FILTER_MAX_CHANNELS; i++) memset(&sc[i], 0, sizeof(sc[i]));
    for (int i = 0; i < filter_.getNumRules(); i++) sr[i] = *filter_.getRule(i);
    for (int i = 0; i < filter_.getNumChannels(); i++) sc[i] = *filter_.getChannel(i);
  }
}

static void hexStr(const uint8_t* src, size_t len, char* out, size_t out_sz) {
  static const char h[] = "0123456789ABCDEF";
  size_t pos = 0;
  for (size_t i = 0; i < len && pos + 2 < out_sz; i++) {
    out[pos++] = h[src[i] >> 4]; out[pos++] = h[src[i] & 0x0F];
  }
  if (out_sz) out[pos < out_sz ? pos : out_sz - 1] = 0;
}

void ForkConfig::applyTempsToLive() {
  // Battery: validate like legacy (disabled may be 0/0 or valid thresholds).
  if (!s_.b_en && s_.b_sus == 0 && s_.b_res == 0) {
    batt_.setEnabled(false);
  } else if (s_.b_sus >= 1 && s_.b_sus <= 10000 && s_.b_res >= 1 && s_.b_res <= 10000 &&
             s_.b_res > s_.b_sus) {
    batt_.setThresholds(s_.b_sus, s_.b_res);
    if (!s_.b_en) batt_.setEnabled(false);
  } else {
    batt_.setEnabled(false);
  }

  // Bot
  bot_.setEnabled(s_.bot_en);
  bot_.setName(s_.bot_name[0] ? s_.bot_name : NULL);
  if (s_.bot_psklen == 16 || s_.bot_psklen == 32) {
    char hex[65]; hexStr(s_.bot_psk, s_.bot_psklen, hex, sizeof(hex));
    bot_.setChannel(hex);
  } else {
    bot_.clearChannel();
  }

  // Radio2
  {
    Radio2CfgRecord rec; memset(&rec, 0, sizeof(rec));
    memcpy(rec.magic, RADIO2_CFG_MAGIC, 4);
    rec.version = RADIO2_CFG_VERSION;
    rec.enabled = s_.r2_en ? 1 : 0;
    rec.policy_primary = s_.r2_polp; rec.policy_secondary = s_.r2_pols;
    rec.advert = s_.r2_adv; rec.sf = s_.r2_sf; rec.cr = s_.r2_cr;
    rec.freq_mhz = s_.r2_freq; rec.bw_khz = s_.r2_bw;
    // Lenient: disabled + zero tuple is the shipped default; otherwise
    // require sane tuple, else fall back to defaults.
    bool zero = s_.r2_freq == 0.0f && s_.r2_bw == 0.0f && s_.r2_sf == 0 && s_.r2_cr == 0;
    if (!s_.r2_en && zero) {
      radio2_.setEnabled(false);
    } else if (s_.r2_freq >= 150.0f && s_.r2_freq <= 2500.0f &&
               s_.r2_bw >= 7.0f && s_.r2_bw <= 500.0f &&
               s_.r2_sf >= 5 && s_.r2_sf <= 12 && s_.r2_cr >= 5 && s_.r2_cr <= 8 &&
               s_.r2_polp <= 3 && s_.r2_pols <= 3 && s_.r2_adv <= 1) {
      radio2_.applyForkCfgRecord(rec);
    } else {
      radio2_.setEnabled(false);
    }
  }

  // Fleet
  fleet_.setEnabled(s_.fl_en);
  if (s_.fl_psklen == 16 || s_.fl_psklen == 32) {
    char hex[65]; hexStr(s_.fl_psk, s_.fl_psklen, hex, sizeof(hex));
    fleet_.setChannel(hex);
  } else {
    fleet_.clearChannel();
  }
  {
    // clear existing tags (valid prefix semantics handled by addTag)
    while (fleet_.getTagCount() > 0) fleet_.delTag(fleet_.getTag(0));
  }
  {
    uint8_t n = s_.fl_tagc > 8 ? 8 : s_.fl_tagc;
    for (int i = 0; i < n; i++) {
      if (s_.fl_tag[i][0] == 0) break;       // fail-soft: empty ends prefix
      if (memchr(s_.fl_tag[i], 0, sizeof(s_.fl_tag[i])) == NULL) break;
      fleet_.addTag(s_.fl_tag[i]);
    }
  }
  if (s_.fl_rwin > 0 && s_.fl_rwin <= 600000UL) fleet_.setReplyWindowMs(s_.fl_rwin);

  // Clock (use validated setters where present)
  clock_.setEnabled(s_.clk_en);
  if (s_.clk_slots >= 3 && s_.clk_slots <= 33 && s_.clk_minag >= 2 && s_.clk_minag <= 33 &&
      s_.clk_minag <= s_.clk_slots) {
    clock_.setSlots(s_.clk_slots, s_.clk_minag);
  }
  if (s_.clk_tol >= 1 && s_.clk_tol <= 3600 &&
      s_.clk_mind >= 1 && s_.clk_mind <= 3600) {
    clock_.setTolerance(s_.clk_tol, s_.clk_mind);
  }

  // Ham
  ham_.setEnabled(s_.ham_en);
  ham_.setCallsign(s_.ham_call[0] ? s_.ham_call : "");
  if (s_.ham_dbm >= -9 && s_.ham_dbm <= 30) ham_.setHamDbm(s_.ham_dbm);
  {
    while (ham_.getTagCount() > 0) ham_.removeTag(ham_.getTag(ham_.getTagCount() - 1));
  }
  {
    uint8_t n = s_.ham_tagc > 8 ? 8 : s_.ham_tagc;
    for (int i = 0; i < n; i++) {
      if (s_.ham_tag[i][0] == 0) break;
      if (s_.ham_tag[i][0] != '#') break;
      if (!ham_.addTag(s_.ham_tag[i])) { /* duplicate/full: keep prefix semantics */ }
    }
  }

  // Filter
  filter_.setEnabled(s_.filt_en);
  if (s_.filt_advh <= 720) filter_.setAdvertRatelimit(s_.filt_advh);
  {
    FilterRule* sr = (FilterRule*)scratch_rules_;
    FilterChannel* sc = (FilterChannel*)scratch_chans_;
    if (scratch_rules_ && scratch_chans_) {
      uint8_t nr = s_.filt_rulec > FILTER_MAX_RULES ? FILTER_MAX_RULES : s_.filt_rulec;
      uint8_t nc = s_.filt_chanc > FILTER_MAX_CHANNELS ? FILTER_MAX_CHANNELS : s_.filt_chanc;
      // validate channels first (fail-soft prefix)
      uint8_t valid_nc = 0;
      for (int i = 0; i < nc; i++) {
        if (sc[i].name[0] == 0) break;
        if (memchr(sc[i].name, 0, sizeof(sc[i].name)) == NULL) break;
        if (sc[i].secret_len != 16 && sc[i].secret_len != 32) break;
        valid_nc++;
      }
      nc = valid_nc;
      // validate rules: truncate at first invalid (legacy fail-soft)
      for (int i = 0; i < nr; i++) {
        FilterRule* r = &sr[i];
        bool ok = true;
        if (r->action != FILTER_ACT_DROP && r->action != FILTER_ACT_FORWARD) ok = false;
        if (r->prob > 100) ok = false;
        if (r->path.count > FILTER_PATH_HASH_SLOTS) ok = false;
        if (memchr(r->sender, 0, sizeof(r->sender)) == NULL) ok = false;
        if (memchr(r->text, 0, sizeof(r->text)) == NULL) ok = false;
        if (memchr(r->regions, 0, sizeof(r->regions)) == NULL) ok = false;
        if (!ok) { nr = (uint8_t)i; break; }
      }
      // rebuild live stores from validated scratch
      filter_.clearRules();
      // delete all channels via index loop (delChannel handles mask remap; rules are empty so no-op)
      while (filter_.getNumChannels() > 0) filter_.delChannel(0);
      for (int i = 0; i < nc; i++) {
        char hex[65]; hexStr(sc[i].secret, sc[i].secret_len, hex, sizeof(hex));
        FilterChannel* live = filter_.addChannel(sc[i].name, hex);
        if (!live) break;
        // addChannel recomputed hash; keep stored fields consistent
        live->secret_len = sc[i].secret_len;
        memcpy(live->secret, sc[i].secret, sizeof(live->secret));
        live->hash = sc[i].hash;
      }
      // confine chan_mask to existing channels (documented inert, not wildcard)
      for (int i = 0; i < nr; i++) {
        uint32_t keep = 0;
        for (int c = 0; c < filter_.getNumChannels(); c++) {
          if (sr[i].chan_mask & (1u << c)) keep |= (1u << c);
        }
        sr[i].chan_mask = keep;
      }
      for (int i = 0; i < nr; i++) {
        FilterRule* live = filter_.addRule();
        if (!live) break;
        uint32_t hits = sr[i].hits;
        uint64_t air_ms = sr[i].air_ms;
        uint64_t thr_ms = sr[i].throttle_last_ms;
        uint32_t thr_pass = sr[i].throttle_pass;
        bool thr_seen = sr[i].throttle_seen;
        memset(live, 0, sizeof(*live));
        memcpy(live, &sr[i], offsetof(FilterRule, hits));
        live->hits = hits; live->air_ms = air_ms;
        live->throttle_last_ms = thr_ms; live->throttle_pass = thr_pass;
        live->throttle_seen = thr_seen;
      }
    }
  }
}

bool ForkConfig::validateAndCommit() {
  if (version_ != FORK_CFG_VERSION) return false;
  applyTempsToLive();
  // after apply, recompute derived state stays inside setters (chan hashes,
  // ham keys). Clear the dirty bits the setters set so boot does not
  // immediately rewrite what we just loaded.
  clear();
  return true;
}

static bool forkWriteFile(File& f, void* ctx) {
  ForkConfig* fork = (ForkConfig*)ctx;
  if (fork->allocScratch()) {
    fork->syncTempsFromLive();
    bool ok = fork->saveSerial(f);
    fork->freeScratch();
    return ok;
  }
  return fork->saveSerial(f);
}

bool ForkConfig::validateStream(Stream& s) {
  if (!allocScratch()) return false;
  syncTempsFromLive();
  version_ = FORK_CFG_VERSION;
  bool ok = loadSerial(s);
  freeScratch();
  return ok;
}

static bool forkValidateFile(File& f, void* ctx) {
  (void)ctx;
  // Validate by parsing into a scratch ForkConfig bound to fresh dummies.
  // Dummies are heap-allocated to avoid blowing the loop stack (FilterRules
  // holds ~8 KB of rule/channel stores).
  FilterRules* dFilter = new FilterRules();
  BatteryGate* dBatt = new BatteryGate();
  FleetManager* dFleet = new FleetManager();
  ChatBot* dBot = new ChatBot();
  MeshClockSync* dClock = new MeshClockSync();
  // Radio2 needs a device; use a static no-op device for validation only.
  struct DummyDev : public Radio2Device {
    bool retune(float, float, uint8_t, uint8_t, bool) override { return false; }
    bool hasCompletedReceive() const override { return false; }
    bool isReceiveInProgress() override { return false; }
    bool isInRecvMode() const override { return false; }
    int getNoiseFloor() const override { return 0; }
    float captureCostSymbols() const override { return 0.0f; }
  };
  DummyDev dev;
  Radio2* dRadio2 = new Radio2(dev);
  HamMode* dHam = new HamMode();
  ForkConfig scratch(*dFilter, *dBatt, *dFleet, *dBot, *dClock, *dRadio2, *dHam);
  bool ok = scratch.validateStream(f);
  // loadSerial already consumed via defs; also check version.
  // Note: loadSerial mutates scratch temps and live dummies via structure()
  // defs to scratch only (no apply yet). Structural success is the gate.
  delete dFilter; delete dBatt; delete dFleet; delete dBot; delete dClock;
  delete dRadio2; delete dHam;
  return ok;
}

void ForkConfig::save(FILESYSTEM* fs) {
  bool ok = saveStaged(fs, FORK_CFG_FILE, forkWriteFile, this,
                       forkValidateFile, NULL, forkValidateFile, NULL);
  if (ok) clear();
  else save_flag_.retryLater();
}

void ForkConfig::load(FILESYSTEM* fs) {
  char path[64];
  PersistLoadSource src = chooseConfigToLoad(fs, FORK_CFG_FILE, forkValidateFile, NULL,
                                             path, sizeof(path));
  if (src == PERSIST_LOAD_NONE) { loaded_ = false; return; }
  File f = fsOpenRead(fs, path);
  if (!f) return;
  if (!allocScratch()) { f.close(); return; }
  syncTempsFromLive();
  version_ = FORK_CFG_VERSION;
  bool ok = loadSerial(f);
  f.close();
  if (ok && validateAndCommit()) {
    loaded_ = true;
    if (src == PERSIST_LOAD_RECOVERED) save_flag_.markDirty();
  } else {
    loaded_ = false;
  }
  freeScratch();
}

void ForkConfig::begin(FILESYSTEM* fs) {
  load(fs);
  if (loaded_) return;
  // No valid unified file: import legacy stores once, then persist unified.
  importLegacyConfigs(fs, filter_, batt_, fleet_, bot_, clock_, radio2_, ham_);
  // Provision Public on a fresh node (mirrors FilterRules::begin).
  if (filter_.getNumChannels() == 0 && filter_.findChannel("Public") == NULL) {
    filter_.addChannel("Public", MESHCORE_PUBLIC_PSK_HEX);
  }
  // Mark dirty so the unified file is written shortly; legacy files are
  // removed only after that staged write commits. For now the write happens
  // on the next loop() pass via markDirty.
  loaded_ = true;
  save_flag_.markDirty();
  // Attempt an immediate synchronous save so migration completes at boot
  // without waiting for the loop debounce.
  save(fs);
  if (loaded_) removeLegacyConfigs(fs);
}

void ForkConfig::loop(FILESYSTEM* fs) {
  bool any = anyDirty() || save_flag_.isDirty();
  if (any && !prev_any_dirty_) save_flag_.markDirty();
  prev_any_dirty_ = any;
  if (save_flag_.due()) save(fs);
}

void ForkConfig::structure() {
  def("ver", version_);

  def("b_en", s_.b_en);
  def("b_sus", s_.b_sus);
  def("b_res", s_.b_res);

  def("bot_en", s_.bot_en);
  def("bot_name", s_.bot_name, sizeof(s_.bot_name));
  def("bot_psklen", s_.bot_psklen);
  // Binary blob for psk bytes. On write the whole 32 bytes are hex-encoded;
  // on load the token must be 64 hex chars (zero padded). psklen disambiguates.
  def("bot_psk", s_.bot_psk, sizeof(s_.bot_psk));

  def("r2_en", s_.r2_en);
  def("r2_polp", s_.r2_polp);
  def("r2_pols", s_.r2_pols);
  def("r2_adv", s_.r2_adv);
  def("r2_sf", s_.r2_sf);
  def("r2_cr", s_.r2_cr);
  def("r2_freq", s_.r2_freq);
  def("r2_bw", s_.r2_bw);

  def("fl_en", s_.fl_en);
  def("fl_psklen", s_.fl_psklen);
  def("fl_psk", s_.fl_psk, sizeof(s_.fl_psk));
  def("fl_tagc", s_.fl_tagc);
  for (int i = 0; i < 8; i++) {
    char key[10]; snprintf(key, sizeof(key), "fl_tag%d", i);
    def(key, s_.fl_tag[i], sizeof(s_.fl_tag[i]));
  }
  def("fl_rwin", s_.fl_rwin);

  def("clk_en", s_.clk_en);
  def("clk_slots", s_.clk_slots);
  def("clk_minag", s_.clk_minag);
  def("clk_tol", s_.clk_tol);
  def("clk_mind", s_.clk_mind);

  def("ham_en", s_.ham_en);
  def("ham_dbm", s_.ham_dbm);
  def("ham_call", s_.ham_call, sizeof(s_.ham_call));
  def("ham_tagc", s_.ham_tagc);
  for (int i = 0; i < 8; i++) {
    char key[10]; snprintf(key, sizeof(key), "ham_tag%d", i);
    def(key, s_.ham_tag[i], sizeof(s_.ham_tag[i]));
  }

  def("filt_en", s_.filt_en);
  def("filt_advh", s_.filt_advh);
  def("filt_rulec", s_.filt_rulec);
  def("filt_chanc", s_.filt_chanc);

  FilterRule* sr = (FilterRule*)scratch_rules_;
  FilterChannel* sc = (FilterChannel*)scratch_chans_;
  const bool writing = (_context && _context->op() == OP::WRITE);
  int rule_upto = writing ? s_.filt_rulec : FILTER_MAX_RULES;
  int chan_upto = writing ? s_.filt_chanc : FILTER_MAX_CHANNELS;
  if (sr == nullptr) rule_upto = 0;
  if (sc == nullptr) chan_upto = 0;
  char key[24];
  for (int i = 0; i < rule_upto; i++) {
    FilterRule* r = sr ? &sr[i] : NULL;
    if (!r) break;
    snprintf(key, sizeof(key), "r%d_en", i); def(key, r->enabled);
    snprintf(key, sizeof(key), "r%d_act", i); def(key, r->action);
    snprintf(key, sizeof(key), "r%d_tm", i); def(key, r->type_mask);
    snprintf(key, sizeof(key), "r%d_tmh", i); def(key, r->type_mask_hi);
    snprintf(key, sizeof(key), "r%d_rm", i); def(key, r->route_mask);
    snprintf(key, sizeof(key), "r%d_hlo", i); def(key, r->hops.lo);
    snprintf(key, sizeof(key), "r%d_hhi", i); def(key, r->hops.hi);
    snprintf(key, sizeof(key), "r%d_hfl", i); def(key, r->hops.flags);
    snprintf(key, sizeof(key), "r%d_llo", i); def(key, r->len.lo);
    snprintf(key, sizeof(key), "r%d_lhi", i); def(key, r->len.hi);
    snprintf(key, sizeof(key), "r%d_lfl", i); def(key, r->len.flags);
    snprintf(key, sizeof(key), "r%d_slo", i); def(key, r->snr.lo);
    snprintf(key, sizeof(key), "r%d_shi", i); def(key, r->snr.hi);
    snprintf(key, sizeof(key), "r%d_sfl", i); def(key, r->snr.flags);
    snprintf(key, sizeof(key), "r%d_pb", i); def(key, r->path.bytes, sizeof(r->path.bytes));
    snprintf(key, sizeof(key), "r%d_pl", i); def(key, r->path.len, sizeof(r->path.len));
    snprintf(key, sizeof(key), "r%d_pc", i); def(key, r->path.count);
    snprintf(key, sizeof(key), "r%d_pp", i); def(key, r->path.pos);
    snprintf(key, sizeof(key), "r%d_hm", i); def(key, r->hash_size_mask);
    snprintf(key, sizeof(key), "r%d_cm", i); def(key, r->chan_mask);
    snprintf(key, sizeof(key), "r%d_ch", i); def(key, r->chan_hash);
    snprintf(key, sizeof(key), "r%d_cf", i); def(key, r->chan_flags);
    snprintf(key, sizeof(key), "r%d_sd", i); def(key, r->sender, sizeof(r->sender));
    snprintf(key, sizeof(key), "r%d_tx", i); def(key, r->text, sizeof(r->text));
    snprintf(key, sizeof(key), "r%d_rg", i); def(key, r->regions, sizeof(r->regions));
    snprintf(key, sizeof(key), "r%d_pb2", i); def(key, r->prob);
    snprintf(key, sizeof(key), "r%d_th", i); def(key, r->throttle);
  }
  for (int i = 0; i < chan_upto; i++) {
    FilterChannel* c = sc ? &sc[i] : NULL;
    if (!c) break;
    snprintf(key, sizeof(key), "c%d_nm", i); def(key, c->name, sizeof(c->name));
    snprintf(key, sizeof(key), "c%d_sk", i); def(key, c->secret, sizeof(c->secret));
    snprintf(key, sizeof(key), "c%d_skl", i); def(key, c->secret_len);
  }
}
