# Dead-Pair Backoff: Repeater Filter Guide

A stateful part of the repeater's packet filter that notices flood requests
whose target never answers, then slows those pairs down automatically. It is
off by default and lives under the `filter` command as `filter deadpair`.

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

- Table capacity: 128 pairs. When full, the least valuable pair is evicted:
  one-off or long-idle live pairs first, then recently dead pairs after a 6-hour
  grace period, preferring lower streak/rate and then longest unheard.
- Pairs unheard for 7 days are forgotten.
- The stored rate counter halves every hour and only drives eviction.
- Fixed constants live in `PacketFilterConfig.h` as build-time tunables:
  `DEADPAIR_SLOTS`, `DEADPAIR_DEAD_AFTER`, `DEADPAIR_SPAN_MIN`,
  `DEADPAIR_HOLD_MIN`, `DEADPAIR_TIMEOUT_MIN`, `DEADPAIR_KEEP_DEAD_MIN`,
  `DEADPAIR_STREAK_MAX`. There are no threshold settings in the CLI.
- `filter on` gates the whole filter, including dead-pair tracking; `filter
  deadpair on` is the separate opt-in for this part. When `filter` is off, no
  dead-pair learning or refusing happens.
- Requests to a target that is merely offline for less than 2 hours are not
  slowed. A brand-new burst still gets its first 2 hours forwarded. Traffic
  that rotates senders or targets is not caught by pair tracking; use normal
  `filter` rules for that.
- Pair keys are short on-air hashes. A dead `REQ` pair can merge two requesters
  sharing both hashes, and a reply for either revives both. This errs toward
  letting traffic through.
- Dead-pair refusals contribute their estimated airtime to the `filter stats`
  airtime-saved total. Per-pair refusal and probe counts are in
  `filter deadpair status`. `filter stats reset` zeroes those counters but
  keeps the learned table; `filter deadpair clear` empties both.

## Quick start

```text
filter deadpair on       # opt in; filter must also be on
filter deadpair status   # watch pairs, dead count and refusal counters
filter deadpair dead     # see which pairs are being held back
```

A dead pair appears with a short pair key, its refusal count and how long ago
it was last heard. For example `b1>80 r47 5m` means a `REQ` pair from source
`b1` to target `80`, 47 requests refused, last heard 5 minutes ago; an
`ANON_REQ` pair prints all four sender key bytes, e.g. `3e2fc4ff>af r12 1h`.

## Command reference

All commands are under `filter`:

| Command | Effect |
|---|---|
| `filter deadpair` / `filter deadpair status` | Status: `on; pairs 3/128; dead 1; refused req 4 anon 0; probes 2; timed out 1` |
| `filter deadpair on` / `filter deadpair off` | Enable or disable the backoff. The flag is saved in the filter config; the table is RAM-only. |
| `filter deadpair dead [<start>]` | List dead pairs, most refused first, with refusal count and last-heard age. A cut-off page ends with `; next=N`; repeat with index `N`. |
| `filter deadpair clear` | Empty the learned table and zero its counters. |

`filter`'s main status line and `filter stats` format are unchanged, and
`filter clear` still clears rules only.

## Persistence

The filter config message in `/fork_cfg` stores the dead-pair enable flag as
field 5 alongside the filter enabled flag, advert window, channels and rules.
Older configs load with dead-pair off. The learned pair table, counters and
timers are never stored.

## Credits

The dead-pair idea, thresholds and filtering behavior are adapted from
[ZephCore](https://github.com/liquidraver/ZephCore) (`liquidraver/ZephCore`),
which introduced dead-pair filtering in firmware 1.19.1. See its ADR 0018 and
`zephcore/helpers/FwdFilter.*` (MIT licensed). This fork adapts it to the
existing `filter` subsystem, adds the `filter deadpair` CLI and RAM-only state.
