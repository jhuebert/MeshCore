# Repeater Spam Scorer

A small on-device behaviour scorer for decrypted group text. It looks at how
messages are sent, not what they mean: rotating throwaway names, burst rates
through one first hop, repeated lines, fast resends and lines that keep coming
back under new names. It can count flags in shadow mode or drop flagged
messages.

It is part of the packet filter: commands live under `filter spam`, the filter
must be on for the scorer to run, and an explicit `action=forward` rule always
wins over it. Off by default.

Model weights are fixed at build time in the firmware. There is no model upload
or external service. The behaviour-only approach is inspired by openHop
SpamGuard, reimplemented clean-room in small integer code for the repeater.

---

## Modes

| Mode | Behaviour |
|---|---|
| `off` | Nothing is scored (default) |
| `shadow` | Messages are scored, `scored`/`flagged` counters rise, nothing is dropped |
| `drop` | As shadow, and flagged messages at or above the threshold are not forwarded |

The scorer only sees decrypted group text: Public and `#hashtag` channels in
the filter's channel store. Private channels and direct messages are not
readable at the repeater and pass through untouched.

## Quick start

```text
filter on
filter spam shadow
filter spam
filter spam threshold 80
filter spam drop
```

Start in `shadow`, watch `flagged` against `scored` for a while, then switch to
`drop`. The counters are totals only: `scored`, `flagged` and `dropped`.

## Commands

| Command | Effect |
|---|---|
| `filter spam` / `filter spam status` | Status: mode, threshold, scored/flagged/dropped totals, and while enabled `warming up Nh` or `warmed up` |
| `filter spam off` / `shadow` / `drop` | Set the mode (saved in `/fork_cfg`) |
| `filter spam threshold <1-100>` | Set the flag/drop threshold (saved; default 80) |
| `filter spam reset` | Zero the three counters only; learned state and convicted lines stay |

Successful changes reply `OK`; status reports mode and totals. Mode and
threshold survive reboots. All learned state and counters are
RAM-only: a reboot starts with an empty name memory and restarts the warm-up.
Switching the scorer off releases its heap state; enabling it again starts a
fresh warm-up.

## How it scores

Every decrypted group-text message is observed once, even when a manual rule
decides the packet. The scorer then adds its own drop only when no rule matched.

### Name memory and warm-up

Sender names are remembered in two 1 KB Bloom generations (2 KB total) that
rotate weekly, so a name stays familiar for one to two weeks. A
missing sender name never counts as familiar. After a boot the memory is empty,
so a new-name signal ramps in by whichever comes first: 6 hours after boot
(or 6 hours after enabling the scorer at runtime), or 128 distinct names
learned. The time ramp runs from boot, so an idle repeater is warm after 6
hours even before its first message. **While warming up, the scorer still
scores and counts flags, but never drops.** `filter spam` shows
`warming up Nh` until the ramp completes, then `warmed up`.

### Sender activity and repeats

For each active sender (48 bounded entries, 16 sets x 3 ways):

- messages in the last 10 minutes, decayed smoothly as a sliding window;
- copies of the same line in the last 6 hours, and a dense floor of 5 copies within 15 minutes;
- fast same-line resends (new copy within 20 seconds of the previous one),
  decayed over the last hour.

### Lines and campaigns

A sentence is four or more alphanumeric tokens of length three or more
containing at least one letter. Its fingerprint is an order-free sum of token
hashes, so punctuation, emoji and reordered words fold together. A leading
`@[name]` mention is ignored, so repeated replies to different people still
share a line. Shorter text uses a character fingerprint that keeps digits
distinct.

A 32-entry line table remembers sentences for 6 hours from their first post:
distinct sender hashes and posts by new names. Convicted lines go into a
32-entry table for 7 days. The table keeps only the 32-bit fingerprint and an
expiry, never the text.

### First hop and random names

The first hop on a flood path plus the on-air channel hash keys a 32-entry hub
table. It counts messages, new names and new random-looking names in decayed
10-minute and 1-hour windows. A name's randomness score (0 to 6) looks at
shape: mixed letter/digit patterns, class and case flips, vowel and consonant
runs, callsign-like names, word-plus-number names and leetspeak. Regular
names with spaces, emoji or callsign shapes are given the benefit of the doubt.

### Hard floors

These override the linear score and score 100:

