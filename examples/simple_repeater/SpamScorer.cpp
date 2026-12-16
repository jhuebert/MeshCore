// SpamScorer.cpp: see SpamScorer.h for the design overview.
// test_spam_scorer replays the reference implementation's vectors.

#include "SpamScorer.h"
#include "SpamModel.h"
#include <string.h>

// One FNV-1a step: xor the byte in, then multiply by the FNV prime.
static inline uint32_t fnv1a32Step(uint32_t h, uint8_t b) { return (h ^ b) * 0x01000193u; }

// Fold a 32-bit hash down to 16 bits (both halves xored).
static inline uint16_t fold16(uint32_t h) { return (uint16_t)((h >> 16) ^ h); }

uint32_t SpamScorer::fnv1a32Continue(uint32_t h, const uint8_t* data, size_t len) {
  for (size_t i = 0; i < len; i++) h = fnv1a32Step(h, data[i]);
  return h;
}

uint32_t SpamScorer::fnv1a32(const uint8_t* data, size_t len) {
  return fnv1a32Continue(0x811C9DC5u, data, len);
}

uint16_t SpamScorer::fnv1a16(const uint8_t* data, size_t len) {
  return fold16(fnv1a32(data, len));
}

// The repeated-text fingerprint. With SPAM_WORDS_MIN or more words (ASCII
// letter runs of SPAM_WORD_MIN+ letters, lowercased): an order-free sum of each
// word's FNV-1a hash. Digits, symbols, emoji and punctuation only separate words,
// so prefix counters, decorations and reordered sentences all fold together
// without the words ever being interpreted. A leading @[name] mention stays in,
// so a bot's replies to different people stay apart.
// Shorter text: lowercase letters, digits folded to '#', other ASCII dropped,
// non-ASCII kept, so emoji-only and non-Latin text do not all share one value.
bool SpamScorer::words32(const char* text, size_t len, uint32_t* out) {
  uint32_t total = 0, h = 0x811C9DC5u;
  uint16_t words = 0, run = 0;
  for (size_t i = 0; i <= len; i++) {
    const uint8_t b = i < len ? (uint8_t)text[i] : ' ';
    if ((b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z')) {
      h = fnv1a32Step(h, (uint8_t)(b | 0x20));
      run++;
      continue;
    }
    if (run >= SPAM_WORD_MIN) { total += h; words++; }
    h = 0x811C9DC5u;
    run = 0;
  }
  *out = total;
  return words >= SPAM_WORDS_MIN;
}

static uint16_t shortBodyHash(const char* text, size_t len) {
  uint32_t h = 0x811C9DC5u;
  for (size_t i = 0; i < len; i++) {
    uint8_t b = (uint8_t)text[i];
    if (b >= 0x80) { }
    else if (b >= 'A' && b <= 'Z') b += 32;
    else if (b >= '0' && b <= '9') b = '#';
    else if (!(b >= 'a' && b <= 'z')) continue;
    h = fnv1a32Step(h, b);
  }
  return fold16(h);
}

static uint16_t bodyHashWithWords(const char* text, size_t len, uint32_t* w32, bool* sentence) {
  *sentence = SpamScorer::words32(text, len, w32);
  if (*sentence) return fold16(*w32);
  return shortBodyHash(text, len);
}

uint16_t SpamScorer::bodyHash(const char* text, size_t len) {
  uint32_t w32;
  bool sentence;
  return bodyHashWithWords(text, len, &w32, &sentence);
}

// Compact natural log of (n + 1) for integer counts, 0..~3600. Range reduction
// by exponent and the atanh series for the mantissa; accurate to ~1e-5, which
// rounds to the same 0..100 model scores and avoids linking newlib's log1pf.
static float log1pCount(uint32_t n) {
  if (n == 0) return 0.0f;
  const float y = (float)(n + 1);
  uint32_t bits;
  memcpy(&bits, &y, sizeof(bits));
  const int e = (int)((bits >> 23) & 0xFF) - 127;
  bits = (bits & 0x007FFFFFu) | 0x3F800000u;   // mantissa in [1, 2)
  float m;
  memcpy(&m, &bits, sizeof(m));
  const float z = (m - 1.0f) / (m + 1.0f);
  const float z2 = z * z;
  const float ln = 2.0f * z * (1.0f + z2 * (0.33333334f + z2 * (0.2f + z2 * 0.14285715f)));
  return (float)e * 0.69314718f + ln;
}

// 2^x for x in about [-16, 16], via exponent split and the Taylor series for
// 2^f on [0, 1); accurate to ~1e-6, avoiding newlib's expf.
static float exp2Approx(float x) {
  int n = (int)x;
  float f = x - (float)n;
  if (f < 0.0f) {
    f += 1.0f;
    n--;
  }
  float p = 0.0000152527f;
  p = 0.0001540353f + f * p;
  p = 0.0013333558f + f * p;
  p = 0.0096181291f + f * p;
  p = 0.0555041087f + f * p;
  p = 0.2402265069f + f * p;
  p = 0.69314718f + f * p;
  p = 1.0f + f * p;
  const uint32_t bits = (uint32_t)(n + 127) << 23;
  float scale;
  memcpy(&scale, &bits, sizeof(scale));
  return scale * p;
}

// Logistic score 0..100 from the logit, avoiding newlib's expf.
static uint8_t sigmoidScore(float z) {
  if (z <= -8.0f) return 0;
  if (z >= 8.0f) return 100;
  const float p = 1.0f / (1.0f + exp2Approx(-z * 1.44269504f));
  return (uint8_t)(p * 100.0f + 0.5f);
}

SpamScorer::SpamScorer() : scored(0), flagged(0) {
  reset();
  resetConfig();
}

void SpamScorer::resetConfig() {
  mode = SPAM_DEFAULT_MODE <= SPAM_MODE_DROP ? SPAM_DEFAULT_MODE : SPAM_MODE_OFF;
  threshold = SPAM_DEFAULT_THRESHOLD;
  resetModelWeights();
}

void SpamScorer::reset() {
  memset(ring, 0, sizeof(ring));
  memset(new_bits, 0, sizeof(new_bits));
  memset(fast_bits, 0, sizeof(fast_bits));
  names.clearAll();
  head = used = 0;
  cur = 0;
  rotate_set = false;
  rotate_at = 0;
  last_set = false;
  last_s = 0;
  warm_set = warming = false;
  warm_until = 0;
  learned_names = 0;
  memset(conv_fp, 0, sizeof(conv_fp));
  memset(conv_until, 0, sizeof(conv_until));
  conv_next = 0;
}

// SPAM_BLOOM_K positions by double hashing: a from the low bits, b from the high.
static void nameOffsets(uint32_t h, uint32_t nbits, uint32_t off[SPAM_BLOOM_K]) {
  const uint32_t step = ((h >> 16) | (h << 16)) * 0x9E3779B1u | 1u;
  for (uint32_t k = 0; k < SPAM_BLOOM_K; k++) off[k] = (h + k * step) % nbits;
}

bool SpamScorer::bloomTest(uint32_t h, uint32_t now_s) {
  if (!rotate_set) {
    rotate_at = now_s + SPAM_BLOOM_ROTATE_S;
    rotate_set = true;
  }
  if (now_s >= rotate_at) {   // age out names weekly instead of saturating
    if (now_s - rotate_at >= SPAM_BLOOM_ROTATE_S) {
      // A quiet spell of a full period or more: both generations are stale,
      // so clear everything instead of toggling into an equally old ring.
      names.clearAll();
      cur = 0;
    } else {
      cur ^= 1;
      names.clear(cur);
    }
    rotate_at = now_s + SPAM_BLOOM_ROTATE_S;
  }
  uint32_t off[SPAM_BLOOM_K];
  nameOffsets(h, SPAM_BLOOM_BITS, off);
  return names.testAny(off);
}

void SpamScorer::bloomSet(uint32_t h) {
  uint32_t off[SPAM_BLOOM_K];
  nameOffsets(h, SPAM_BLOOM_BITS, off);
  names.set(cur, off);
}

static inline void setRingBit(uint8_t* bits, uint16_t idx, bool on) {
  if (on) bits[idx >> 3] |= (uint8_t)(1 << (idx & 7));
  else bits[idx >> 3] &= (uint8_t)~(1 << (idx & 7));
}

void SpamScorer::record(uint16_t t, uint16_t hub, uint16_t name, uint16_t body, bool is_new, bool is_fast) {
  ring[head].t = t;
  ring[head].hub = hub;
  ring[head].name = name;
  ring[head].body = body;
  setRingBit(new_bits, head, is_new);
  setRingBit(fast_bits, head, is_fast);
  head = (uint16_t)((head + 1) % SPAM_RING);
  if (used < SPAM_RING) used++;
}

void SpamScorer::observe(uint32_t now_s, uint8_t first_hop, uint8_t chash, uint8_t hops, uint16_t payload_len,
                         const char* sender, size_t sender_len, const char* text, size_t text_len,
                         float out[SPAM_NUM_FEATURES]) {
  if (last_set && (now_s < last_s || now_s - last_s > SPAM_W_BODY_S)) used = 0;   // nothing recent left
  last_s = now_s;
  last_set = true;
  const uint16_t now_tick = (uint16_t)(now_s / SPAM_TICK_S);
  const uint16_t hub = (uint16_t)((first_hop << 8) | chash);
  const uint32_t h32 = fnv1a32((const uint8_t*)sender, sender_len);
  const uint16_t nh = fold16(h32);
  uint32_t w32;
  bool sentence;
  const uint16_t bh = bodyHashWithWords(text, text_len, &w32, &sentence);
  last_sentence = sentence;
  const bool is_new = sender_len == 0 || !bloomTest(h32, now_s);   // a missing name is never familiar

  uint32_t n_ch = 0, new1h = 0, new_other = 0, hub1h = 0, body_rep = 0, self_rep = 0, gap = SPAM_GAP_CAP_S;
  uint16_t line_names[SPAM_LINE_NAMES_CAP];   // distinct other names that sent this line in the window
  int n_line_names = 0;
  uint32_t line_new = is_new ? 1 : 0;     // posts of this line from new names, this one included
  uint32_t self_age = UINT32_MAX;         // age of this name's latest copy of this line
  uint32_t self600 = 0;                   // this name's copies of this line in SPAM_W_HUB_S
  uint32_t fast_prev = 0;                 // this name's fast resends in SPAM_FAST_W_S, any line
  uint32_t name600 = 0, name1h = 0;       // this name's messages in SPAM_W_HUB_S / SPAM_W_HOUR_S, any line or hub
  uint32_t chan_new = 0;                  // new names via this channel (any hub) in the hour
  uint32_t hub60 = 0;                     // messages via this hub in the last minute
  uint32_t hub_new30 = 0;                 // new-name events via this hub in 30 min
  uint16_t names[SPAM_NAMES_CAP];
  int n_names = 0;
  auto hasName = [](const uint16_t* arr, int n, uint16_t v) {
    for (int q = 0; q < n; q++) if (arr[q] == v) return true;
    return false;
  };
  for (uint16_t k = 0; k < used; k++) {
    const uint16_t idx = (uint16_t)((head + SPAM_RING - 1 - k) % SPAM_RING);
    const uint32_t age = (uint32_t)(uint16_t)(now_tick - ring[idx].t) * SPAM_TICK_S;
    if (age > SPAM_W_BODY_S) break;   // ring is in time order: nothing older matters
    if (ring[idx].body == bh) {
      body_rep++;
      if (ring[idx].name == nh) {   // the same name reposting this line
        self_rep++;
        if (self_age == UINT32_MAX) self_age = age;
        if (age <= SPAM_W_HUB_S) self600++;
      } else if (n_line_names < SPAM_LINE_NAMES_CAP) {
        if (!hasName(line_names, n_line_names, ring[idx].name)) line_names[n_line_names++] = ring[idx].name;
      }
      line_new += (new_bits[idx >> 3] >> (idx & 7)) & 1;
    }
    if (age <= SPAM_FAST_W_S && ring[idx].name == nh) fast_prev += (fast_bits[idx >> 3] >> (idx & 7)) & 1;
    if (age <= SPAM_W_HOUR_S && ring[idx].name == nh) {
      name1h++;
      if (age <= SPAM_W_HUB_S) name600++;
    }
    if (age <= SPAM_W_HOUR_S && ring[idx].hub == hub) {
      hub1h++;
      const uint32_t was_new = (new_bits[idx >> 3] >> (idx & 7)) & 1;
      new1h += was_new;
      if (age <= SPAM_W_30M_S && was_new) hub_new30++;
      if (was_new && ring[idx].name != nh) {   // a regular's own posts never block learning them
        new_other++;
      }
      if (gap == SPAM_GAP_CAP_S) gap = age < SPAM_GAP_CAP_S ? age : SPAM_GAP_CAP_S;
    }
    if (age <= SPAM_W_HOUR_S && (ring[idx].hub & 0xFF) == chash)
      chan_new += (new_bits[idx >> 3] >> (idx & 7)) & 1;
    if (age <= 60 && ring[idx].hub == hub) hub60++;
    if (age <= SPAM_W_HUB_S) {
      if ((ring[idx].hub & 0xFF) == chash) n_ch++;
      if (ring[idx].hub == hub && n_names < SPAM_NAMES_CAP) {
        if (!hasName(names, n_names, ring[idx].name)) names[n_names++] = ring[idx].name;
      }
    }
  }
  if (n_names < SPAM_NAMES_CAP && !hasName(names, n_names, nh)) n_names++;
  // Learn the name unless it is missing or arrived in a burst of new names
  // through its hub: throwaway names from a campaign must stay "new".
  if (sender_len && !(is_new && new_other >= SPAM_LEARN_BURST)) {
    if (is_new && learned_names < 0xFFFF) learned_names++;
    bloomSet(h32);
  }

  // Convicted-line memory: was this line convicted before (any name)? Then
  // convict it now if this message completes a flood or a several-name push.
  bool line_conv = false;
  if (sentence) {
    for (int k = 0; k < SPAM_CONV_MAX && !line_conv; k++)
      line_conv = conv_until[k] && conv_fp[k] == w32 && conv_until[k] > now_s;
    if (self_rep >= SPAM_CONV_FLOOD || (n_line_names + 1 >= SPAM_CONV_NAMES && line_new >= SPAM_CONV_NEW)) {
      int k = -1;
      for (int q = 0; q < SPAM_CONV_MAX && k < 0; q++) if (conv_until[q] && conv_fp[q] == w32) k = q;
      if (k < 0) { k = conv_next; conv_next = (uint8_t)((conv_next + 1) % SPAM_CONV_MAX); }
      conv_fp[k] = w32;
      conv_until[k] = now_s + SPAM_CONV_S;
    }
  }

  // Fast resend: this name sent this sentence again within SPAM_FAST_S. Short
  // text (tests, bot commands) never counts; replies do, so an @[name] prefix is
  // no way round it.
  const bool is_fast = sentence && self_age <= SPAM_FAST_S;

  // One pass for both text flags: an @[name] mention and an http link.
  bool mention = false, url = false;
  for (size_t i = 0; i < text_len && !(mention && url); i++) {
    if (!mention && text[i] == '@' && i + 2 <= text_len && text[i + 1] == '[') mention = true;
    if (!url && i + 4 <= text_len && memcmp(&text[i], "http", 4) == 0) url = true;
  }

  // Counts and lengths are log1p, hops and ratios stay raw, binaries stay
  // 0/1. Slots 5 to 9 and 17/18 reuse counters this scan already maintains:
  // hub total in the hour, distinct other senders of this line, earlier
  // new-name posts of this line, other new names via this hub, the hub's
  // last-minute share of its hour, this sender's 10-minute share of its
  // hour, and this sender's distinct bodies in 10 minutes (its messages
  // there minus its copies of this line). Slot 25 is the soft resend
  // signal within SPAM_W_RESEND_S (the floor stays 20s-based). Trainers
  // must match these definitions exactly (blob version 2, see SPAM.md).
  out[0] = log1pCount(n_ch);
  out[1] = log1pCount(gap);
  out[2] = log1pCount(payload_len);
  out[3] = (float)hops;
  out[4] = log1pCount((uint32_t)sender_len);
  out[5] = log1pCount(hub1h);
  out[6] = log1pCount((uint32_t)n_line_names);
  out[7] = log1pCount(line_new - (is_new ? 1 : 0));
  out[8] = log1pCount(new_other);
  out[9] = hub1h ? (float)hub60 / (float)hub1h : 0.0f;
  out[10] = is_new ? 1.0f : 0.0f;
  out[11] = log1pCount(n_names);
  out[12] = log1pCount(body_rep);
  out[13] = log1pCount((uint32_t)text_len);
  out[14] = url ? 1.0f : 0.0f;
  out[15] = log1pCount(new1h);
  out[16] = hub1h ? (float)new1h / (float)hub1h : 0.0f;
  out[17] = name1h ? (float)name600 / (float)name1h : 0.0f;
  out[18] = log1pCount(name600 > self600 ? name600 - self600 : 0);
  out[19] = log1pCount(self_rep);
  out[20] = line_conv ? 1.0f : 0.0f;
  // Only on a repeat: resends sent under a regular's name must not mark their own new lines.
  out[21] = self_rep ? log1pCount(fast_prev + (is_fast ? 1 : 0)) : 0.0f;
  out[22] = log1pCount(name600);
  out[23] = log1pCount(name1h);
  out[24] = log1pCount(hub_new30);
  out[25] = self_age <= SPAM_W_RESEND_S ? log1pCount(self_rep) : 0.0f;   // soft resend (floor stays 20s-based)
  out[26] = log1pCount(chan_new);
  out[27] = sender_len == 0 ? 1.0f : 0.0f;
  out[28] = log1pCount(hub60);
  out[29] = mention ? 1.0f : 0.0f;

  record(now_tick, hub, nh, bh, is_new, is_fast);
}

void SpamScorer::resetModelWeights() {
  // The compiled defaults are one blob, so the blob format is the single
  // authority for shape and weights: regenerating SpamModel.h can never
  // leave this function reading arrays of the wrong size. The generated
  // blob is covered by the round-trip test.
  (void)setModelWeights(SPAM_DEFAULT_BLOB, sizeof(SPAM_DEFAULT_BLOB));
}

void SpamScorer::modelBlobEmit(BlobSink sink, void* ctx) const {
  const uint8_t hdr[8] = { 'S', 'M', 'O', 'D', 2, mhidden, mnfeat, 0 };
  sink(ctx, hdr, sizeof(hdr));
  sink(ctx, mrf, mnfeat);
  for (int h = 0; h < mhidden; h++) sink(ctx, (const uint8_t*)mw1q[h], mnfeat);
  sink(ctx, (const uint8_t*)mw1s, mnfeat * sizeof(float));
  sink(ctx, (const uint8_t*)mb1, mhidden * sizeof(float));
  sink(ctx, (const uint8_t*)mw2, mhidden * sizeof(float));
  sink(ctx, (const uint8_t*)&mb2, sizeof(mb2));
}

static void blobCopySink(void* ctx, const uint8_t* data, size_t len) {
  uint8_t*& p = *(uint8_t**)ctx;
  memcpy(p, data, len);
  p += len;
}

size_t SpamScorer::modelBlob(uint8_t* out) const {
  uint8_t* p = out;
  modelBlobEmit(&blobCopySink, &p);
  return (size_t)(p - out);
}

bool SpamScorer::setModelWeights(const uint8_t* blob, size_t len) {
  if (len < 8) return false;
  if (blob[0] != 'S' || blob[1] != 'M' || blob[2] != 'O' || blob[3] != 'D') return false;
  if (blob[4] != 2) return false;
  const int hidden = blob[5];
  const int nfeat = blob[6];
  if (hidden < 1 || hidden > 8 || nfeat < 1 || nfeat > 30) return false;
  const size_t need = 8 + (size_t)nfeat + (size_t)hidden * (size_t)nfeat + 4 * ((size_t)nfeat + 2 * (size_t)hidden + 1);
  if (len != need) return false;
  const uint8_t* rf = blob + 8;
  for (int j = 0; j < nfeat; j++) if (rf[j] >= SPAM_NUM_FEATURES) return false;
  const uint8_t* w1q = rf + nfeat;
  // Floats follow the byte sections at an offset that is rarely 4-byte
  // aligned (123 for the shipped shape), so read them with memcpy only:
  // casting the blob to float* would be an unaligned load, which is
  // undefined behaviour and faults on stricter targets. Floats are
  // little-endian on every target this firmware builds for.
  const uint8_t* fp = w1q + (size_t)hidden * (size_t)nfeat;
  const size_t nfloats = (size_t)nfeat + 2 * (size_t)hidden + 1;
  for (size_t i = 0; i < nfloats; i++) {
    uint32_t bits;
    memcpy(&bits, fp + 4 * i, sizeof(bits));
    if (((bits >> 23) & 0xFF) == 0xFF) return false;   // NaN/inf scale or bias: reject whole blob
  }
  memcpy(mrf, rf, nfeat);
  for (int h = 0; h < hidden; h++) memcpy(mw1q[h], w1q + (size_t)h * (size_t)nfeat, nfeat);
  memcpy(mw1s, fp, nfeat * sizeof(float));
  memcpy(mb1, fp + nfeat * sizeof(float), hidden * sizeof(float));
  memcpy(mw2, fp + (nfeat + hidden) * sizeof(float), hidden * sizeof(float));
  memcpy(&mb2, fp + (nfeat + 2 * hidden) * sizeof(float), sizeof(mb2));
  mhidden = (uint8_t)hidden;
  mnfeat = (uint8_t)nfeat;
  return true;
}

uint8_t SpamScorer::score(uint32_t now_s, uint8_t first_hop, uint8_t chash, uint8_t hops, uint16_t payload_len,
                          const char* sender, size_t sender_len, const char* text, size_t text_len) {
  if (!warm_set) {   // first message since boot or reset: name memory starts cold
    warm_until = now_s + SPAM_WARMUP_S;
    warm_set = true;
  }
  warming = now_s < warm_until && learned_names < 128;
  float x[SPAM_NUM_FEATURES];
  observe(now_s, first_hop, chash, hops, payload_len, sender, sender_len, text, text_len, x);

  // MLP over the shipped RF features (runtime blobs may differ). The nm_new term (feature 10)
  // is ramped in by max(elapsed/SPAM_WARMUP_S, learned_names/128): a sender right
  // after a restart is scored as familiar, tightening gradually as the name
  // memory relearns regulars.
  float ramp = 1.0f;
  {
    const uint32_t start = warm_until - SPAM_WARMUP_S;
    const uint32_t elapsed = now_s > start ? now_s - start : 0;
    const float byTime = elapsed >= SPAM_WARMUP_S ? 1.0f : (float)elapsed / (float)SPAM_WARMUP_S;
    const float byVol = learned_names >= 128 ? 1.0f : (float)learned_names / 128.0f;
    ramp = byTime > byVol ? byTime : byVol;
  }
  float z = mb2;
  for (int h = 0; h < mhidden; h++) {
    float a = mb1[h];
    for (int j = 0; j < mnfeat; j++) {
      float v = x[mrf[j]];
      if (mrf[j] == 10) v *= ramp;
      a += ((float)mw1q[h][j] * mw1s[j]) * v;
    }
    if (a > 0) z += mw2[h] * a;
  }
  uint8_t s = sigmoidScore(z);
  // Spam on sight: a convicted line from a new name or
  // while it is being pushed (this name reposting it, or 2+ earlier copies in the
  // window), so three throwaway posts cannot silence a familiar name using a
  // common line; SPAM_SELF_FLOOR copies of a sentence by one name (only
  // sentence copies count, so radio tests like "test" never are); or a name with
  // SPAM_FAST_FLOOR fast resends repeating this same line (a regular's own new
  // lines are never floored by resends sent under their name). x[] holds log1p
  // of the counts, compared with log1p of the thresholds.
  const bool is_new = x[10] > 0.5f, self_rep = x[19] > 0.5f;
  const bool conv = x[20] > 0.5f && (is_new || self_rep || x[12] > 1.0f);
  const bool flood = x[19] >= log1pCount(SPAM_SELF_FLOOR) && last_sentence;
  if ((conv || flood || (x[21] >= log1pCount(SPAM_FAST_FLOOR) && self_rep)) &&
      s < SPAM_CONV_FLOOR)
    s = SPAM_CONV_FLOOR;
  scored++;
  if (flags(s)) {
    flagged++;
  }
  return s;
}
