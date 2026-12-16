// SpamScorer.h: behaviour-based flood scoring for decrypted group text.
//
// A tiny fixed-size model ("System One": one forward pass, typed output, no
// generation) scores each decrypted Public/#hashtag message 0..100 for how
// much it looks like flooding: identity rotation, bursts through one first-hop
// repeater, near-identical text repeated. It never judges what a message says,
// only how it is being sent.
//
// State is fixed at build time: an event ring of recent messages (8 B each)
// and a two-generation Bloom filter of sender-name hashes (SPAM_BLOOM_K bits
// per name, double hashed from one 32-bit hash). Counts and lengths are
// log1p-transformed; ratios and binaries stay raw. Slots 5 to 9 and 17/18
// carry hub-total, distinct line senders, new-name posts of this line, other
// new names via the hub, hub burst share, sender burst share and distinct
// bodies per sender, all from counters the ring scan already maintains.
// Slot 25 is a soft resend signal: this name's repeats of this line when its
// latest copy is within SPAM_W_RESEND_S. The small log/exp approximations in
// SpamScorer.cpp keep the on-air scores within rounding of the trainer.
//
// The repeater can only score what it can decrypt: Public, and #hashtag
// channels in the filter's channel store. Private channels and DMs pass
// through unscored.
#ifndef _SPAM_SCORER_H
#define _SPAM_SCORER_H

#include <stdint.h>
#include <stddef.h>
#include "BloomRing.h"

#ifndef SPAM_RING
  #define SPAM_RING 512              // event ring entries, 8 B each
#endif
#ifndef SPAM_BLOOM_BITS
  #define SPAM_BLOOM_BITS 32768      // per generation; two generations
#endif
#define SPAM_BLOOM_K       3
#define SPAM_LEARN_BURST   1         // once another new name came via a hub this hour, new names there are not learned
#define SPAM_TICK_S        4         // ring time unit: u16 ticks wrap every ~72 h
#define SPAM_WORD_MIN      3         // letters in a word for the word-set fingerprint
#define SPAM_WORDS_MIN     4         // words before the word-set fingerprint is used
#define SPAM_CONV_MAX      128       // convicted lines remembered (32-bit word-set fingerprint + expiry)
#define SPAM_CONV_S        (7UL * 86400UL)
#define SPAM_CONV_FLOOD    10        // one sender's copies of a line in the body window that convict it
#define SPAM_CONV_NAMES    3         // distinct names posting a line in the window that convict it...
#define SPAM_CONV_NEW      2         // ...when this many of its posts (this one included) came from new names
#define SPAM_CONV_FLOOR    100       // a convicted line scores at least this: spam on sight, from any name
#define SPAM_FAST_S        20        // a name resending its own sentence within this is a fast resend
#define SPAM_FAST_W_S      3600      // fast resends by one name are counted over this window, across lines
#define SPAM_FAST_FLOOR    5         // fast resends in the hour that make a repeat of the same line spam on sight
#define SPAM_SELF_FLOOR    10        // one name's copies of a line in the body window that make the next spam on sight
#define SPAM_BLOOM_ROTATE_S (7UL * 86400UL)
#define SPAM_W_HUB_S       600
#define SPAM_W_30M_S       1800
#define SPAM_W_HOUR_S      3600
#define SPAM_W_BODY_S      (6UL * 3600UL)
#define SPAM_GAP_CAP_S     3600
#define SPAM_NAMES_CAP     32
#define SPAM_LINE_NAMES_CAP 8   // distinct other senders of this line kept for the feature output
#define SPAM_W_RESEND_S    300  // slot 25: latest same-name copy within this counts as a soft resend
#define SPAM_NUM_FEATURES  30

// Name memory is RAM-only: a reboot starts with an empty Bloom filter. While
// warming up, the new-name term is ramped in by max(elapsed/SPAM_WARMUP_S,
// learned_names/128) and drops wait for the same completion rule.
#ifndef SPAM_WARMUP_S
  #define SPAM_WARMUP_S    (24UL * 3600UL)
#endif

#define SPAM_MODE_OFF      0
#define SPAM_MODE_SHADOW   1   // score and count, never drop
#define SPAM_MODE_DROP     2

// Mode/threshold a node starts with when no saved config exists. A build can
// set -D SPAM_DEFAULT_MODE=1 to ship in shadow mode; a saved config always wins.
#ifndef SPAM_DEFAULT_MODE
  #define SPAM_DEFAULT_MODE SPAM_MODE_OFF
#endif
#define SPAM_DEFAULT_THRESHOLD 80

