// BloomRing.h: a fixed ring of Bloom-filter bit arrays ("generations").
//
// Shared by the advert rate limiter (time buckets) and the spam scorer's name
// memory (weekly generations). The ring only stores bits: each caller derives
// its own K bit offsets (below BYTES * 8) from its own hash, and decides when a
// generation is retired with clear(g). Membership is "all K offsets set in one
// generation", tested in one generation or in any of them.
#pragma once

#include <stdint.h>
#include <string.h>

template <int GENS, int BYTES, int K>
class BloomRing {
  static_assert(GENS >= 1 && K >= 1, "a Bloom ring needs a generation and a probe");
  static_assert(BYTES >= 1 && (BYTES & (BYTES - 1)) == 0, "generation size must be a power of two");
  uint8_t bits[GENS][BYTES];

public:
  static const uint32_t BITS = (uint32_t)BYTES * 8u;

  void clearAll() { memset(bits, 0, sizeof(bits)); }
  void clear(int g) { memset(bits[g], 0, BYTES); }

  void set(int g, const uint32_t off[K]) {
    for (int i = 0; i < K; i++) bits[g][off[i] >> 3] |= (uint8_t)(1u << (off[i] & 7u));
  }
  bool test(int g, const uint32_t off[K]) const {
    for (int i = 0; i < K; i++) {
      if (!(bits[g][off[i] >> 3] >> (off[i] & 7u) & 1u)) return false;   // one clear bit rules it out
    }
    return true;
  }
  bool testAny(const uint32_t off[K]) const {
    for (int g = 0; g < GENS; g++) {
      if (test(g, off)) return true;
    }
    return false;
  }

  // Raw bytes, generation after generation, for saving and restoring.
  uint8_t* data() { return &bits[0][0]; }
  const uint8_t* data() const { return &bits[0][0]; }
};
