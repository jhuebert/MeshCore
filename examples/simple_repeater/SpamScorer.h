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
#define SPAM_FLAGGED_MAX   16        // recently flagged senders whose replies are held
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
#define SPAM_WEEK_W        1024      // line-week sketch: 2 rows of 4-bit counters (1 KB)
#define SPAM_WEEK_HALF_S   302400UL  // every counter is halved every 3.5 days, so a line fades over about a week
#define SPAM_CONV_VERSION  1
#define SPAM_CONV_BYTES    (2 + SPAM_CONV_MAX * 8)   // version, next slot, then {fp u32, seconds left u32}
#define SPAM_FLAGGED_S     1800      // how long a flagged sender's replies are held
#define SPAM_BLOOM_ROTATE_S (7UL * 86400UL)
#define SPAM_W_HUB_S       600
#define SPAM_W_HOUR_S      3600
#define SPAM_W_BODY_S      (6UL * 3600UL)
#define SPAM_GAP_CAP_S     3600
#define SPAM_NAMES_CAP     32
#define SPAM_NUM_FEATURES  26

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
    uint16_t body;   // bodyHash(text): word-set or character fingerprint
  };
  Event ring[SPAM_RING];
  uint8_t new_bits[(SPAM_RING + 7) / 8];
  uint8_t fast_bits[(SPAM_RING + 7) / 8];   // the event was a fast resend of a sentence (fast_rep)
  uint8_t shapes[SPAM_RING];                 // shapeByte(sender) per event
  // Line-week sketch: how often a sentence (no mentions) was seen over about a
  // week, any name. Count-min, 2 rows of 4-bit saturating counters. RAM only.
  uint8_t week[2][SPAM_WEEK_W / 2];
  bool week_set;
  uint32_t week_at;   // next halving
  uint16_t head, used;
  BloomRing<2, SPAM_BLOOM_BITS / 8, SPAM_BLOOM_K> names;   // generations of sender-name hashes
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
  // Senders flagged in the last SPAM_FLAGGED_S: replies that mention them
  // (@[name], e.g. bots answering a flood) are held too. RAM only.
  struct Flagged { uint32_t name; uint32_t until_s; };
  Flagged recent[SPAM_FLAGGED_MAX];
  uint8_t recent_next;
  // Convicted lines: flooded by one sender or pushed by several names, any name
  // posting one later is marked. Days, not hours: kept across ring clears and
  // saved by the filter (convRecord/convSet), as seconds left (uptime restarts).
  uint32_t conv_fp[SPAM_CONV_MAX], conv_until[SPAM_CONV_MAX];
  uint8_t conv_next;

  bool bloomTest(uint32_t h, uint32_t now_s);
  void bloomSet(uint32_t h);
  void record(uint16_t t, uint16_t hub, uint16_t name, uint16_t body, bool is_new, bool is_fast, uint8_t shape);
  void weekClock(uint32_t now_s);     // halve the line-week sketch when due
  uint8_t lineWeek(uint32_t w32);     // count so far, then add this copy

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

  // True when the text mentions (@[name]) a sender flagged in the last
  // SPAM_FLAGGED_S. The replying account is not marked: a bot answering a
  // flood is doing its job; only the echo of the flood is held.
  bool mentionsFlagged(uint32_t now_s, const char* text, size_t text_len) const;
  bool shouldDropReply() const { return mode == SPAM_MODE_DROP && !warming; }

  uint8_t getMode() const { return mode; }
  void setMode(uint8_t m) { mode = m <= SPAM_MODE_DROP ? m : SPAM_MODE_OFF; }
  uint8_t getThreshold() const { return threshold; }
  void setThreshold(uint8_t t) { threshold = t > 100 ? 100 : t; }
  uint32_t getScored() const { return scored; }
  uint32_t getFlagged() const { return flagged; }
  void resetCounters() { scored = flagged = 0; }

  // Name memory persistence (no filesystem here; the filter does the I/O).
  void namesHeader(uint32_t now_s, uint8_t out[SPAM_NAMES_HDR]) const;
  const uint8_t* namesData() const { return names.data(); }
  uint8_t* namesBuffer() { return names.data(); }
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
  // The 32-bit word-set sum behind bodyHash(); false for text under SPAM_WORDS_MIN words.
  static bool words32(const char* text, size_t len, uint32_t* out);
  // Convicted-line memory for saving: header then SPAM_CONV_MAX 8-byte records.
  void convHeader(uint8_t hdr[2]) const { hdr[0] = SPAM_CONV_VERSION; hdr[1] = conv_next; }
  void convRecord(uint32_t now_s, int k, uint8_t rec[8]) const;
  static bool convHeaderValid(const uint8_t hdr[2]) { return hdr[0] == SPAM_CONV_VERSION && hdr[1] < SPAM_CONV_MAX; }
  void convRestore(uint32_t now_s, const uint8_t hdr[2]);   // after convSet() for every record
  void convSet(uint32_t now_s, int k, const uint8_t rec[8]);
  uint16_t convCount(uint32_t now_s) const;
};

#endif
