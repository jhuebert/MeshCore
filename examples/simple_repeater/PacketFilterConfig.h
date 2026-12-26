// PacketFilterConfig.h — build-time tunables for the repeater packet filter.
//
// All capacity numbers live here so they can be tuned per build without
// touching any other file. Every value has an #ifndef default; override via
// build_flags (e.g. in platformio.local.ini: -DFILTER_MAX_RULES=32) or by
// editing the defaults below.
//
// NOTE: FILTER_PATH_HASH_SLOTS, FILTER_REGION_LIST_LEN, FILTER_SENDER_PATTERN_LEN
// and FILTER_TEXT_PATTERN_LEN are not just capacities: all four live inside
// FilterRule, so changing any of them moves every field after it and a config
// written by one build would not load in another. PacketFilter.h static_asserts
// refuse to build when that happens; raising one is a layout change that needs
// a FILTER_CFG_VERSION bump plus migration code in load(), not an edit to this
// file alone.

#ifndef _PACKET_FILTER_CONFIG_H
#define _PACKET_FILTER_CONFIG_H

#ifndef FILTER_MAX_RULES
  #define FILTER_MAX_RULES 32          // rule slots (~216 B each, incl. patterns)
#endif

#ifndef FILTER_MAX_CHANNELS
  #define FILTER_MAX_CHANNELS 32       // keyed channel store entries
#endif

#ifndef FILTER_CHAN_NAME_LEN
  #define FILTER_CHAN_NAME_LEN 16      // channel name storage length (NUL incl.)
#endif

// Advert rate limiter: a time-bucketed Bloom filter. These values tune RAM and
// the false-positive rate only; the limiter is RAM-only and nothing here is
// persisted, so changing them does not change the config format.
#ifndef FILTER_ADVERT_BUCKETS
  #define FILTER_ADVERT_BUCKETS 8       // time buckets in the window ring
#endif

#ifndef FILTER_ADVERT_BUCKET_BYTES
  #define FILTER_ADVERT_BUCKET_BYTES 512 // 8 x 512 = 4 KiB of bits
#endif

#ifndef FILTER_ADVERT_HASHES
  #define FILTER_ADVERT_HASHES 8        // bit probes per origin per bucket
#endif

static_assert(FILTER_ADVERT_BUCKETS >= 2, "advert limiter needs at least two buckets");
static_assert(FILTER_ADVERT_BUCKET_BYTES >= 4,
              "advert bucket must hold at least one 32-bit word");
static_assert(FILTER_ADVERT_BUCKET_BYTES % 4 == 0,
              "advert bucket must be a whole number of 32-bit words");
static_assert((FILTER_ADVERT_BUCKET_BYTES & (FILTER_ADVERT_BUCKET_BYTES - 1)) == 0,
              "advert bucket size must be a power of two for the bit mask");
static_assert(FILTER_ADVERT_HASHES >= 1, "advert limiter needs at least one hash");

#ifndef FILTER_SENDER_PATTERN_LEN
  #define FILTER_SENDER_PATTERN_LEN 32 // sender regex storage length (NUL incl.)
#endif

#ifndef FILTER_TEXT_PATTERN_LEN
  #define FILTER_TEXT_PATTERN_LEN 64   // text regex storage length (NUL incl.)
#endif

#ifndef FILTER_PATTERN_MAX_ALTS
  // Alternatives ('|'-separated) allowed per sender=/text= pattern. A parse
  // limit, not a stored field: it does not affect the persisted record layout.
  #define FILTER_PATTERN_MAX_ALTS 8
#endif

#ifndef FILTER_REGION_LIST_LEN
  #define FILTER_REGION_LIST_LEN 32    // region= comma list storage length (NUL incl.)
#endif

#ifndef FILTER_PATH_HASH_SLOTS
  #define FILTER_PATH_HASH_SLOTS 4     // path chain hashes per rule (4 B each)
#endif

#ifndef FILTER_SRC_MAX
  #define FILTER_SRC_MAX 4             // src= hash entries per rule (1 B each)
#endif
static_assert(FILTER_SRC_MAX >= 1 && FILTER_SRC_MAX <= 255,
              "src list must fit its uint8 count");

