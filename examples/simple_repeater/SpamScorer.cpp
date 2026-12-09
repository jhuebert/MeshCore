// SpamScorer.cpp: see SpamScorer.h for the design overview. Every feature here
// must stay bit-exact with ml/spamref.py; test_spam_scorer replays its vectors.

#include "SpamScorer.h"
#include "SpamModel.h"
#include <math.h>
#include <string.h>

uint32_t SpamScorer::fnv1a32(const uint8_t* data, size_t len) {
  uint32_t h = 0x811C9DC5u;
  for (size_t i = 0; i < len; i++) {
    h ^= data[i];
    h *= 0x01000193u;
  }
  return h;
}

uint16_t SpamScorer::fnv1a16(const uint8_t* data, size_t len) {
  const uint32_t h = fnv1a32(data, len);
  return (uint16_t)((h >> 16) ^ h);
}

// ASCII punctuation regular names rarely use but generated throwaway names do
// ('-', '_', '.', '(', ')', '/', '\'', '!', '&', '@' are common in real names).
static bool oddSymbol(uint8_t b) {
  return b && strchr(":,%$=<>#*+|?\\\";[]{}~^`", b) != NULL;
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
      h ^= (uint8_t)(b | 0x20);
      h *= 0x01000193u;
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

uint16_t SpamScorer::bodyHash(const char* text, size_t len) {
  uint32_t total;
  if (words32(text, len, &total)) return (uint16_t)((total >> 16) ^ total);
  uint32_t h = 0x811C9DC5u;
  for (size_t i = 0; i < len; i++) {
    uint8_t b = (uint8_t)text[i];
    if (b >= 0x80) { }
    else if (b >= 'A' && b <= 'Z') b += 32;
    else if (b >= '0' && b <= '9') b = '#';
    else if (!(b >= 'a' && b <= 'z')) continue;
    h ^= b;
    h *= 0x01000193u;
  }
  return (uint16_t)((h >> 16) ^ h);
}

SpamScorer::SpamScorer() : mode(SPAM_DEFAULT_MODE <= SPAM_MODE_DROP ? SPAM_DEFAULT_MODE : SPAM_MODE_OFF), threshold(90), scored(0), flagged(0) {
  reset();
}

void SpamScorer::reset() {
  memset(ring, 0, sizeof(ring));
  memset(new_bits, 0, sizeof(new_bits));
  memset(fast_bits, 0, sizeof(fast_bits));
  memset(shapes, 0, sizeof(shapes));
  memset(week, 0, sizeof(week));
  week_set = false;
  week_at = 0;
  names.clearAll();
  head = used = 0;
  cur = 0;
  rotate_set = false;
  rotate_at = 0;
  last_set = false;
  last_s = 0;
  names_loaded = false;   // forgotten history is a cold start again
  warm_set = warming = false;
  warm_until = 0;
  memset(recent, 0, sizeof(recent));
  recent_next = 0;
  memset(conv_fp, 0, sizeof(conv_fp));
  memset(conv_until, 0, sizeof(conv_until));
  conv_next = 0;
}

void SpamScorer::namesHeader(uint32_t now_s, uint8_t out[SPAM_NAMES_HDR]) const {
  const uint32_t left = rotate_set ? (rotate_at > now_s ? rotate_at - now_s : 0) : SPAM_BLOOM_ROTATE_S;
  out[0] = SPAM_NAMES_VERSION;
  out[1] = cur;
  out[2] = (uint8_t)left; out[3] = (uint8_t)(left >> 8); out[4] = (uint8_t)(left >> 16); out[5] = (uint8_t)(left >> 24);
}

bool SpamScorer::namesHeaderValid(const uint8_t hdr[SPAM_NAMES_HDR]) {
  const uint32_t left = hdr[2] | (uint32_t)hdr[3] << 8 | (uint32_t)hdr[4] << 16 | (uint32_t)hdr[5] << 24;
  return hdr[0] == SPAM_NAMES_VERSION && hdr[1] <= 1 && left <= SPAM_BLOOM_ROTATE_S;
}

bool SpamScorer::namesRestored(uint32_t now_s, const uint8_t hdr[SPAM_NAMES_HDR]) {
  if (!namesHeaderValid(hdr)) {
    names.clearAll();
    return false;
  }
  cur = hdr[1];
  rotate_at = now_s + (hdr[2] | (uint32_t)hdr[3] << 8 | (uint32_t)hdr[4] << 16 | (uint32_t)hdr[5] << 24);
  rotate_set = true;
  names_loaded = true;
  if (warm_set) warm_until = now_s;   // restored after scoring began: warm from now
  return true;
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
    cur ^= 1;
    names.clear(cur);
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

void SpamScorer::record(uint16_t t, uint16_t hub, uint16_t name, uint16_t body, bool is_new, bool is_fast, uint8_t shape) {
  ring[head].t = t;
  shapes[head] = shape;
  ring[head].hub = hub;
  ring[head].name = name;
  ring[head].body = body;
  if (is_new) new_bits[head >> 3] |= (uint8_t)(1 << (head & 7));
  else new_bits[head >> 3] &= (uint8_t)~(1 << (head & 7));
  if (is_fast) fast_bits[head >> 3] |= (uint8_t)(1 << (head & 7));
  else fast_bits[head >> 3] &= (uint8_t)~(1 << (head & 7));
  head = (uint16_t)((head + 1) % SPAM_RING);
  if (used < SPAM_RING) used++;
}

// Name length (to 31), any lowercase ASCII letter, any byte that is not an ASCII
// letter or digit: throwaway names from one generator share a shape.
static uint8_t shapeByte(const char* s, size_t n) {
  bool low = false, sym = false;
  for (size_t i = 0; i < n; i++) {
    const uint8_t b = (uint8_t)s[i];
    low |= b >= 'a' && b <= 'z';
    sym |= !((b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || (b >= '0' && b <= '9'));
  }
  return (uint8_t)((n < 31 ? n : 31) | (low ? 0x20 : 0) | (sym ? 0x40 : 0));
}

void SpamScorer::weekClock(uint32_t now_s) {
  if (!week_set) { week_at = now_s + SPAM_WEEK_HALF_S; week_set = true; }
  if (now_s >= week_at) {   // halve every counter: both nibbles of each byte
    for (int r = 0; r < 2; r++)
      for (int i = 0; i < SPAM_WEEK_W / 2; i++) week[r][i] = (uint8_t)((week[r][i] >> 1) & 0x77);
    week_at = now_s + SPAM_WEEK_HALF_S;
  }
}

uint8_t SpamScorer::lineWeek(uint32_t w32) {
  const uint32_t ix[2] = { w32 % SPAM_WEEK_W, (uint32_t)(((uint64_t)w32 * 0x9E3779B1u) >> 12) % SPAM_WEEK_W };
  uint8_t c = 15;
  for (int r = 0; r < 2; r++) {
    uint8_t& b = week[r][ix[r] >> 1];
    const int sh = (ix[r] & 1) * 4;
    const uint8_t v = (uint8_t)((b >> sh) & 0x0F);
    if (v < c) c = v;
    if (v < 15) b = (uint8_t)((b & ~(0x0F << sh)) | ((v + 1) << sh));
  }
  return c;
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
  const uint16_t nh = (uint16_t)((h32 >> 16) ^ h32);
  const uint16_t bh = bodyHash(text, text_len);
  const bool is_new = sender_len == 0 || !bloomTest(h32, now_s);   // a missing name is never familiar

  uint32_t n_ch = 0, new1h = 0, new_other = 0, hub1h = 0, body_rep = 0, self_rep = 0, gap = SPAM_GAP_CAP_S;
  uint16_t line_names[SPAM_CONV_NAMES];   // distinct other names that sent this line in the window
  int n_line_names = 0;
  uint32_t line_new = is_new ? 1 : 0;     // posts of this line from new names, this one included
  uint32_t self_age = UINT32_MAX;         // age of this name's latest copy of this line
  uint32_t fast_prev = 0;                 // this name's fast resends in SPAM_FAST_W_S, any line
  uint32_t name600 = 0, name1h = 0;       // this name's messages in SPAM_W_HUB_S / SPAM_W_HOUR_S, any line or hub
  const uint8_t shape = shapeByte(sender, sender_len);
  uint32_t hub_shape = 0;                 // other new names with this name's shape via this hub in the hour
  uint16_t names[SPAM_NAMES_CAP];
  int n_names = 0;
  for (uint16_t k = 0; k < used; k++) {
    const uint16_t idx = (uint16_t)((head + SPAM_RING - 1 - k) % SPAM_RING);
    const uint32_t age = (uint32_t)(uint16_t)(now_tick - ring[idx].t) * SPAM_TICK_S;
    if (age > SPAM_W_BODY_S) break;   // ring is in time order: nothing older matters
    if (ring[idx].body == bh) {
      body_rep++;
      if (ring[idx].name == nh) {   // the same name reposting this line
        self_rep++;
        if (self_age == UINT32_MAX) self_age = age;
      } else if (n_line_names < SPAM_CONV_NAMES) {
        bool dup = false;
        for (int q = 0; q < n_line_names; q++) dup |= line_names[q] == ring[idx].name;
        if (!dup) line_names[n_line_names++] = ring[idx].name;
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
      if (was_new && ring[idx].name != nh) {   // a regular's own posts never block learning them
        new_other++;
        hub_shape += shapes[idx] == shape;
      }
      if (gap == SPAM_GAP_CAP_S) gap = age < SPAM_GAP_CAP_S ? age : SPAM_GAP_CAP_S;
    }
    if (age <= SPAM_W_HUB_S) {
      if ((ring[idx].hub & 0xFF) == chash) n_ch++;
      if (ring[idx].hub == hub && n_names < SPAM_NAMES_CAP) {
        bool dup = false;
        for (int q = 0; q < n_names; q++) dup |= names[q] == ring[idx].name;
        if (!dup) names[n_names++] = ring[idx].name;
      }
    }
  }
  if (n_names < SPAM_NAMES_CAP) {
    bool dup = false;
    for (int q = 0; q < n_names; q++) dup |= names[q] == nh;
    if (!dup) n_names++;
  }
  // Learn the name unless it is missing or arrived in a burst of new names
  // through its hub: throwaway names from a campaign must stay "new".
  if (sender_len && !(is_new && new_other >= SPAM_LEARN_BURST)) bloomSet(h32);

  uint32_t up = 0, low = 0, dig = 0, sym = 0, sp = 0, odd = 0, trans = 0;
  int prev = -1;
  for (size_t i = 0; i < sender_len; i++) {
    const uint8_t b = (uint8_t)sender[i];
    odd += oddSymbol(b);
    if (b == ' ') prev = -1;   // letter/digit/symbol class changes within each word
    else {
      const int c = ((b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z')) ? 0 : (b >= '0' && b <= '9') ? 1 : 2;
      if (prev >= 0 && c != prev) trans++;
      prev = c;
    }
    if (b >= 'A' && b <= 'Z') up++;
    else if (b >= 'a' && b <= 'z') low++;
    else if (b >= '0' && b <= '9') dig++;
    else if (b == ' ') sp++;
    else sym++;
  }
  // Convicted-line memory: was this line convicted before (any name)? Then
  // convict it now if this message completes a flood or a several-name push.
  uint32_t w32;
  bool line_conv = false;
  const bool sentence = words32(text, text_len, &w32);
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

  // Texts with a mention are left out of the line-week sketch, so bots answering
  // people with a template stay out of it.
  bool mention = false;
  for (size_t i = 0; i + 2 <= text_len && !mention; i++) mention = text[i] == '@' && text[i + 1] == '[';
  weekClock(now_s);
  const uint8_t line_week = sentence && !mention ? lineWeek(w32) : 0;

  // Fast resend: this name sent this sentence again within SPAM_FAST_S. Short
  // text (tests, bot commands) never counts; replies do, so an @[name] prefix is
  // no way round it.
  const bool is_fast = sentence && self_age <= SPAM_FAST_S;

  bool url = false;
  for (size_t i = 0; i + 4 <= text_len && !url; i++) url = memcmp(&text[i], "http", 4) == 0;

  // Order and transforms match spamref.FEATURES and the training script.
  out[0] = log1pf((float)n_ch);
  out[1] = log1pf((float)gap);
  out[2] = (float)payload_len;
  out[3] = (float)hops;
  out[4] = (float)sender_len;
  out[5] = (float)up;
  out[6] = (float)low;
  out[7] = (float)dig;
  out[8] = (float)sym;
  out[9] = (float)sp;
  out[10] = is_new ? 1.0f : 0.0f;
  out[11] = (float)n_names;
  out[12] = log1pf((float)body_rep);
  out[13] = (float)text_len;
  out[14] = url ? 1.0f : 0.0f;
  out[15] = (float)new1h;
  out[16] = hub1h ? (float)new1h / (float)hub1h : 0.0f;
  out[17] = (float)odd;
  out[18] = (float)trans;
  out[19] = log1pf((float)self_rep);
  out[20] = line_conv ? 1.0f : 0.0f;
  // Only on a repeat: resends sent under a regular's name must not mark their own new lines.
  out[21] = self_rep ? log1pf((float)(fast_prev + (is_fast ? 1 : 0))) : 0.0f;
  out[22] = log1pf((float)name600);
  out[23] = log1pf((float)name1h);
  out[24] = log1pf((float)line_week);
  out[25] = is_new ? log1pf((float)hub_shape) : 0.0f;

  record(now_tick, hub, nh, bh, is_new, is_fast, shape);
}

uint8_t SpamScorer::score(uint32_t now_s, uint8_t first_hop, uint8_t chash, uint8_t hops, uint16_t payload_len,
                          const char* sender, size_t sender_len, const char* text, size_t text_len) {
  if (!warm_set) {   // first message since boot or reset: is the name memory warm?
    warm_until = names_loaded ? now_s : now_s + SPAM_WARMUP_S;
    warm_set = true;
  }
  warming = now_s < warm_until;
  float x[SPAM_NUM_FEATURES];
  observe(now_s, first_hop, chash, hops, payload_len, sender, sender_len, text, text_len, x);

  // SPAM_NUM_FEATURES -> SPAM_HIDDEN ReLU -> 1 sigmoid. Input scaling is folded into W1/B1.
  float z = SPAM_B2;
  for (int h = 0; h < SPAM_HIDDEN; h++) {
    float a = SPAM_B1[h];
    for (int f = 0; f < SPAM_NUM_FEATURES; f++) a += ((float)SPAM_W1Q[h][f] * SPAM_W1S[f]) * x[f];
    if (a > 0) z += ((float)SPAM_W2Q[h] * SPAM_W2S) * a;
  }
  const float p = 1.0f / (1.0f + expf(-z));
  uint8_t s = (uint8_t)(p * 100.0f + 0.5f);
  // Spam on sight (spamref.floor_applies): a convicted line from a new name or
  // while it is being pushed (this name reposting it, or 2+ earlier copies in the
  // window), so three throwaway posts cannot silence a familiar name using a
  // common line; SPAM_SELF_FLOOR copies of a sentence by one name (line_week
  // counts sentence copies, so radio tests like "test" never are); or a name with
  // SPAM_FAST_FLOOR fast resends repeating this same line (a regular's own new
  // lines are never floored by resends sent under their name). x[] holds log1p
  // of the counts, compared with log1p of the thresholds.
  const bool is_new = x[10] > 0.5f, self_rep = x[19] > 0.5f;
  const bool conv = x[20] > 0.5f && (is_new || self_rep || x[12] > 1.0f);
  const bool flood = x[19] >= log1pf((float)SPAM_SELF_FLOOR) && x[24] > 0.0f;
  if ((conv || flood || (x[21] >= log1pf((float)SPAM_FAST_FLOOR) && self_rep)) &&
      s < SPAM_CONV_FLOOR)
    s = SPAM_CONV_FLOOR;
  scored++;
  if (flags(s)) {
    flagged++;
    if (sender_len && is_new) {   // hold replies to a new flagged sender for a while (a familiar name
                                  // can be borrowed by an attacker to get replies to it held)
      recent[recent_next].name = fnv1a32((const uint8_t*)sender, sender_len);
      recent[recent_next].until_s = now_s + SPAM_FLAGGED_S;
      recent_next = (uint8_t)((recent_next + 1) % SPAM_FLAGGED_MAX);
    }
  }
  return s;
}

void SpamScorer::convRecord(uint32_t now_s, int k, uint8_t rec[8]) const {
  const uint32_t left = conv_until[k] > now_s ? conv_until[k] - now_s : 0;
  for (int i = 0; i < 4; i++) { rec[i] = (uint8_t)(conv_fp[k] >> (8 * i)); rec[4 + i] = (uint8_t)(left >> (8 * i)); }
}

void SpamScorer::convSet(uint32_t now_s, int k, const uint8_t rec[8]) {
  uint32_t fp = 0, left = 0;
  for (int i = 0; i < 4; i++) { fp |= (uint32_t)rec[i] << (8 * i); left |= (uint32_t)rec[4 + i] << (8 * i); }
  conv_fp[k] = fp;
  conv_until[k] = (left && left <= SPAM_CONV_S) ? now_s + left : 0;   // expired or implausible: empty
}

void SpamScorer::convRestore(uint32_t now_s, const uint8_t hdr[2]) {
  (void)now_s;
  conv_next = convHeaderValid(hdr) ? hdr[1] : 0;
}

uint16_t SpamScorer::convCount(uint32_t now_s) const {
  uint16_t n = 0;
  for (int k = 0; k < SPAM_CONV_MAX; k++) n += conv_until[k] > now_s;
  return n;
}

bool SpamScorer::mentionsFlagged(uint32_t now_s, const char* text, size_t text_len) const {
  for (size_t i = 0; i + 2 < text_len; i++) {
    if (text[i] != '@' || text[i + 1] != '[') continue;
    size_t j = i + 2;
    while (j < text_len && text[j] != ']') j++;
    if (j >= text_len) return false;
    const uint32_t h = fnv1a32((const uint8_t*)text + i + 2, j - i - 2);
    for (int k = 0; k < SPAM_FLAGGED_MAX; k++) {
      if (recent[k].until_s && recent[k].name == h && (int32_t)(recent[k].until_s - now_s) > 0) return true;
    }
    i = j;
  }
  return false;
}
