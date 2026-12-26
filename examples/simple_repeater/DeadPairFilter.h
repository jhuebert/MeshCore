// DeadPairFilter.h: back-off for flood requests whose pair never gets an
// answer. Fork port of ZephCore's dead-pair filter (liquidraver/ZephCore,
// ADR 0018, zephcore/helpers/FwdFilter.*), adapted to this fork: learned
// state, timers and counters are RAM-only, thresholds are build-time constants
// in PacketFilterConfig.h, and the CLI lives under "filter deadpair".
//
// Tracks flood REQ pairs by (source byte, destination byte) and flood ANON_REQ
// pairs by (first 4 bytes of the sender key, destination byte). After
// DEADPAIR_DEAD_AFTER unanswered requests spanning at least DEADPAIR_SPAN_MIN
// the pair is dead and only one probe per DEADPAIR_HOLD_MIN is forwarded. A
// RESPONSE, PATH or TXT_MSG from the target to the requester revives it.
// A requester unanswered by DEADPAIR_SWEEP_TARGETS targets over
// DEADPAIR_SWEEP_AFTER requests spanning DEADPAIR_SPAN_MIN is a sweeper: one
// of its requests per DEADPAIR_HOLD_MIN is forwarded, except to targets that
// answered it, until a reply from one of the targets it asked clears it.
// Requests addressed to this node, direct traffic and every other packet type
// are never tracked.

#ifndef _DEAD_PAIR_FILTER_H
#define _DEAD_PAIR_FILTER_H

#include <Arduino.h>
#include <Mesh.h>
#include <stdint.h>
#include "PacketFilterConfig.h"

class DeadPairFilter {
public:
  static constexpr int SLOTS = DEADPAIR_SLOTS;
  static constexpr uint8_t DEAD_AFTER = DEADPAIR_DEAD_AFTER;
  static constexpr uint16_t SPAN_MIN = DEADPAIR_SPAN_MIN;
  static constexpr uint16_t HOLD_MIN = DEADPAIR_HOLD_MIN;
  static constexpr uint16_t TIMEOUT_MIN = DEADPAIR_TIMEOUT_MIN;
  static constexpr uint16_t KEEP_DEAD_MIN = DEADPAIR_KEEP_DEAD_MIN;
  static constexpr uint8_t STREAK_MAX = DEADPAIR_STREAK_MAX;
  static constexpr int RQ_SLOTS = DEADPAIR_RQ_SLOTS;
  static constexpr uint8_t SWEEP_AFTER = DEADPAIR_SWEEP_AFTER;
  static constexpr int SWEEP_TARGETS = DEADPAIR_SWEEP_TARGETS;
  static constexpr uint16_t RQ_IDLE_MIN = DEADPAIR_RQ_IDLE_MIN;

  struct Slot {
    uint8_t key[4];   // REQ: source byte, then zeros; ANON_REQ: sender key prefix
    uint8_t dst;      // target hash byte
    uint8_t flags;    // F_*
    uint8_t streak;   // forwarded requests since the last reply, at most STREAK_MAX
    uint8_t rate;     // requests, halved every hour
    uint16_t t_streak, t_fwd, t_use;  // minute clock: streak start, last forward, last heard
  };
  enum : uint8_t { F_USED = 1, F_ANON = 2, F_DEAD = 4, F_SPAN = 8, F_ANSWERED = 16 };

  // One requester followed across all its targets (RAM only). F_USED, F_ANON,
  // F_SPAN; targets is a 32-bit set of (destination & 31) buckets asked since
  // the last reply.
  struct Requester {
    uint8_t key[4];
    uint8_t flags;
    uint8_t streak;      // requests since the last reply, at most 255
    uint16_t t_streak, t_fwd, t_use;
    uint8_t targets[4];
  };

  DeadPairFilter();

  // Back to a fresh, disabled filter with an empty table and zeroed counters.
  void reset();
  // Empty the table and zero the counters; the enable flag is unchanged.
  void clear();
  // Drop counters only, keeping the learned table (stats reset).
  void resetCounters();

  bool isEnabled() const { return enabled; }
  void setEnabled(bool on) { enabled = on; }

  // A flood REQ or ANON_REQ this node would forward: tracks its pair and
  // returns true if the request is refused. Requests addressed to this node
  // are not tracked. Call once per distinct packet, only when enabled.
  bool checkRequest(const mesh::Packet* pkt, uint64_t now_ms, uint8_t self_hash);

  // Any received RESPONSE, PATH or TXT_MSG: a reply revives its pairs and
  // clears requesters that asked that target and heard back from it.
  void noteReply(const mesh::Packet* pkt, uint64_t now_ms);

  // Periodic maintenance driven from FilterRules::loop().
  void loop(uint64_t now_ms);

  int numUsed() const;
  int numDead() const;
  int numSweepers() const;
  const Slot& slot(int i) const { return _slots[i]; }
  uint32_t refusedReq() const { return _refused_req; }
  uint32_t refusedAnon() const { return _refused_anon; }
  uint32_t refusedSweep() const { return _refused_sweep; }
  uint32_t probes() const { return _probes; }
  uint32_t timedOut() const { return _timed_out; }

private:
  Slot _slots[SLOTS] = {};
  Requester _rq[RQ_SLOTS] = {};
  bool enabled = false;
  bool _clock_started = false;
  uint64_t _last_advance_ms = 0;
  uint64_t _next_hour_ms = 0;
  uint16_t _now_min = 0;
  uint32_t _refused_req = 0, _refused_anon = 0, _refused_sweep = 0;
  uint32_t _probes = 0, _timed_out = 0;

  static uint16_t age(uint16_t now, uint16_t t) { return (uint16_t)(now - t); }
  void advance(uint64_t now_ms);
  void clearTable();
  void expireAll();
  void hourlyAt(uint16_t now);
  Slot* find(bool anon, const uint8_t* key, uint8_t dst);
  Slot* allocate(uint16_t now);
  Requester* requesterFor(bool anon, const uint8_t* key, uint16_t now);
  static bool sweeping(const Requester& r, uint16_t now);
};

static_assert(sizeof(DeadPairFilter::Slot) == 14, "dead-pair slot layout");
static_assert(sizeof(DeadPairFilter::Requester) == 16, "sweeper requester layout");

#endif // _DEAD_PAIR_FILTER_H