// Per-packet receive RSSI cache slots (RAM-only). The simple_repeater pool has
// 32 packets, so 32 slots can hold every packet waiting in the inbound queue.
#ifndef FILTER_RSSI_SLOTS
  #define FILTER_RSSI_SLOTS 32
#endif
static_assert(FILTER_RSSI_SLOTS >= 1, "RSSI cache needs at least one slot");

// Dead-pair backoff: unanswered flood REQ / ANON_REQ pair tracking. All state
// is RAM-only and the thresholds are fixed constants, matching ZephCore's
// dead-pair filter. Tunables live here so they can become config fields later
// without touching call sites.
#ifndef DEADPAIR_SLOTS
  #define DEADPAIR_SLOTS 128
#endif
#ifndef DEADPAIR_DEAD_AFTER
  #define DEADPAIR_DEAD_AFTER 8        // unanswered requests before a pair is dead
#endif
#ifndef DEADPAIR_SPAN_MIN
  #define DEADPAIR_SPAN_MIN 120        // ... spread over at least this many minutes
#endif
#ifndef DEADPAIR_HOLD_MIN
  #define DEADPAIR_HOLD_MIN 60         // a dead pair: one forwarded probe per hold
#endif
#ifndef DEADPAIR_TIMEOUT_MIN
  #define DEADPAIR_TIMEOUT_MIN (7 * 24 * 60)  // forgotten when unheard this long
#endif
#ifndef DEADPAIR_KEEP_DEAD_MIN
  #define DEADPAIR_KEEP_DEAD_MIN (6 * 60)     // recently dead pairs outrank live ones this long
#endif
#ifndef DEADPAIR_STREAK_MAX
  #define DEADPAIR_STREAK_MAX 31
#endif
// Sweeper rule (ZephCore ADR 0018 D7): a requester unanswered by many targets.
#ifndef DEADPAIR_RQ_SLOTS
  #define DEADPAIR_RQ_SLOTS 16          // tracked requesters across all targets
#endif
#ifndef DEADPAIR_SWEEP_AFTER
  #define DEADPAIR_SWEEP_AFTER 16       // unanswered requests from one requester
#endif
#ifndef DEADPAIR_SWEEP_TARGETS
  #define DEADPAIR_SWEEP_TARGETS 8      // ... to at least this many target buckets
#endif
#ifndef DEADPAIR_RQ_IDLE_MIN
  #define DEADPAIR_RQ_IDLE_MIN (24 * 60)  // a requester is forgotten when unheard this long
#endif

static_assert(DEADPAIR_SLOTS >= 1, "dead-pair table needs at least one slot");
static_assert(DEADPAIR_DEAD_AFTER >= 1 && DEADPAIR_DEAD_AFTER <= 255,
              "dead-pair streak threshold must fit a byte");
static_assert(DEADPAIR_SPAN_MIN >= 1 && DEADPAIR_SPAN_MIN <= 65535,
              "dead-pair span must fit the minute clock");
static_assert(DEADPAIR_HOLD_MIN >= 1 && DEADPAIR_HOLD_MIN <= 65535,
              "dead-pair probe hold must fit the minute clock");
static_assert(DEADPAIR_TIMEOUT_MIN >= 1 && DEADPAIR_TIMEOUT_MIN <= 65535,
              "dead-pair timeout must fit the minute clock");
static_assert(DEADPAIR_KEEP_DEAD_MIN <= 65535,
              "dead-pair dead retention must fit the minute clock");
static_assert(DEADPAIR_STREAK_MAX >= DEADPAIR_DEAD_AFTER && DEADPAIR_STREAK_MAX <= 255,
              "dead-pair streak cap must be at least the dead threshold");
static_assert(DEADPAIR_RQ_SLOTS >= 1, "sweeper requester table needs at least one slot");
static_assert(DEADPAIR_SWEEP_AFTER >= 1 && DEADPAIR_SWEEP_AFTER <= 255,
              "sweeper request threshold must fit a byte");
static_assert(DEADPAIR_SWEEP_TARGETS >= 1 && DEADPAIR_SWEEP_TARGETS <= 32,
              "sweeper target threshold must fit the 32-bit target set");
static_assert(DEADPAIR_RQ_IDLE_MIN >= 1 && DEADPAIR_RQ_IDLE_MIN <= 65535,
              "requester idle timeout must fit the minute clock");

#endif // _PACKET_FILTER_CONFIG_H
