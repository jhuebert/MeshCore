// DeadPairFilter.cpp: see DeadPairFilter.h for the design overview.
// Ported from ZephCore's FwdFilter (liquidraver/ZephCore, ADR 0018; MIT).

#include "DeadPairFilter.h"

#include <stdio.h>

using mesh::Packet;

static constexpr uint64_t HOUR_MS = 60ULL * 60000ULL;

DeadPairFilter::DeadPairFilter() {
  reset();
}

void DeadPairFilter::reset() {
  clearTable();
  resetCounters();
  enabled = false;
  _clock_started = false;
  _last_advance_ms = 0;
  _next_hour_ms = 0;
}

void DeadPairFilter::clear() {
  clearTable();
  resetCounters();
}

void DeadPairFilter::resetCounters() {
  _refused_req = _refused_anon = _probes = _timed_out = 0;
}

void DeadPairFilter::clearTable() {
  memset(_slots, 0, sizeof(_slots));
}

void DeadPairFilter::expireAll() {
  for (int i = 0; i < SLOTS; i++) {
    if (_slots[i].flags & F_USED) _timed_out++;
  }
  clearTable();
}

bool DeadPairFilter::isAddressedTo(const Packet* pkt, uint8_t self_hash) {
  switch (pkt->getPayloadType()) {
  case PAYLOAD_TYPE_REQ:
  case PAYLOAD_TYPE_RESPONSE:
  case PAYLOAD_TYPE_TXT_MSG:
  case PAYLOAD_TYPE_PATH:
  case PAYLOAD_TYPE_ANON_REQ:
    return pkt->payload_len >= 1 && pkt->payload[0] == self_hash;
  default:
    return false;
  }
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

void DeadPairFilter::advance(uint64_t now_ms) {
  if (!_clock_started) {
    _clock_started = true;
    _last_advance_ms = now_ms;
    _next_hour_ms = now_ms + HOUR_MS;
    return;
  }
  if (now_ms < _last_advance_ms) {
    // Uptime cannot move backwards; a reset clock means the learned state is
    // no longer ageable, so start over.
    clearTable();
    _last_advance_ms = now_ms;
    _next_hour_ms = now_ms + HOUR_MS;
    return;
  }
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
  if (isAddressedTo(pkt, self_hash)) return false;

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

  bool span = (s->flags & F_SPAN) ||
              (s->streak > 0 && age(now, s->t_streak) >= SPAN_MIN);
  if (span) s->flags |= F_SPAN;
  if (s->streak >= DEAD_AFTER && span) {
    if (!(s->flags & F_DEAD)) s->flags |= F_DEAD;
    if (age(now, s->t_fwd) < HOLD_MIN) {
      if (s->refused < 0xFFFF) s->refused++;
      if (anon) _refused_anon++; else _refused_req++;
      return true;
    }
    _probes++;
    s->t_fwd = now;
    if (s->streak < STREAK_MAX) s->streak++;
    return false;
  }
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
    s.streak = 0;
    s.t_use = now;
  }
}

void DeadPairFilter::loop(uint64_t now_ms) {
  if (!enabled) return;
  advance(now_ms);
}

void DeadPairFilter::update(uint64_t now_ms) {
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

void DeadPairFilter::formatPair(char* out, size_t cap, const Slot& s) {
  if (s.flags & F_ANON) {
    snprintf(out, cap, "%02x%02x%02x%02x>%02x", s.key[0], s.key[1], s.key[2], s.key[3], s.dst);
  } else {
    snprintf(out, cap, "%02x>%02x", s.key[0], s.dst);
  }
}

void DeadPairFilter::formatAge(char* out, size_t cap, uint16_t minutes) {
  if (minutes < 60) {
    snprintf(out, cap, "%um", (unsigned)minutes);
  } else if (minutes < 48 * 60) {
    snprintf(out, cap, "%uh", (unsigned)(minutes / 60));
  } else {
    snprintf(out, cap, "%ud", (unsigned)(minutes / (24 * 60)));
  }
}
