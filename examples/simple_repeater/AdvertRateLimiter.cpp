// AdvertRateLimiter.cpp: see AdvertRateLimiter.h for the design overview.

#include "AdvertRateLimiter.h"

// 64-bit FNV-1a over the origin's full 32-byte public key, then the splitmix64
// finalizer so both halves of the result are well mixed. Hashing the whole key
// (rather than sampling a few bytes) means two vanity-ground keys are no more
// likely to collide than any other pair, and a false positive is just the usual
// Bloom-filter odds.
static uint64_t originHash(const mesh::Packet* pkt) {
  uint64_t h = 0xcbf29ce484222325ULL;
  for (int i = 0; i < 32; i++) {
    h ^= pkt->payload[i];
    h *= 0x100000001b3ULL;
  }
  h ^= h >> 30;
  h *= 0xbf58476d1ce4e5b9ULL;
  h ^= h >> 27;
  h *= 0x94d049bb133111ebULL;
  h ^= h >> 31;
  return h;
}

// The limiter's clock: minute-granular uptime, folded from the 64-bit
// monotonic uptime both callers receive.
static uint32_t minutesSinceBoot(uint64_t now_millis) {
  return (uint32_t)(now_millis / 60000ULL);
}

AdvertRateLimiter::AdvertRateLimiter() {
  reset();
}

void AdvertRateLimiter::clearCache() {
  memset(bits, 0, sizeof(bits));
  memset(inserts, 0, sizeof(inserts));
  last_epoch = 0;
  current = 0;
}

uint32_t AdvertRateLimiter::sliceMinutes() const {
  const uint32_t window_min = (uint32_t)hours * 60;
  const uint32_t slice = (window_min + (FILTER_ADVERT_BUCKETS - 1) - 1) /
                         (FILTER_ADVERT_BUCKETS - 1);
  return slice > 0 ? slice : 1;
}

void AdvertRateLimiter::advance(uint32_t now_min) {
  const uint32_t epoch = now_min / sliceMinutes();
  if (epoch == last_epoch) return;
  if (epoch < last_epoch || epoch - last_epoch >= FILTER_ADVERT_BUCKETS) {
    // A backwards clock, or a gap of a whole window or more: nothing in the
    // ring can still be live.
    clearCache();
  } else {
    // Retire one bucket per elapsed slice; the ring keeps the newest
    // FILTER_ADVERT_BUCKETS - 1 buckets plus the one being filled.
    for (uint32_t e = last_epoch; e != epoch; e++) {
      current = (uint8_t)((current + 1) % FILTER_ADVERT_BUCKETS);
      memset(bits[current], 0, sizeof(bits[current]));
      inserts[current] = 0;
    }
  }
  last_epoch = epoch;
}

bool AdvertRateLimiter::probe(const mesh::Packet* pkt, uint8_t bucket, bool set) {
  const uint64_t hash = originHash(pkt);
  const uint32_t h1 = (uint32_t)hash;
  const uint32_t h2 = ((uint32_t)(hash >> 32)) | 1u;   // odd, so it walks the whole array
  const uint32_t base = h1 ^ (0x9e3779b9u * (uint32_t)(bucket + 1));
  uint32_t* words = bits[bucket];
  for (uint8_t i = 0; i < FILTER_ADVERT_HASHES; i++) {
    const uint32_t bit = (base + (uint32_t)i * h2) &
                         (FILTER_ADVERT_BUCKET_BYTES * 8u - 1u);
    const uint32_t mask = 1u << (bit & 31u);
    if (set) {
      words[bit >> 5] |= mask;
    } else if (!(words[bit >> 5] & mask)) {
      return false;   // one clear probe proves this bucket is not a match
    }
  }
  return true;
}

bool AdvertRateLimiter::present(const mesh::Packet* pkt) {
  for (uint8_t b = 0; b < FILTER_ADVERT_BUCKETS; b++) {
    if (probe(pkt, b, false)) return true;
  }
  return false;
}

int AdvertRateLimiter::getCacheCount() const {
  uint32_t total = 0;
  for (uint8_t b = 0; b < FILTER_ADVERT_BUCKETS; b++) total += inserts[b];
  return (int)total;   // live admissions only; may exceed the old 512-entry ring
}

void AdvertRateLimiter::setHours(uint16_t h) {
  // The slice length changes with the window, so old buckets no longer mean
  // anything: changing the window always starts a clean history.
  if (h != hours) {
    clearCache();
    hours = h;
  }
}

bool AdvertRateLimiter::wouldDrop(const mesh::Packet* pkt, uint64_t now_millis) {
  if (hours == 0) return false;   // limiter off: nothing is ever suppressed
  advance(minutesSinceBoot(now_millis));
  if (present(pkt)) {
    drops++;
    return true;   // already relayed in this window: suppress the repeat
  }
  return false;
}

void AdvertRateLimiter::recordForward(const mesh::Packet* pkt, uint64_t now_millis) {
  if (hours == 0) return;   // limiter off: keep no history at all
  advance(minutesSinceBoot(now_millis));
  if (present(pkt)) return;   // already counted (e.g. the clock crossed a slice)
  probe(pkt, current, true);
  if (inserts[current] != UINT16_MAX) inserts[current]++;
}
