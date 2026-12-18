// SpamScorer.cpp: bounded reference implementation of the SpamGuard-lite
// scorer. The Python prototype used to tune the thresholds and weights has
// the same state layout and integer arithmetic.

#include "SpamScorer.h"

#include <new>
#include <string.h>

namespace {

const uint32_t SPAM_TICK_S = 4;
const uint32_t SPAM_WIN_10M_S = 600;
const uint32_t SPAM_WIN_1H_S = 3600;
const uint16_t SPAM_LINE_WIN_TICKS = 5400;   // 6 h in 4 s ticks
const uint8_t SPAM_FAST_TICKS = 5;           // 20 s in 4 s ticks
const uint8_t SPAM_FAST_FLOOR = 5;
const uint8_t SPAM_SELF_FLOOD = 10;
const uint8_t SPAM_SELF_DENSE_COUNT = 5;
const uint16_t SPAM_SELF_DENSE_TICKS = 225;   // 15 min in 4 s ticks
const uint8_t SPAM_CONV_NAMES = 3;
const uint8_t SPAM_CONV_NEW = 2;
const uint32_t SPAM_CONV_S = 7UL * 86400UL;
const uint16_t SPAM_WARMUP_NAMES = 128;
const uint32_t SPAM_BLOOM_ROTATE_S = 7UL * 86400UL;
const uint8_t SPAM_RATE_FLOOR_10M = 32;
const uint8_t SPAM_HUB_NEW_FLOOR = 6;
const uint8_t SPAM_HUB_RAND_FLOOR = 2;
const uint8_t SPAM_RAND_SCORE_FLOOR = 3;

const uint16_t SPAM_BLOOM_BYTES = 1024;
const uint16_t SPAM_BLOOM_BITS = SPAM_BLOOM_BYTES * 8;   // 8192, power of two
const uint8_t SPAM_BLOOM_K = 3;
const uint16_t SPAM_BLOOM_MASK = SPAM_BLOOM_BITS - 1;

const uint8_t SPAM_SENDER_SETS = 16;
const uint8_t SPAM_SENDER_WAYS = 3;
const uint16_t SPAM_SENDER_TOTAL = SPAM_SENDER_SETS * SPAM_SENDER_WAYS;
const uint8_t SPAM_HUB_SETS = 8;
const uint8_t SPAM_HUB_WAYS = 4;
const uint16_t SPAM_HUB_TOTAL = SPAM_HUB_SETS * SPAM_HUB_WAYS;
const uint8_t SPAM_LINE_SETS = 16;
const uint8_t SPAM_LINE_WAYS = 2;
const uint16_t SPAM_LINE_TOTAL = SPAM_LINE_SETS * SPAM_LINE_WAYS;
const uint8_t SPAM_CONV_MAX = 32;

const uint8_t SPAM_FEATURE_COUNT = 11;
const int16_t SPAM_WEIGHTS_Q8[SPAM_FEATURE_COUNT] = {
  205, 1536, 2304, 1280, 1024, 77, 768, 2304, 128, 461, 614
};

struct SpamSenderEntry {
  uint16_t hash;             // nonzero name hash
  uint16_t last_tick;        // 4 s ticks since boot, low 16 bits
  uint32_t last_line;        // line fingerprint
  uint16_t line_first_tick;  // first copy of last_line, 4 s ticks
  uint16_t dense_first_tick; // start of the current 15 min repeat window
  uint8_t win10;             // decayed message count in 10 min
  uint8_t last_epoch;        // tick wrap counter, 4 s ticks
  uint8_t counts;            // low nibble: line copies, high nibble: fast resends
  uint8_t flags;             // bits 0..2: dense copies, bit 3: fresh name
};

struct SpamHubEntry {
  uint16_t key;              // first hop byte << 8 | on-air channel hash
  uint16_t last_tick;
  uint8_t msgs10;            // decayed counts in 10 min
  uint8_t new10;
  uint8_t rand10;
  uint8_t new1h;
  uint8_t last_epoch;        // tick wrap counter
};

struct SpamLineEntry {
  uint32_t fp;
  uint16_t s1, s2, s3;       // up to three distinct sender hashes
  uint16_t first_tick;       // start of this line's 6 h window
  uint16_t last_tick;
  uint8_t distinct;          // capped 3
  uint8_t new_posts;         // posts by new names
  uint8_t last_epoch;        // tick wrap counter
};

struct SpamConvEntry {
  uint32_t fp;
  uint32_t until_s;
};

struct SpamData {
  uint8_t bloom[2][SPAM_BLOOM_BYTES];
  SpamSenderEntry senders[SPAM_SENDER_TOTAL];
  SpamHubEntry hubs[SPAM_HUB_TOTAL];
  SpamLineEntry lines[SPAM_LINE_TOTAL];
  SpamConvEntry convicted[SPAM_CONV_MAX];
  uint32_t warm_start;
  uint32_t bloom_rotate_at;
  uint16_t learned_names;
  uint8_t bloom_cur;
  uint8_t bloom_rotate_set;
  uint8_t warm_set;
  uint8_t warm_done;
  uint8_t conv_next;
  uint8_t pad[3];
};

// ------------------------------------------------------------------ time

// 4 s ticks with a 16-bit low half plus an 8-bit wrap counter. The 24-bit
// tick wraps after about 776 days, so entries stale for >6 h cannot look
// recent after the old 16-bit (3 day) wrap.
inline uint32_t tickFull(uint32_t now_s) {
  return (now_s / SPAM_TICK_S) & 0x00FFFFFFu;
}
inline uint8_t tickEpoch(uint32_t full) { return (uint8_t)(full >> 16); }
inline uint32_t tickAge(uint32_t now_full, uint8_t epoch, uint16_t tick) {
  uint32_t then = ((uint32_t)epoch << 16) | tick;
  return (now_full - then) & 0x00FFFFFFu;
}

// ------------------------------------------------------------------ hashing

inline uint32_t fnvStep(uint32_t h, uint8_t b) { return (h ^ b) * 0x01000193u; }

uint32_t fnv1a32(const uint8_t* p, size_t n) {
  uint32_t h = 0x811C9DC5u;
  for (size_t i = 0; i < n; i++) h = fnvStep(h, p[i]);
  return h;
}

uint16_t nameHashFrom(uint32_t v) {
  uint16_t h = (uint16_t)((v >> 16) ^ v);
  return h ? h : 1;
}

inline bool asciiUpper(char c) { return c >= 'A' && c <= 'Z'; }
inline bool asciiLower(char c) { return c >= 'a' && c <= 'z'; }
inline bool asciiLetter(char c) { return asciiUpper(c) || asciiLower(c); }
inline bool asciiDigit(char c) { return c >= '0' && c <= '9'; }
inline bool asciiAlnum(char c) { return asciiLetter(c) || asciiDigit(c); }

// ---------------------------------------------------------- name randomness

bool isWordNumber(const char* p, size_t n) {
  size_t i = 0;
  if (i < n && asciiUpper(p[i])) i++;
  size_t lowerStart = i;
  while (i < n && asciiLower(p[i])) i++;
  if (i - lowerStart < 2) return false;
  size_t digitStart = i;
  while (i < n && asciiDigit(p[i])) i++;
  size_t digits = i - digitStart;
  return digits >= 1 && digits <= 4 && i == n;
}

// (?:[A-Z]{1,2}|[A-Z]\d|\d[A-Z])\d{1,2}[A-Z]{1,4}\d? (case-insensitive)
bool isCallsign(const char* p, size_t n) {
  for (int form = 0; form < 4; form++) {
    size_t i = 0;
    bool ok = false;
    if (form == 0) {
      ok = n >= 1 && asciiLetter(p[0]);
      i = ok ? 1 : 0;
    } else if (form == 1) {
      ok = n >= 2 && asciiLetter(p[0]) && asciiLetter(p[1]);
      i = ok ? 2 : 0;
    } else if (form == 2) {
      ok = n >= 2 && asciiLetter(p[0]) && asciiDigit(p[1]);
      i = ok ? 2 : 0;
    } else {
      ok = n >= 2 && asciiDigit(p[0]) && asciiLetter(p[1]);
      i = ok ? 2 : 0;
    }
    if (!ok) continue;
    for (int d1 = 1; d1 <= 2; d1++) {
      size_t j = i;
      size_t cnt = 0;
      while (j < n && asciiDigit(p[j]) && cnt < (size_t)d1) { j++; cnt++; }
      if (cnt != (size_t)d1) continue;
      for (int l1 = 1; l1 <= 4; l1++) {
        size_t k = j;
        cnt = 0;
        while (k < n && asciiLetter(p[k]) && cnt < (size_t)l1) { k++; cnt++; }
        if (cnt != (size_t)l1) continue;
        if (k == n) return true;
        if (k + 1 == n && asciiDigit(p[k])) return true;
      }
    }
  }
  return false;
}

bool allUpperOrLower(const char* p, size_t n) {
  bool has = false, up = true, low = true;
  for (size_t i = 0; i < n; i++) {
    if (!asciiLetter(p[i])) continue;
    has = true;
    if (asciiUpper(p[i])) low = false;
    else up = false;
  }
  return has && (up || low);
}

bool singleTokenAlnum(const char* p, size_t n) {
  if (n < 6 || n > 16) return false;
  for (size_t i = 0; i < n; i++) if (!asciiAlnum(p[i])) return false;
  return true;
}

bool isHex8(const char* p, size_t n) {
  if (n != 8) return false;
  bool upper = true, lower = true;
  for (size_t i = 0; i < n; i++) {
    char c = p[i];
    if (asciiDigit(c)) continue;
    if (c >= 'A' && c <= 'F') lower = false;
    else if (c >= 'a' && c <= 'f') upper = false;
    else return false;
  }
  return upper || lower;
}

bool isLeetWord(const char* p, size_t n) {
  if (n == 0) return false;
  bool hasDigit = false;
  for (size_t i = 0; i < n; i++) {
    if (i > 0 && asciiUpper(p[i])) return false;
    if (asciiDigit(p[i])) hasDigit = true;
  }
  if (!hasDigit) return false;
  char w[192];
  if (n >= sizeof(w)) return false;
  for (size_t i = 0; i < n; i++) {
    char c = p[i];
    if (asciiUpper(c)) c = (char)(c + 32);
    if (c == '0') c = 'o';
    else if (c == '1') c = 'i';
    else if (c == '3') c = 'e';
    else if (c == '4') c = 'a';
    else if (c == '5') c = 's';
    else if (c == '7') c = 't';
    if (!asciiLower(c)) return false;
    w[i] = c;
  }
  int vowels = 0;
  int run = 0, maxRun = 0;
  for (size_t i = 0; i < n; i++) {
    bool vowel = (w[i] == 'a' || w[i] == 'e' || w[i] == 'i' || w[i] == 'o' || w[i] == 'u' || w[i] == 'y');
    if (vowel) { vowels++; run = 0; }
    else { run++; if (run > maxRun) maxRun = run; }
  }
  return vowels * 4 >= (int)n && maxRun <= 3;
}

uint8_t randomNameScore(const char* name, size_t len) {
  char plain[192];
  size_t n = 0;
  for (size_t i = 0; i < len && n < sizeof(plain) - 1; i++) {
    unsigned char c = (unsigned char)name[i];
    if (c < 0x80) plain[n++] = (char)c;
  }
  plain[n] = 0;
  size_t start = 0;
  while (start < n) {
    char c = plain[start];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f') start++;
    else break;
  }
  size_t end = n;
  while (end > start) {
    char c = plain[end - 1];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f') end--;
    else break;
  }
  n = end - start;
  if (n == 0) return 0;
  if (start) memmove(plain, plain + start, n);
  plain[n] = 0;

  bool hasDigit = false, hasAlpha = false, hasUpper = false, hasLower = false;
  for (size_t i = 0; i < n; i++) {
    if (asciiDigit(plain[i])) hasDigit = true;
    if (asciiLetter(plain[i])) hasAlpha = true;
    if (asciiUpper(plain[i])) hasUpper = true;
    if (asciiLower(plain[i])) hasLower = true;
  }
  uint8_t score = 0;
  if (n == 8 && hasDigit && hasAlpha) {
    bool allAlnum = true;
    for (size_t i = 0; i < n; i++) if (!asciiAlnum(plain[i])) { allAlnum = false; break; }
    if (allAlnum) score += 2;
  }
  if (isWordNumber(plain, n)) return 1;
  if (n <= 7 && isCallsign(plain, n) && allUpperOrLower(plain, n)) return 1;
  if (!singleTokenAlnum(plain, n)) return score > 6 ? 6 : score;

  uint8_t cap = 6;
  if (isHex8(plain, n) && hasDigit && (hasUpper || hasLower)) {
    bool hexAlpha = false;
    for (size_t i = 0; i < n; i++) {
      char c = plain[i];
      if ((c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f')) hexAlpha = true;
    }
    if (hexAlpha) cap = 2;
  } else if (score == 0 && !hasDigit && hasAlpha && !hasLower && hasUpper) {
    cap = 2;
  }
  if (isLeetWord(plain, n)) return 1;

  size_t letters = 0, digits = 0;
  char letterBuf[192];
  size_t li = 0;
  for (size_t i = 0; i < n; i++) {
    if (asciiLetter(plain[i])) {
      letters++;
      letterBuf[li++] = asciiUpper(plain[i]) ? 'U' : 'L';
    } else if (asciiDigit(plain[i])) {
      digits++;
    }
  }
  if (letters && digits) score++;
  int classTransitions = 0;
  bool prevDigit = asciiDigit(plain[0]);
  for (size_t i = 1; i < n; i++) {
    bool curDigit = asciiDigit(plain[i]);
    if (curDigit != prevDigit) classTransitions++;
    prevDigit = curDigit;
  }
  if (classTransitions >= 3) score++;
  int vowels = 0, run = 0, maxRun = 0;
  for (size_t i = 0; i < n; i++) {
    if (!asciiLetter(plain[i])) continue;
    char c = asciiUpper(plain[i]) ? (char)(plain[i] + 32) : plain[i];
    bool vowel = (c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u' || c == 'y');
    if (vowel) { vowels++; run = 0; }
    else { run++; if (run > maxRun) maxRun = run; }
  }
  if (letters >= 4 && (size_t)vowels * 20 < letters * 3) score++;
  if (maxRun >= 4) score++;
  if (hasUpper && !hasLower && letters >= 5) {
    score++;
  } else {
    int caseTransitions = 0;
    for (size_t i = 1; i < li; i++) if (letterBuf[i] != letterBuf[i - 1]) caseTransitions++;
    if (caseTransitions >= 4) score++;
  }
  if (score == 0 && hasAlpha && !hasDigit && !hasLower && hasUpper) cap = cap < 2 ? cap : 2;
  return score > cap ? cap : score;
}

// ------------------------------------------------------------ line identity

size_t leadingMentionEnd(const char* text, size_t len) {
  if (len < 3 || text[0] != '@' || text[1] != '[') return 0;
  for (size_t i = 2; i < len; i++) {
    if (text[i] == ']') return i > 2 ? i + 1 : 0;
  }
  return 0;
}

void lineFingerprint(const char* text, size_t len, uint32_t& fp, bool& sentence) {
  size_t start = leadingMentionEnd(text, len);
  uint32_t total = 0, h = 0x811C9DC5u;
  uint16_t words = 0, run = 0;
  bool hasLetter = false;
  for (size_t i = start; i <= len; i++) {
    uint8_t b = i < len ? (uint8_t)text[i] : 0x20;
    bool isL = asciiLetter((char)b);
    bool isD = asciiDigit((char)b);
    if (isL || isD) {
      if (isL) { hasLetter = true; b |= 0x20; }
      h = fnvStep(h, b);
      run++;
    } else {
      if (run >= 3 && hasLetter) { total += h; words++; }
      h = 0x811C9DC5u;
      run = 0;
      hasLetter = false;
    }
  }
  if (words >= 4) {
    uint32_t low = total & 0x7FFFFFFFu;
    if (low == 0) low = 1;
    fp = 0x80000000u | low;
    sentence = true;
    return;
  }
  h = 0x811C9DC5u;
  for (size_t i = start; i < len; i++) {
    uint8_t b = (uint8_t)text[i];
    if (b >= 0x80) { h = fnvStep(h, b); continue; }
    if (b >= 'A' && b <= 'Z') b += 32;
    else if (!((b >= 'a' && b <= 'z') || (b >= '0' && b <= '9'))) continue;
    h = fnvStep(h, b);
  }
  fp = h & 0x7FFFFFFFu;
  if (fp == 0) fp = 1;
  sentence = false;
}

// ------------------------------------------------------------- state helpers

inline uint8_t senderLineCount(const SpamSenderEntry& e) { return e.counts & 0x0F; }
inline uint8_t senderFastCount(const SpamSenderEntry& e) { return e.counts >> 4; }
inline uint8_t senderDenseCount(const SpamSenderEntry& e) { return e.flags & 0x07; }
inline bool senderFresh(const SpamSenderEntry& e) { return (e.flags & 0x08) != 0; }

uint8_t decayCount(uint8_t count, uint32_t window_s, uint32_t age_s) {
  if (count == 0 || age_s >= window_s) return 0;
  uint32_t v = ((uint32_t)count * (window_s - age_s) + window_s - 1) / window_s;
  return v > 255 ? 255 : (uint8_t)v;
}

void bloomRotate(SpamData& d, uint32_t now_s) {
  if (!d.bloom_rotate_set) {
    d.bloom_rotate_at = now_s + SPAM_BLOOM_ROTATE_S;
    d.bloom_rotate_set = 1;
    return;
  }
  if (now_s >= d.bloom_rotate_at) {
    if (now_s - d.bloom_rotate_at >= SPAM_BLOOM_ROTATE_S) {
      memset(d.bloom, 0, sizeof(d.bloom));
      d.bloom_cur = 0;
    } else {
      d.bloom_cur ^= 1;
      memset(d.bloom[d.bloom_cur], 0, SPAM_BLOOM_BYTES);
    }
    d.bloom_rotate_at = now_s + SPAM_BLOOM_ROTATE_S;
  }
}

void bloomOffsets(uint32_t h, uint32_t off[SPAM_BLOOM_K]) {
  uint32_t step = ((((h >> 16) | (h << 16))) * 0x9E3779B1u) | 1u;
  for (uint8_t k = 0; k < SPAM_BLOOM_K; k++) off[k] = (h + k * step) & SPAM_BLOOM_MASK;
}

bool bloomTest(SpamData& d, uint32_t h, uint32_t now_s) {
  bloomRotate(d, now_s);
  uint32_t off[SPAM_BLOOM_K];
  bloomOffsets(h, off);
  for (uint8_t g = 0; g < 2; g++) {
    bool all = true;
    for (uint8_t k = 0; k < SPAM_BLOOM_K; k++) {
      if (!(d.bloom[g][off[k] >> 3] & (1u << (off[k] & 7)))) { all = false; break; }
    }
    if (all) return true;
  }
  return false;
}

void bloomSet(SpamData& d, uint32_t h) {
  uint32_t off[SPAM_BLOOM_K];
  bloomOffsets(h, off);
  for (uint8_t k = 0; k < SPAM_BLOOM_K; k++) {
    d.bloom[d.bloom_cur][off[k] >> 3] |= (uint8_t)(1u << (off[k] & 7));
  }
}

uint8_t warmFactor(const SpamData& d, uint32_t now_s) {
  if (!d.warm_set || d.warm_done) return d.warm_done ? 100 : 0;
  if (SPAM_WARMUP_S == 0) return 100;
  uint32_t elapsed = now_s >= d.warm_start ? now_s - d.warm_start : 0;
  uint32_t byTime = elapsed >= SPAM_WARMUP_S ? 100
      : (uint32_t)(((uint64_t)elapsed * 100ULL) / SPAM_WARMUP_S);
  uint32_t byNames = d.learned_names >= SPAM_WARMUP_NAMES ? 100
      : ((uint32_t)d.learned_names * 100UL) / SPAM_WARMUP_NAMES;
  return (uint8_t)(byTime > byNames ? byTime : byNames);
}

void warmUpdate(SpamData& d, uint32_t now_s) {
  if (!d.warm_set) {
    // now_s is uptime seconds, so lazily created state warms from boot.
    d.warm_set = 1;
    d.warm_start = 0;
    d.warm_done = 0;
  }
  if (!d.warm_done && warmFactor(d, now_s) >= 100) d.warm_done = 1;
}

bool convictedHit(const SpamData& d, uint32_t fp, uint32_t now_s) {
  for (uint8_t i = 0; i < SPAM_CONV_MAX; i++) {
    if (d.convicted[i].fp == fp && now_s < d.convicted[i].until_s) return true;
  }
  return false;
}

void convictLine(SpamData& d, uint32_t fp, uint32_t now_s) {
  uint32_t until = now_s + SPAM_CONV_S;
  for (uint8_t i = 0; i < SPAM_CONV_MAX; i++) {
    if (d.convicted[i].fp == fp) {
      if (until > d.convicted[i].until_s) d.convicted[i].until_s = until;
      return;
    }
  }
  SpamConvEntry& e = d.convicted[d.conv_next];
  d.conv_next = (uint8_t)((d.conv_next + 1) % SPAM_CONV_MAX);
  e.fp = fp;
  e.until_s = until;
}

}  // namespace

struct SpamScorer::State {
  SpamData d;
};

static_assert(sizeof(SpamScorer) <= 32, "spam scorer handle must stay tiny");

size_t SpamScorer::stateSize() {
  static_assert(sizeof(SpamSenderEntry) == 16, "sender entry layout");
  static_assert(sizeof(SpamHubEntry) == 10, "hub entry layout");
  static_assert(sizeof(SpamLineEntry) == 20, "line entry layout");
  static_assert(sizeof(State) <= 4096, "spam scorer heap state must stay <= 4 KiB");
  return sizeof(State);
}

SpamScorer::SpamScorer() : state_(NULL), mode_(0), threshold_(SPAM_DEFAULT_THRESHOLD),
                           scored_(0), flagged_(0), dropped_(0) {
  resetAll();
}

SpamScorer::~SpamScorer() { delete state_; }

bool SpamScorer::ensureState() {
  if (state_ != NULL) return true;
  state_ = new (std::nothrow) State;
  if (state_ == NULL) return false;
  memset(&state_->d, 0, sizeof(state_->d));
  return true;
}

void SpamScorer::resetAll() {
  if (state_ != NULL) {
    delete state_;
    state_ = NULL;
  }
  resetConfig();
  resetCounters();
  if (mode_ != MODE_OFF && ensureState()) {
    state_->d.warm_set = 1;
    state_->d.warm_start = 0;
    state_->d.warm_done = 0;
  }
}

void SpamScorer::resetCounters() { scored_ = flagged_ = dropped_ = 0; }

void SpamScorer::resetConfig() {
  int m = SPAM_DEFAULT_MODE;
  mode_ = (m >= MODE_OFF && m <= MODE_DROP) ? (uint8_t)m : (uint8_t)MODE_OFF;
  threshold_ = (SPAM_DEFAULT_THRESHOLD >= 1 && SPAM_DEFAULT_THRESHOLD <= 100)
      ? SPAM_DEFAULT_THRESHOLD : 80;
}

void SpamScorer::setMode(uint8_t m, uint32_t now_s) {
  uint8_t clean = m <= (uint8_t)MODE_DROP ? m : (uint8_t)MODE_OFF;
  if (clean == MODE_OFF) {
    if (state_ != NULL) {
      delete state_;
      state_ = NULL;
    }
    mode_ = MODE_OFF;
    return;
  }
  const bool was_off = (mode_ == MODE_OFF);
  if (!ensureState()) {   // reserve heap while it is fresh; best effort
    mode_ = clean;
    return;
  }
  if (was_off || !state_->d.warm_set) {
    state_->d.warm_set = 1;
    state_->d.warm_start = now_s;
    state_->d.warm_done = 0;
  }
  mode_ = clean;
}

void SpamScorer::setThreshold(uint8_t t) {
  if (t < 1) t = 1;
  if (t > 100) t = 100;
  threshold_ = t;
}

bool SpamScorer::isWarming() const { return state_ == NULL || !state_->d.warm_done; }

uint32_t SpamScorer::warmRemainingSeconds(uint32_t now_s) const {
  if (state_ != NULL && state_->d.warm_done) return 0;
  if (SPAM_WARMUP_S == 0) return 0;
  if (state_ == NULL || !state_->d.warm_set) return SPAM_WARMUP_S;
  if (now_s < state_->d.warm_start) return SPAM_WARMUP_S;
  uint32_t elapsed = now_s - state_->d.warm_start;
  return elapsed >= SPAM_WARMUP_S ? 0 : SPAM_WARMUP_S - elapsed;
}

bool SpamScorer::shouldDrop(uint8_t score) const {
  return mode_ == MODE_DROP && score >= threshold_ && !isWarming();
}

uint8_t SpamScorer::evaluate(uint32_t now_s, uint8_t first_hop, uint8_t chash,
                             const char* sender, size_t sender_len,
                             const char* text, size_t text_len) {
  scored_++;
  if (!ensureState()) return 0;
  if (sender == NULL) sender_len = 0;
  if (text == NULL) text_len = 0;
  SpamData& d = state_->d;
  const uint32_t now_full = tickFull(now_s);
  const uint16_t now_tick = (uint16_t)now_full;
  const uint8_t now_epoch = tickEpoch(now_full);

  const uint32_t nh32 = sender_len ? fnv1a32((const uint8_t*)sender, sender_len) : 0x811C9DC5u;
  const uint16_t nh = sender_len ? nameHashFrom(nh32) : 1;
  uint32_t fp = 1;
  bool isSentence = false;
  lineFingerprint(text ? text : "", text_len, fp, isSentence);
  const uint8_t rscore = sender_len ? randomNameScore(sender, sender_len) : 0;
  const bool bloomSeen = sender_len ? bloomTest(d, nh32, now_s) : false;
  const bool isNew = !sender_len || !bloomSeen;

  // Sender table lookup (16 sets x 3 ways, oldest entry replaced on a miss).
  const uint16_t sBase = (uint16_t)((nh & (SPAM_SENDER_SETS - 1)) * SPAM_SENDER_WAYS);
  SpamSenderEntry* se = NULL;
  bool sExists = false;
  {
    uint16_t best = sBase;
    uint32_t bestAge = 0;
    for (uint8_t w = 0; w < SPAM_SENDER_WAYS; w++) {
      SpamSenderEntry& e = d.senders[sBase + w];
      if (e.hash == nh) { best = (uint16_t)(sBase + w); sExists = true; break; }
      if (e.hash == 0) { best = (uint16_t)(sBase + w); sExists = false; break; }
      uint32_t age = tickAge(now_full, e.last_epoch, e.last_tick);
      if (age > bestAge) { bestAge = age; best = (uint16_t)(sBase + w); }
    }
    se = &d.senders[best];
  }
  uint8_t prior10 = 0, priorFast = 0, priorDense = 0;
  uint16_t fastNow = 0, lineCount = 1, denseNow = 1;
  uint16_t lineFirstTick = now_tick, denseFirstTick = now_tick;
  uint8_t fresh = 0;
  bool sameLine = false;
  if (sExists) {
    uint32_t ageTicks = tickAge(now_full, se->last_epoch, se->last_tick);
    uint32_t ageS = ageTicks * SPAM_TICK_S;
    if (ageTicks > SPAM_LINE_WIN_TICKS) {
      fresh = (isNew && d.warm_done) ? 1 : 0;
    } else {
      prior10 = decayCount(se->win10, SPAM_WIN_10M_S, ageS);
      const uint32_t back = (uint16_t)(se->last_tick - se->line_first_tick);
      sameLine = se->last_line == fp && (ageTicks + back) <= SPAM_LINE_WIN_TICKS;
      uint8_t priorLine = sameLine ? senderLineCount(*se) : 0;
      priorFast = sameLine ? decayCount(senderFastCount(*se), SPAM_WIN_1H_S, ageS) : 0;
      bool isFast = sameLine && ageTicks <= SPAM_FAST_TICKS;
      fastNow = (uint16_t)priorFast + (isFast ? 1 : 0);
      if (fastNow > 8) fastNow = 8;
      lineCount = sameLine ? (uint16_t)(priorLine + 1) : 1;
      if (lineCount > 12) lineCount = 12;
      lineFirstTick = sameLine ? se->line_first_tick : now_tick;
      if (sameLine && senderDenseCount(*se) > 0) {
        uint16_t denseAge = (uint16_t)(now_tick - se->dense_first_tick);
        if (denseAge <= SPAM_SELF_DENSE_TICKS) {
          priorDense = senderDenseCount(*se);
          denseFirstTick = se->dense_first_tick;
        }
      }
      denseNow = (uint16_t)priorDense + 1;
      if (denseNow > SPAM_SELF_DENSE_COUNT) denseNow = SPAM_SELF_DENSE_COUNT;
      fresh = senderFresh(*se) ? 1 : 0;
    }
  } else {
    fresh = (isNew && d.warm_done) ? 1 : 0;
  }
  const uint16_t sender10 = (uint16_t)prior10 + 1;

  // Hub table lookup keyed by first hop + on-air channel hash.
  uint16_t hubKey = (uint16_t)(((uint16_t)first_hop << 8) | chash);
  if (hubKey == 0) hubKey = 0xFFFF;
  const uint16_t hBase = (uint16_t)((hubKey & (SPAM_HUB_SETS - 1)) * SPAM_HUB_WAYS);
  SpamHubEntry* he = NULL;
  bool hExists = false;
  {
    uint16_t best = hBase;
    uint32_t bestAge = 0;
    for (uint8_t w = 0; w < SPAM_HUB_WAYS; w++) {
      SpamHubEntry& e = d.hubs[hBase + w];
      if (e.key == hubKey) { best = (uint16_t)(hBase + w); hExists = true; break; }
      if (e.key == 0) { best = (uint16_t)(hBase + w); hExists = false; break; }
      uint32_t age = tickAge(now_full, e.last_epoch, e.last_tick);
      if (age > bestAge) { bestAge = age; best = (uint16_t)(hBase + w); }
    }
    he = &d.hubs[best];
  }
  uint8_t hMsgs10 = 0, hNew10 = 0, hRand10 = 0, hNew1h = 0;
  if (hExists) {
    uint32_t ageH = tickAge(now_full, he->last_epoch, he->last_tick) * SPAM_TICK_S;
    hMsgs10 = decayCount(he->msgs10, SPAM_WIN_10M_S, ageH);
    hNew10 = decayCount(he->new10, SPAM_WIN_10M_S, ageH);
    hRand10 = decayCount(he->rand10, SPAM_WIN_10M_S, ageH);
    hNew1h = decayCount(he->new1h, SPAM_WIN_1H_S, ageH);
  }
  const uint16_t hubMsgs10 = (uint16_t)hMsgs10 + 1;
  const uint16_t hubNew10 = (uint16_t)hNew10 + (isNew ? 1 : 0);
  const uint16_t hubRand10 = (uint16_t)hRand10 + ((isNew && rscore >= SPAM_RAND_SCORE_FLOOR) ? 1 : 0);
  const uint16_t hubNew1h = (uint16_t)hNew1h + (isNew ? 1 : 0);

  // Line table lookup (sentences only, 32 entries, 6 h window from first post).
  uint8_t priorDistinct = 0, priorNew = 0;
  uint16_t lS1 = 0, lS2 = 0, lS3 = 0;
  uint16_t lineDistinct = 0, lineNew = 0;
  SpamLineEntry* le = NULL;
  bool lineValid = false;
  if (isSentence) {
    const uint16_t lBase = (uint16_t)((fp & (SPAM_LINE_SETS - 1)) * SPAM_LINE_WAYS);
    uint16_t best = lBase;
    uint32_t bestAge = 0;
    bool lMatch = false;
    for (uint8_t w = 0; w < SPAM_LINE_WAYS; w++) {
      SpamLineEntry& e = d.lines[lBase + w];
      if (e.fp == fp) { best = (uint16_t)(lBase + w); lMatch = true; break; }
      if (e.fp == 0) { best = (uint16_t)(lBase + w); lMatch = false; break; }
      uint32_t age = tickAge(now_full, e.last_epoch, e.last_tick);
      if (age > bestAge) { bestAge = age; best = (uint16_t)(lBase + w); }
    }
    le = &d.lines[best];
    const uint32_t lastAge = lMatch ? tickAge(now_full, le->last_epoch, le->last_tick) : 0;
    const uint32_t back = lMatch ? (uint16_t)(le->last_tick - le->first_tick) : 0;
    if (lMatch && (lastAge + back) <= SPAM_LINE_WIN_TICKS) {
      lineValid = true;
      priorDistinct = le->distinct;
      priorNew = le->new_posts;
      lS1 = le->s1;
      lS2 = le->s2;
      lS3 = le->s3;
    } else {
      memset(le, 0, sizeof(*le));
      le->fp = fp;
      le->first_tick = now_tick;
      lineValid = false;
    }
    bool already = priorDistinct > 0 && (nh == lS1 || nh == lS2 || nh == lS3);
    lineDistinct = (uint16_t)priorDistinct + ((!already && priorDistinct < 3) ? 1 : 0);
    lineNew = (uint16_t)priorNew + (isNew ? 1 : 0);
  }

  const bool convicted = isSentence ? convictedHit(d, fp, now_s) : false;

  // Hard floors.
  uint8_t floor = 0;   // 0 none, 1 self, 2 convicted, 3 fast, 4 campaign, 5 rate, 6 hub new, 7 hub random
  const bool denseSelf = isSentence && denseNow >= SPAM_SELF_DENSE_COUNT;
  if (denseSelf || (isSentence && lineCount >= SPAM_SELF_FLOOD)) floor = 1;
  if (convicted && (isNew || lineCount >= 2) && floor == 0) floor = 2;
  if (isSentence && fastNow >= SPAM_FAST_FLOOR && lineCount >= 2 && floor == 0) floor = 3;
  if (isSentence && lineDistinct >= SPAM_CONV_NAMES && lineNew >= SPAM_CONV_NEW && floor == 0) floor = 4;
  if (sender10 >= SPAM_RATE_FLOOR_10M && floor == 0) floor = 5;
  if (isNew && hubNew10 >= SPAM_HUB_NEW_FLOOR && floor == 0) floor = 6;
  if (isNew && rscore >= SPAM_RAND_SCORE_FLOOR && hubRand10 >= SPAM_HUB_RAND_FLOOR && floor == 0) floor = 7;

  // Fixed-point linear score over bounded integer features.
  int32_t feat[SPAM_FEATURE_COUNT] = {0};
  if (isSentence) {
    feat[0] = sender10 > 1 ? (sender10 > 30 ? 29 : sender10 - 1) : 0;
    feat[1] = lineCount > 1 ? (lineCount > 12 ? 11 : lineCount - 1) : 0;
    feat[2] = fastNow > 8 ? 8 : fastNow;
    feat[3] = lineDistinct > 1 ? (lineDistinct > 3 ? 2 : lineDistinct - 1) : 0;
    feat[4] = lineNew > 1 ? (lineNew > 5 ? 4 : lineNew - 1) : 0;
    feat[5] = hubMsgs10 > 1 ? (hubMsgs10 > 30 ? 29 : hubMsgs10 - 1) : 0;
    feat[6] = hubNew10 > 1 ? (hubNew10 > 12 ? 11 : hubNew10 - 1) : 0;
    feat[7] = hubRand10 > 1 ? (hubRand10 > 8 ? 7 : hubRand10 - 1) : 0;
    feat[8] = hubNew1h > 1 ? (hubNew1h > 20 ? 19 : hubNew1h - 1) : 0;
    uint8_t rs = rscore >= 3 ? rscore : 0;
    feat[9] = (int32_t)rs * (feat[0] < 16 ? feat[0] : 16);
    feat[10] = fresh ? feat[0] : 0;
  }
  int32_t totalQ8 = 0;
  for (uint8_t i = 0; i < SPAM_FEATURE_COUNT; i++) totalQ8 += (int32_t)SPAM_WEIGHTS_Q8[i] * feat[i];
  int32_t score = totalQ8 >> 8;
  if (score < 0) score = 0;
  if (score > 100) score = 100;
  if (floor) score = 100;
  const uint8_t outScore = (uint8_t)score;
  if (outScore >= threshold_) flagged_++;

  // Commit state after scoring.
  se->hash = nh;
  se->last_tick = now_tick;
  se->last_epoch = now_epoch;
  se->last_line = fp;
  se->line_first_tick = lineFirstTick;
  se->dense_first_tick = denseFirstTick;
  se->win10 = sender10 > 255 ? 255 : (uint8_t)sender10;
  se->counts = (uint8_t)((lineCount & 0x0F) | ((fastNow & 0x0F) << 4));
  se->flags = (uint8_t)((denseNow & 0x07) | (fresh ? 0x08 : 0));

  he->key = hubKey;
  he->last_tick = now_tick;
  he->last_epoch = now_epoch;
  he->msgs10 = hubMsgs10 > 255 ? 255 : (uint8_t)hubMsgs10;
  he->new10 = hubNew10 > 255 ? 255 : (uint8_t)hubNew10;
  he->rand10 = hubRand10 > 255 ? 255 : (uint8_t)hubRand10;
  he->new1h = hubNew1h > 255 ? 255 : (uint8_t)hubNew1h;

  if (isSentence && le != NULL) {
    le->last_tick = now_tick;
    le->last_epoch = now_epoch;
    if (!lineValid) { le->s1 = 0; le->s2 = 0; le->s3 = 0; lS1 = 0; lS2 = 0; lS3 = 0; }
    if (lineDistinct > priorDistinct) {
      if (lS1 == 0) lS1 = nh;
      else if (lS2 == 0) lS2 = nh;
      else if (lS3 == 0) lS3 = nh;
    }
    le->s1 = lS1;
    le->s2 = lS2;
    le->s3 = lS3;
    le->distinct = lineDistinct > 255 ? 255 : (uint8_t)lineDistinct;
    le->new_posts = lineNew > 255 ? 255 : (uint8_t)lineNew;
  }

  if (floor == 1 || floor == 4) convictLine(d, fp, now_s);

  if (sender_len && isNew) {
    bloomSet(d, nh32);
    if (d.learned_names < 65535) d.learned_names++;
  }
  warmUpdate(d, now_s);
  return outScore;
}