| Floor | Condition |
|---|---|
| Self flood | one sender posts the same sentence 10 times in 6 hours, or 5 times within 15 minutes |
| Campaign line | 3 distinct senders post the same sentence in 6 hours and at least 2 posts are from new names; the line is convicted |
| Convicted line | a later copy of a convicted sentence from a new name, or from a sender repeating it (2nd copy), scores 100 |
| Fast resends | 5 fast same-line resends in an hour, then another copy of that line |
| Rate budget | one sender sends 32 messages in 10 minutes (decayed sliding count) |
| Hub new names | 6 distinct new names via one first hop and channel in 10 minutes |
| Hub random names | 2 distinct new random-looking names via one first hop and channel in 10 minutes |

Short text (fewer than four words of three letters or more, with no leading
mention) is exempt from the line-repeat and campaign floors and from the linear
score. Routine `test`, `P`, `T` and `Path` traffic stays safe; only hub and rate
floors look at short text.

### Tiny linear score

Alongside the floors, a fixed-point linear score combines 11 bounded integer
features into a 0 to 100 score. Features are zero for a lone ordinary message
and grow with extra sender activity, repeated-line copies, fast resends,
distinct/new line senders, hub message and new-name counts, random-name times
sender rate, and post-warm-up new-name rate. The weights are fixed in
`examples/simple_repeater/SpamScorer.cpp`. A message is flagged when its score
is at or above the threshold (default 80).

## Memory and tables

The scorer state is one lazily allocated heap object of **4,048 bytes**. Only a
small handle (about 20 bytes on 32-bit targets) sits in `FilterRules`, so
classic ESP32 boards keep their static DRAM for the rest of the firmware. If
allocation fails, the scorer fails open: it scores 0 and never drops.

Fixed table sizes:

| Table | Entries | Entry size |
|---|---:|---:|
| Name Bloom | 2 x 1024 B | 2,048 B total |
| Senders | 48 | 16 B |
| Hubs | 32 | 10 B |
| Lines | 32 | 20 B |
| Convicted lines | 32 | 8 B |

The tables total 4,032 B; the remaining 16 B is the fixed state header.

## Limits and good to know

- **Only readable traffic.** Private channels and DMs are never scored.
- **Behaviour, not opinion.** One rude or unusual message from a regular is
  not enough; the scorer needs a pattern.
- **Cold-boot warm-up.** Learned names, convicted lines and all counters reset
  on reboot. During the 6-hour or 128-name warm-up, nothing is dropped.
- **Finite tables.** A very busy mesh can evict old senders, hubs or lines;
  the 2 KB name Bloom treats a name missing from it as new. Both effects can
  reduce sensitivity, and in a long-lived mesh may increase false new-name
  signals slightly.
- **Short text is mostly ignored** by the line and score paths to protect
  radio tests and bot commands. Short-text floods must trip the hub or rate
  floors.
- **Slow drip campaigns** spaced more than 6 hours apart can outrun the line
  table, and heavily varied wording relies on rate, hub and name signals.
- **Totals only.** There are no per-reason or per-rule spam counters; use
  `shadow` and `filter spam` totals, and `filter stats` for the filter's own
  airtime and rule counters.

## Credits

The idea and behavioural direction come from Dale Ruane's repeater SpamScorer
work in PR #41 and its redesign in PR #54, and from Flackrat's openHop
SpamGuard (https://github.com/flackrat/openhop-spamguard), which inspired this
compact clean-room implementation for firmware. The SpamGuard plugin is
AGPL-3.0; this implementation shares no code with it.

## Verification

Host-native suites cover the scorer vectors, warm-up gate, modes and CLI
integration, plus the fork config round trip. A deterministic labelled
benchmark (`test/test_spam_scorer/spam_bench.cpp`) runs three seeded synthetic
corpora covering 14 attack families, ordinary repeater traffic, newcomers and
a cold-boot attack, prints per-seed, aggregate and per-family metrics, and
fails if spam capture falls below a minimum, false holds exceed a maximum, a
genuine message gets too close to the threshold, or warm-up fails to suppress
cold-boot drops. Run `pio test -e native_spam_scorer` to enforce the bounds, or
`.pio/build/native_spam_scorer/program --gtest_filter='SpamBench.*'` to print
the metrics table for comparing changes. Update the constants at the top of
`spam_bench.cpp` only when a deliberate scoring change moves the baseline.
The threshold and weight choices were also tuned against synthetic attacks and
replays of two real RemoteTerm captures (zero flags on both meshes after
warm-up). On-air validation in `shadow` followed by `drop` is still the right
rollout path for a new mesh.
