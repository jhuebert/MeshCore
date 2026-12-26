# Dead-Pair Backoff: Repeater Filter Guide

A stateful part of the repeater's packet filter that notices flood requests
whose target never answers, then slows those pairs down automatically. It also
notices a requester that sweeps through many targets and holds that requester to
one request per hour. It is off by default and lives under the `filter` command
as `filter deadpair`.

Adapted from ZephCore's dead-pair filter (`liquidraver/ZephCore`, ADR 0018,
`zephcore/helpers/FwdFilter.*`), introduced in ZephCore 1.19.1. See
[Credits](#credits).

## What it does

Automated pollers and login loops can keep flooding requests at a target that is
gone or no longer answers, sometimes for days. A rate limit cannot separate
them from busy but healthy requesters. This filter uses a better signal:
whether a reply ever comes back.

It tracks only flood-routed requests:

- `REQ` pairs by requester source byte and target hash byte.
- `ANON_REQ` pairs by the first 4 bytes of the sender public key and target
  hash byte.

A pair is marked **dead** after **8 unanswered requests spanning at least 2
hours**. While dead, the repeater forwards only **one request per 60 minutes**
for that pair as a probe that lets a returning target revive it. A `RESPONSE`,
`PATH` or `TXT_MSG` from the target to the requester clears the dead state and
restores normal forwarding.

A requester that rotates targets never builds one dead pair. The filter also
follows each requester (the `REQ` source byte or the 4-byte `ANON_REQ` sender
key prefix) across all its targets. After **16 unanswered requests to at least
8 distinct target buckets over at least 2 hours**, the requester is a
**sweeper** and the repeater forwards only **one of its requests per 60
minutes**, whatever the target. Requests to a target that has answered it (and
is not dead) still pass. A `RESPONSE`, `PATH` or `TXT_MSG` to the requester
from one of the targets it asked clears the sweeper state at once; a message
from some other node sharing its hash does not.

Never affected:

- Direct, group, advert, ACK, trace and other non-request traffic.
- Requests addressed to this repeater itself, which are handled rather than
  relayed.
- Requests refused earlier by another check (hop limit, region, loop detection,
  battery gate, radio2 policy, or a matching filter rule). Dead-pair tracking
  runs last, so only requests that would otherwise have been relayed count.

The state is **RAM-only**. A reboot starts with an empty table and relearns over
the next 2 hours. Nothing about the learned pairs or their counters is written
to flash. Only the `filter deadpair on|off` setting is saved with the rest of
the filter config.

## Limits and behavior

- Table capacity: 128 pairs and 16 tracked requesters (RAM only). When the pair
  table is full, the least valuable pair is evicted: one-off or long-idle live
  pairs first, then recently dead pairs after a 6-hour grace period, preferring
  lower streak/rate and then longest unheard. A requester slot is evicted for a
  lower streak and then the longest unheard; a busy sweeper keeps its slot.
- Pairs unheard for 7 days are forgotten. Requesters unheard for 24 hours are
  forgotten at the hourly tick.
- The stored pair rate counter halves every hour and only drives eviction.
- Fixed constants live in `PacketFilterConfig.h` as build-time tunables:
  `DEADPAIR_SLOTS`, `DEADPAIR_DEAD_AFTER`, `DEADPAIR_SPAN_MIN`,
  `DEADPAIR_HOLD_MIN`, `DEADPAIR_TIMEOUT_MIN`, `DEADPAIR_KEEP_DEAD_MIN`,
  `DEADPAIR_STREAK_MAX`, `DEADPAIR_RQ_SLOTS`, `DEADPAIR_SWEEP_AFTER`,
  `DEADPAIR_SWEEP_TARGETS` and `DEADPAIR_RQ_IDLE_MIN`. There are no threshold
  settings in the CLI.
- `filter deadpair on` is the opt-in for both parts and is independent of the
  rules switch: `filter off` does not stop dead-pair or sweeper learning and
  refusing. Turn both off with `filter deadpair off`.
- Requests to a target that is merely offline for less than 2 hours are not
  slowed. A brand-new burst still gets its first 2 hours forwarded. A requester
  that sweeps fewer targets or requests, or spreads them beyond the 2-hour span,
  is not a sweeper. Target buckets use the low 5 bits of the target byte, so
  collisions err toward counting a requester as a sweeper sooner.
- Pair and requester keys are short on-air hashes. A dead `REQ` pair can merge
  two requesters sharing both hashes, and a reply for either revives both. The
  requester key uses the same first hash byte, so two requesters sharing it
  share a sweeper entry. This errs toward letting traffic through.
- Dead-pair and sweeper refusals contribute their estimated airtime to the
  `filter stats` airtime-saved total. Refusal, sweeper, probe and timeout
  counters are in `filter deadpair status`. `filter stats reset` zeroes those
  counters but keeps the learned tables; `filter deadpair clear` empties both.

## Quick start

```text
filter deadpair on       # opt in
filter deadpair status   # watch pairs, dead count and refusal counters
```

## Command reference

All commands are under `filter`:

| Command | Effect |
|---|---|
| `filter deadpair` / `filter deadpair status` | Status: `on; pairs 3/128; dead 1; sweepers 0; refused req 4 anon 0 sweep 0; probes 2; timed out 1` |
| `filter deadpair on` / `filter deadpair off` | Enable or disable the backoff and sweeper rule. The flag is saved in the filter config; both tables are RAM-only. |
| `filter deadpair clear` | Empty the learned pair and requester tables and zero their counters. |

`filter`'s main status line and `filter stats` format are unchanged, and
`filter clear` still clears rules only.

## Persistence

The filter config message in `/fork_cfg` stores the dead-pair enable flag as
field 5 alongside the rules enabled flag, advert window, channels and rules.
Older configs load with dead-pair off. The learned pair and requester tables,
counters and timers are never stored.

## Credits

The dead-pair idea, thresholds and filtering behavior are adapted from
[ZephCore](https://github.com/liquidraver/ZephCore) (`liquidraver/ZephCore`),
which introduced dead-pair filtering in firmware 1.19.1 and added requester
sweeper tracking in ADR 0018 D7. See its ADR 0018 and
`zephcore/helpers/FwdFilter.*` (MIT licensed). This fork adapts it to the
existing `filter` subsystem, adds the `filter deadpair` CLI and RAM-only state.
