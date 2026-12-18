// SpamScorer.h: behaviour-based flood scoring for decrypted group text.
//
// Fork-owned SpamGuard-lite scorer. It judges how a message is sent, not what
// it says: new/random names, sender rate and repeated lines, hub new-name
// surges, short line campaigns, fast resends and convicted lines. All learned
// state is RAM-only and bounded; the small state object is allocated lazily on
// the heap so classic ESP32 boards keep their static DRAM for the rest of the
// firmware. A tiny fixed-point linear score combines the bounded signals
// alongside the hard floors.
//
// Only decrypted group text is seen: Public and #hashtag channels in the
// filter's channel store. A missing heap allocation fails open: the scorer
// reports no score and never drops.
#ifndef _SPAM_SCORER_H
#define _SPAM_SCORER_H

#include <stddef.h>
#include <stdint.h>

#ifndef SPAM_DEFAULT_MODE
  #define SPAM_DEFAULT_MODE 0   // 0 = off, 1 = shadow, 2 = drop
#endif
#ifndef SPAM_DEFAULT_THRESHOLD
  #define SPAM_DEFAULT_THRESHOLD 80
#endif
#ifndef SPAM_WARMUP_S
  #define SPAM_WARMUP_S (6UL * 3600UL)
#endif

class SpamScorer {
public:
  enum Mode : uint8_t { MODE_OFF = 0, MODE_SHADOW = 1, MODE_DROP = 2 };

  SpamScorer();
  ~SpamScorer();
  SpamScorer(const SpamScorer&) = delete;
  SpamScorer& operator=(const SpamScorer&) = delete;

  // Full reset: clear learned state, restore default mode/threshold, zero counters.
  void resetAll();
  // Zero the scored/flagged/dropped counters; learned state and config stay.
  void resetCounters();
  // Restore default mode and threshold only.
  void resetConfig();

  // Validated compile-time defaults, shared with the config decoder.
  static uint8_t defaultMode();
  static uint8_t defaultThreshold();

  // Mode and threshold are persisted by the caller (FilterRules/fork store).
  // `now_s` is uptime seconds used to start warm-up when the scorer is enabled
  // from off; the default 0 matches boot-time config loading.
  void setMode(uint8_t m, uint32_t now_s = 0);
  uint8_t getMode() const { return mode_; }
  void setThreshold(uint8_t t);
  uint8_t getThreshold() const { return threshold_; }

  // Observe one decrypted group-text message and return its 0..100 score.
  // `first_hop` is the first byte of a flood path (0 when absent); `chash` is
  // the on-air channel hash byte. Missing sender/text is allowed (empty).
  uint8_t evaluate(uint32_t now_s, uint8_t first_hop, uint8_t chash,
                   const char* sender, size_t sender_len,
                   const char* text, size_t text_len);

  // True when the current mode and score say to drop. Warming up never drops.
  bool shouldDrop(uint8_t score) const;
  void noteDropped() { dropped_++; }

  bool isWarming() const;
  uint32_t warmRemainingSeconds(uint32_t now_s) const;

  uint32_t getScored() const { return scored_; }
  uint32_t getFlagged() const { return flagged_; }
  uint32_t getDropped() const { return dropped_; }

  // Heap state size in bytes (bounded by the build-time static assert in the
  // implementation). Exposed for tests and documentation checks.
  static size_t stateSize();

private:
  struct State;
  State* state_;
  uint8_t mode_;
  uint8_t threshold_;
  uint32_t scored_;
  uint32_t flagged_;
  uint32_t dropped_;

  bool ensureState();
  void clearState();
};

#endif  // _SPAM_SCORER_H
