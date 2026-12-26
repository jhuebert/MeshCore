// DeadPairFilter.cpp: see DeadPairFilter.h for the design overview.
// Ported from ZephCore's FwdFilter (liquidraver/ZephCore, ADR 0018; MIT).

#include "DeadPairFilter.h"

#include <string.h>

using mesh::Packet;

static constexpr uint64_t HOUR_MS = 60ULL * 60000ULL;

DeadPairFilter::DeadPairFilter() {
  reset();
}

void DeadPairFilter::reset() {
  clear();
  enabled = false;
  _clock_started = false;
  _last_advance_ms = 0;
  _next_hour_ms = 0;
  _now_min = 0;
}

void DeadPairFilter::clear() {
  clearTable();
  resetCounters();
  _now_min = 0;
}

void DeadPairFilter::resetCounters() {
  _refused_req = _refused_anon = _refused_sweep = _probes = _timed_out = 0;
}

void DeadPairFilter::clearTable() {
  memset(_slots, 0, sizeof(_slots));
  memset(_rq, 0, sizeof(_rq));
}

void DeadPairFilter::expireAll() {
  for (int i = 0; i < SLOTS; i++) {
    if (_slots[i].flags & F_USED) _timed_out++;
  }
  clearTable();
}

DeadPairFilter::Slot* DeadPairFilter::find(bool anon, const uint8_t* key, uint8_t dst) {
  for (int i = 0; i < SLOTS; i++) {
    Slot& s = _slots[i];
    if ((s.flags & F_USED) && ((s.flags & F_ANON) != 0) == anon && s.dst == dst &&
        memcmp(s.key, key, sizeof(s.key)) == 0) {
      return &s;
    }
  }
  return nullptr;
}

// A free slot, else the least worth keeping: live pairs and dead pairs idle
// for KEEP_DEAD_MIN come before recently heard dead ones, then the lowest
// streak + rate, then the longest unheard.
DeadPairFilter::Slot* DeadPairFilter::allocate(uint16_t now) {
  int victim = -1;
  bool v_keep = false;
  unsigned v_score = 0;
  uint16_t v_age = 0;
  for (int i = 0; i < SLOTS; i++) {
    const Slot& s = _slots[i];
    if (!(s.flags & F_USED)) {
      victim = i;
      break;
    }
    bool keep = (s.flags & F_DEAD) && age(now, s.t_use) < KEEP_DEAD_MIN;
    unsigned score = (unsigned)s.streak + s.rate;
    uint16_t a = age(now, s.t_use);
    if (victim < 0 || keep < v_keep || (keep == v_keep && (score < v_score ||
        (score == v_score && a > v_age)))) {
      victim = i;
      v_keep = keep;
      v_score = score;
      v_age = a;
    }
  }
  memset(&_slots[victim], 0, sizeof(Slot));
  return &_slots[victim];
}

DeadPairFilter::Requester* DeadPairFilter::requesterFor(bool anon, const uint8_t* key, uint16_t now) {
  for (int i = 0; i < RQ_SLOTS; i++) {
    Requester& r = _rq[i];
    if ((r.flags & F_USED) && ((r.flags & F_ANON) != 0) == anon &&
        memcmp(r.key, key, sizeof(r.key)) == 0) {
      return &r;
    }
  }
  int victim = 0;
  for (int i = 0; i < RQ_SLOTS; i++) {
    const Requester& r = _rq[i];
    const Requester& v = _rq[victim];
    if (!(r.flags & F_USED)) {
      victim = i;
      break;
    }
    if (r.streak < v.streak ||
        (r.streak == v.streak && age(now, r.t_use) > age(now, v.t_use))) {
      victim = i;
    }
  }
  Requester& r = _rq[victim];
  memset(&r, 0, sizeof(r));
  memcpy(r.key, key, sizeof(r.key));
  r.flags = F_USED | (anon ? F_ANON : 0);
  r.t_use = now;
  r.t_fwd = (uint16_t)(now - HOLD_MIN);   // never forwarded: the first hold is open
  return &r;
}

