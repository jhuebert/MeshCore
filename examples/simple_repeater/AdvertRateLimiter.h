// AdvertRateLimiter.h: per-node advert repeat window for the simple_repeater
// packet filter: "an advert for each origin at most once every N hours".
// Personal fork feature, forked out of FilterRules so the window's state and
// CLI-facing counters have one home (see PacketFilter.h for the rule model).
//
// The history is a time-bucketed Bloom filter: a fixed bit array split into
// FILTER_ADVERT_BUCKETS buckets, one per time slice, with no per-origin
// timestamps and no eviction. A bucket is cleared and reused when the ring
// comes back around to it, so an origin is remembered for the configured
// window (rounded up to a whole number of slices) and then forgotten. There is
// no insertion cap: as the number of origins in the window grows, the filter
// answers "already seen" for some origins it has not seen (a false positive),
// which can hold that node's adverts back while a matching bucket is live.
//
// The core's seen table is a bounded ring, so it can forget an advert and offer
// it to the forwarding hook again; recordForward() re-tests the filter before
// counting it. The window state is RAM-only and starts empty on every boot.

#ifndef _ADVERT_RATE_LIMITER_H
#define _ADVERT_RATE_LIMITER_H

#include <Arduino.h>
#include <Mesh.h>

#include <string.h>

#include "PacketFilterConfig.h"

class AdvertRateLimiter {
  // One bit array per time bucket, 32-bit words for the set/test probes.
  uint32_t bits[FILTER_ADVERT_BUCKETS][FILTER_ADVERT_BUCKET_BYTES / 4];
  uint16_t inserts[FILTER_ADVERT_BUCKETS]; // live admissions per bucket
  uint32_t last_epoch;  // time slice that `current` (and the ring) is on
  uint16_t hours;       // per-node advert repeat window; 0 = off
  uint32_t drops;       // adverts dropped by the limiter (RAM-only)
  uint16_t current;     // bucket receiving new admissions (holds any tunable count)

public:
  AdvertRateLimiter();

  uint16_t getHours() const { return hours; }
  void setHours(uint16_t h);
  int getCacheCount(uint64_t now_millis);
  uint32_t getDrops() const { return drops; }
  void resetDrops() { drops = 0; }

  // back to a freshly constructed limiter (empty cache, window off, no drops)
  void reset() {
    clearCache();
    hours = 0;
    drops = 0;
  }

  // True if the Bloom filter indicates the origin was already RELAYED inside
  // the current window. It records no admission, because relaying is decided
  // after the stock forwarding checks. Recording here would spend a node's 48 h
  // budget on adverts that never got forwarded: a repeater left in `set off`, or
  // refusing them for hop-limit/region/loop reasons, would silently stop
  // relaying those nodes for the rest of the window.
  bool wouldDrop(const mesh::Packet* pkt, uint64_t now_millis);

  // Record that this origin's advert was admitted for relay, starting its
  // window. Called from the successful end of the forwarding hook, never from
  // the check.
  void recordForward(const mesh::Packet* pkt, uint64_t now_millis);

  // Drop the cache entirely.
  void clearCache();

private:
  // Move the ring forward to `now_min` (minutes since boot), clearing buckets
  // that fell out of the window. A backwards jump, or a jump of a whole window
  // or more, clears everything.
  void advance(uint32_t now_min);
  // Set the FILTER_ADVERT_HASHES bits at these offsets in one bucket, or test
  // whether all of them are already set there.
  bool probe(const uint32_t* offsets, int bucket, bool set);
  // True if any bucket holds all the origin's probes (the Bloom membership test).
  bool present(const uint32_t* offsets);
  // Slice length in minutes: the window divided into FILTER_ADVERT_BUCKETS - 1
  // parts, rounded up, so a full window is never shorter than `hours`.
  uint32_t sliceMinutes() const;
};

static_assert(sizeof(AdvertRateLimiter) <= 4200,
              "advert limiter must stay near 4 KiB");

#endif // _ADVERT_RATE_LIMITER_H