class SpamScorer {
  struct Event {
    uint16_t t;      // SPAM_TICK_S ticks
    uint16_t hub;    // first-hop byte << 8 | channel hash
    uint16_t name;   // fnv1a16(sender)
    uint16_t body;   // bodyHash(text): word-set or character fingerprint
  };
  Event ring[SPAM_RING];
  uint8_t new_bits[(SPAM_RING + 7) / 8];
  uint8_t fast_bits[(SPAM_RING + 7) / 8];   // the event was a fast resend of a sentence (fast_rep)
  uint16_t head, used;
  BloomRing<2, SPAM_BLOOM_BITS / 8, SPAM_BLOOM_K> names;   // generations of sender-name hashes
  uint8_t cur;
  bool rotate_set;
  uint32_t rotate_at;
  bool last_set;
  uint32_t last_s;     // time of the last message: a long gap clears the ring (u16 ticks wrap)

  bool warm_set, warming;
  uint32_t warm_until;

  uint8_t mode;
  uint8_t threshold;   // 0..100
  uint16_t learned_names;   // distinct new names learned since boot (volume side of the warm-up ramp)
  bool last_sentence;       // the last scored text was a sentence (word-set fingerprint applies)
  // Runtime-swappable model weights, initialized from the compiled defaults.
  // Sized for the maximum shape the blob format allows (8 hidden, 30 features).
  int8_t mw1q[8][30];
  float mw1s[30];
  float mb1[8];
  float mw2[8];
  float mb2;
  uint8_t mrf[30];
  uint8_t mhidden;
  uint8_t mnfeat;
  uint32_t scored, flagged;
  // Convicted lines: flooded by one sender or pushed by several names, any name
  // posting one later is marked. Days, not hours: kept across ring clears.
  uint32_t conv_fp[SPAM_CONV_MAX], conv_until[SPAM_CONV_MAX];
  uint8_t conv_next;

  bool bloomTest(uint32_t h, uint32_t now_s);
  void bloomSet(uint32_t h);
  void record(uint16_t t, uint16_t hub, uint16_t name, uint16_t body, bool is_new, bool is_fast);

public:
  SpamScorer();
  void reset();   // forget all history (counters kept)

  // Feature extraction only, for tests and parity checks against the
  // reference implementation. Records the message, so call it exactly once
  // per message.
  void observe(uint32_t now_s, uint8_t first_hop, uint8_t chash, uint8_t hops, uint16_t payload_len,
               const char* sender, size_t sender_len, const char* text, size_t text_len,
               float out[SPAM_NUM_FEATURES]);

  // Observe one decrypted group text and return its flood score, 0..100.
  uint8_t score(uint32_t now_s, uint8_t first_hop, uint8_t chash, uint8_t hops, uint16_t payload_len,
                const char* sender, size_t sender_len, const char* text, size_t text_len);

  // True when the operator's mode says this score should be dropped.
  // Never while warming up: a cold name memory makes regulars look new.
  bool shouldDrop(uint8_t s) const { return mode == SPAM_MODE_DROP && s >= threshold && !warming; }
  bool flags(uint8_t s) const { return mode != SPAM_MODE_OFF && s >= threshold; }

  uint8_t getMode() const { return mode; }
  void setMode(uint8_t m) { mode = m <= SPAM_MODE_DROP ? m : SPAM_MODE_OFF; }
  uint8_t getThreshold() const { return threshold; }
  void setThreshold(uint8_t t) { threshold = t > 100 ? 100 : t; }
  uint32_t getScored() const { return scored; }
  uint32_t getFlagged() const { return flagged; }
  void resetCounters() { scored = flagged = 0; }

  void resetConfig();
  bool isWarming() const { return warming; }
  uint32_t warmRemaining(uint32_t now_s) const {
    if (!warm_set) return SPAM_WARMUP_S;   // nothing scored yet
    if (learned_names >= 128) return 0;
    return now_s < warm_until ? warm_until - now_s : 0;
  }
  void resetModelWeights();
  bool setModelWeights(const uint8_t* blob, size_t len);
  // Byte sink for modelBlobEmit: the caller owns the destination (a buffer,
  // or a config writer), so serializing a blob never needs scratch RAM here.
  typedef void (*BlobSink)(void* ctx, const uint8_t* data, size_t len);
  void modelBlobEmit(BlobSink sink, void* ctx) const;
  size_t modelBlobLen() const {
    return 8 + (size_t)mnfeat + (size_t)mhidden * (size_t)mnfeat +
           4 * ((size_t)mnfeat + 2 * (size_t)mhidden + 1);
  }
  size_t modelBlob(uint8_t* out) const;
  static const size_t MODEL_BLOB_MAX = 466;   // worst case: header + RF + 8x30 weights + scales/biases

  static uint32_t fnv1a32(const uint8_t* data, size_t len);
  static uint32_t fnv1a32Continue(uint32_t h, const uint8_t* data, size_t len);
  static uint16_t fnv1a16(const uint8_t* data, size_t len);
  static uint16_t bodyHash(const char* text, size_t len);
  // The 32-bit word-set sum behind bodyHash(); false for text under SPAM_WORDS_MIN words.
  static bool words32(const char* text, size_t len, uint32_t* out);
};

#endif
