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
// per name, double hashed from one 32-bit hash). Feature extraction
// is bit-exact with ml/spamref.py, which generated the training features, so
// the model sees on-air exactly what it was trained on.
//
// The repeater can only score what it can decrypt: Public, and #hashtag
// channels in the filter's channel store. Private channels and DMs pass
// through unscored.
#ifndef _SPAM_SCORER_H
#define _SPAM_SCORER_H

#include <stdint.h>
#include <stddef.h>

#ifndef SPAM_RING
  #define SPAM_RING 512              // event ring entries, 8 B each
#endif
#ifndef SPAM_BLOOM_BITS
  #define SPAM_BLOOM_BITS 32768      // per generation; two generations
#endif
#define SPAM_BLOOM_K       3
#define SPAM_LEARN_BURST   1         // once another new name came via a hub this hour, new names there are not learned
#define SPAM_TICK_S        4         // ring time unit: u16 ticks wrap every ~72 h
#define SPAM_BLOOM_ROTATE_S (7UL * 86400UL)
#define SPAM_W_HUB_S       600
#define SPAM_W_HOUR_S      3600
#define SPAM_W_BODY_S      (6UL * 3600UL)
#define SPAM_GAP_CAP_S     3600
#define SPAM_NAMES_CAP     32
#define SPAM_NUM_FEATURES  19

// Name memory across reboots. The model leans on "never seen this sender name"
// (the rotating-name campaigns), so an empty memory after a reboot makes every
// regular look new. The filter saves the Bloom filter (SPAM_NAMES_BYTES) to
// flash and restores it at boot; with nothing restored, the scorer still
// scores and flags but does not drop for SPAM_WARMUP_S.
#define SPAM_NAMES_HDR     6         // version, current generation, u32 s until rotation
#define SPAM_NAMES_VERSION 2         // 2: 32-bit name hash, K bits per name
#define SPAM_NAMES_BYTES   (2 * SPAM_BLOOM_BITS / 8)
#ifndef SPAM_WARMUP_S
  #define SPAM_WARMUP_S    (24UL * 3600UL)
#endif

#define SPAM_MODE_OFF      0
#define SPAM_MODE_SHADOW   1   // score and count, never drop
#define SPAM_MODE_DROP     2

// Mode a node starts in when no saved spam config exists. A build can set
// -D SPAM_DEFAULT_MODE=1 to ship in shadow mode; a saved config always wins.
#ifndef SPAM_DEFAULT_MODE
  #define SPAM_DEFAULT_MODE SPAM_MODE_OFF
#endif

class SpamScorer {
  struct Event {
    uint16_t t;      // SPAM_TICK_S ticks
    uint16_t hub;    // first-hop byte << 8 | channel hash
    uint16_t name;   // fnv1a16(sender)
    uint16_t body;   // fnv1a16(normalised text)
  };
  Event ring[SPAM_RING];
  uint8_t new_bits[(SPAM_RING + 7) / 8];
  uint16_t head, used;
  uint8_t bloom[2][SPAM_BLOOM_BITS / 8];
  uint8_t cur;
  bool rotate_set;
  uint32_t rotate_at;
  bool last_set;
  uint32_t last_s;     // time of the last message: a long gap clears the ring (u16 ticks wrap)

  bool names_loaded;   // memory restored from flash since the last reset
  bool warm_set, warming;
  uint32_t warm_until;

  uint8_t mode;
  uint8_t threshold;   // 0..100
  uint32_t scored, flagged;

  bool bloomTest(uint32_t h, uint32_t now_s);
  void bloomSet(uint32_t h);
  void record(uint16_t t, uint16_t hub, uint16_t name, uint16_t body, bool is_new);

public:
  SpamScorer();
  void reset();   // forget all history (counters kept)

  // Feature extraction only, for tests and parity checks against spamref.py.
  // Records the message, so call it exactly once per message.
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

  // Name memory persistence (no filesystem here; the filter does the I/O).
  void namesHeader(uint32_t now_s, uint8_t out[SPAM_NAMES_HDR]) const;
  const uint8_t* namesData() const { return &bloom[0][0]; }
  uint8_t* namesBuffer() { return &bloom[0][0]; }
  static bool namesHeaderValid(const uint8_t hdr[SPAM_NAMES_HDR]);
  // After namesBuffer() was filled: adopt it, or forget it if the header is bad.
  bool namesRestored(uint32_t now_s, const uint8_t hdr[SPAM_NAMES_HDR]);
  bool isWarming() const { return warming; }
  bool namesLoaded() const { return names_loaded; }
  uint32_t warmRemaining(uint32_t now_s) const {
    if (!warm_set) return names_loaded ? 0 : SPAM_WARMUP_S;   // nothing scored yet
    return now_s < warm_until ? warm_until - now_s : 0;
  }

  static uint32_t fnv1a32(const uint8_t* data, size_t len);
  static uint16_t fnv1a16(const uint8_t* data, size_t len);
  static uint16_t bodyHash(const char* text, size_t len);
};

#endif