bool DeadPairFilter::sweeping(const Requester& r, uint16_t now) {
  if (!(r.flags & F_USED) || r.streak < SWEEP_AFTER) return false;
  if (!(r.flags & F_SPAN) && age(now, r.t_streak) < SPAN_MIN) return false;
  int n = 0;
  for (int i = 0; i < 4; i++) {
    for (uint8_t b = r.targets[i]; b; b &= (uint8_t)(b - 1)) n++;
  }
  return n >= SWEEP_TARGETS;
}

void DeadPairFilter::advance(uint64_t now_ms) {
  if (!_clock_started) {
    _clock_started = true;
    _last_advance_ms = now_ms;
    _next_hour_ms = now_ms + HOUR_MS;
    _now_min = (uint16_t)(now_ms / 60000ULL);
    return;
  }
  if (now_ms < _last_advance_ms) {
    // Uptime cannot move backwards; a reset clock means the learned state is
    // no longer ageable, so start over.
    clearTable();
    _last_advance_ms = now_ms;
    _next_hour_ms = now_ms + HOUR_MS;
    _now_min = (uint16_t)(now_ms / 60000ULL);
    return;
  }
  _now_min = (uint16_t)(now_ms / 60000ULL);
  // A gap of the full timeout while disabled or idle means every slot has
  // expired; skip the hourly walk and avoid 16-bit minute wrap ambiguity.
  if (now_ms - _last_advance_ms >= (uint64_t)TIMEOUT_MIN * 60000ULL) {
    expireAll();
    _last_advance_ms = now_ms;
    _next_hour_ms = now_ms + HOUR_MS;
    return;
  }
  while (now_ms >= _next_hour_ms) {
    hourlyAt((uint16_t)(_next_hour_ms / 60000ULL));
    _next_hour_ms += HOUR_MS;
  }
  _last_advance_ms = now_ms;
}

void DeadPairFilter::hourlyAt(uint16_t now) {
  for (int i = 0; i < SLOTS; i++) {
    Slot& s = _slots[i];
    if (!(s.flags & F_USED)) continue;
    if (age(now, s.t_use) >= TIMEOUT_MIN) {
      memset(&s, 0, sizeof(s));
      _timed_out++;
      continue;
    }
    if (s.rate) s.rate >>= 1;
    // Latch the span before the 16-bit minute clock can wrap past it.
    if (s.streak > 0 && !(s.flags & F_SPAN) && age(now, s.t_streak) >= SPAN_MIN) {
      s.flags |= F_SPAN;
    }
  }
  for (int i = 0; i < RQ_SLOTS; i++) {
    Requester& r = _rq[i];
    if (!(r.flags & F_USED)) continue;
    if (age(now, r.t_use) >= RQ_IDLE_MIN) {
      memset(&r, 0, sizeof(r));
    } else if (r.streak > 0 && !(r.flags & F_SPAN) && age(now, r.t_streak) >= SPAN_MIN) {
      r.flags |= F_SPAN;
    }
  }
}

bool DeadPairFilter::checkRequest(const Packet* pkt, uint64_t now_ms, uint8_t self_hash) {
  if (!enabled || pkt == nullptr || !pkt->isRouteFlood()) return false;

  uint8_t type = pkt->getPayloadType();
  bool anon;
  uint8_t key[4] = {};
  if (type == PAYLOAD_TYPE_REQ && pkt->payload_len >= 2) {
    anon = false;
    key[0] = pkt->payload[1];
  } else if (type == PAYLOAD_TYPE_ANON_REQ && pkt->payload_len >= 1 + PUB_KEY_SIZE) {
    anon = true;
    memcpy(key, &pkt->payload[1], sizeof(key));
  } else {
    return false;
  }
  if (pkt->payload[0] == self_hash) return false;

  advance(now_ms);
  uint16_t now = (uint16_t)(now_ms / 60000ULL);
  uint8_t dst = pkt->payload[0];
  Slot* s = find(anon, key, dst);
  if (s == nullptr) {
    s = allocate(now);
    memcpy(s->key, key, sizeof(key));
    s->dst = dst;
    s->flags = F_USED | (anon ? F_ANON : 0);
  }
  s->t_use = now;
  if (s->rate < 255) s->rate++;

  // The sweeper rule judges the requester as it was before this request.
  Requester* r = requesterFor(anon, key, now);
  bool swept = sweeping(*r, now) &&
               ((s->flags & (F_ANSWERED | F_DEAD)) != F_ANSWERED) &&
               age(now, r->t_fwd) < HOLD_MIN;
  if (r->streak == 0) {
    r->t_streak = now;
    r->flags &= ~F_SPAN;
  } else if (age(now, r->t_streak) >= SPAN_MIN) {
    r->flags |= F_SPAN;
  }
  if (r->streak < 255) r->streak++;
  r->targets[(dst >> 3) & 3] |= (uint8_t)(1 << (dst & 7));
  r->t_use = now;

  bool span = (s->flags & F_SPAN) ||
              (s->streak > 0 && age(now, s->t_streak) >= SPAN_MIN);
  if (span) s->flags |= F_SPAN;
  if (s->streak >= DEAD_AFTER && span) {
    if (!(s->flags & F_DEAD)) s->flags |= F_DEAD;
    if (age(now, s->t_fwd) < HOLD_MIN) {
      if (anon) _refused_anon++; else _refused_req++;
      return true;
    }
    if (!swept) _probes++;
  }
  if (swept) {
    _refused_sweep++;
    return true;
  }
  r->t_fwd = now;
  s->t_fwd = now;
  if (s->streak == 0) {
    s->t_streak = now;
    s->flags &= ~F_SPAN;
  }
  if (s->streak < STREAK_MAX) s->streak++;
  return false;
}

void DeadPairFilter::noteReply(const Packet* pkt, uint64_t now_ms) {
  if (!enabled || pkt == nullptr) return;
  uint8_t type = pkt->getPayloadType();
  if ((type != PAYLOAD_TYPE_RESPONSE && type != PAYLOAD_TYPE_PATH &&
       type != PAYLOAD_TYPE_TXT_MSG) || pkt->payload_len < 2) {
    return;
  }
  advance(now_ms);
  uint16_t now = (uint16_t)(now_ms / 60000ULL);
  uint8_t requester = pkt->payload[0], target = pkt->payload[1];
  for (int i = 0; i < SLOTS; i++) {
    Slot& s = _slots[i];
    if (!(s.flags & F_USED) || s.key[0] != requester || s.dst != target) continue;
    s.flags &= ~(F_DEAD | F_SPAN);
    s.flags |= F_ANSWERED;
    s.streak = 0;
    s.t_use = now;
  }
  for (int i = 0; i < RQ_SLOTS; i++) {
    Requester& r = _rq[i];
    if (!(r.flags & F_USED) || r.key[0] != requester) continue;
    if (!(r.targets[(target >> 3) & 3] & (uint8_t)(1 << (target & 7)))) continue;
    r.flags &= ~F_SPAN;
    r.streak = 0;
    memset(r.targets, 0, sizeof(r.targets));
  }
}

void DeadPairFilter::loop(uint64_t now_ms) {
  if (!enabled) return;
  advance(now_ms);
}

int DeadPairFilter::numUsed() const {
  int n = 0;
  for (int i = 0; i < SLOTS; i++) n += (_slots[i].flags & F_USED) ? 1 : 0;
  return n;
}

int DeadPairFilter::numDead() const {
  int n = 0;
  for (int i = 0; i < SLOTS; i++) {
    n += (_slots[i].flags & (F_USED | F_DEAD)) == (F_USED | F_DEAD) ? 1 : 0;
  }
  return n;
}

int DeadPairFilter::numSweepers() const {
  int n = 0;
  for (int i = 0; i < RQ_SLOTS; i++) n += sweeping(_rq[i], _now_min) ? 1 : 0;
  return n;
}
