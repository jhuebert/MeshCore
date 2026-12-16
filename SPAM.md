# Repeater Spam Scorer: User Guide

A small on-device model that scores every decrypted group text 0 to 100 for
how much it looks like flooding, and can drop the floods. It judges **how** a
message is sent, never **what** it says: rotating sender names, bursts through
one repeater, the same line sent again and again. A message nobody else is
repeating, from a name the repeater has seen before, scores low whatever its
content.

It is part of the [packet filter](./FILTER.md): commands live under
`filter spam`, and the filter must be on for the scorer to run.

---

## What it does

Each group text the repeater can decrypt (Public, and the `#hashtag` channels in
the filter's channel store) is scored as it arrives. Depending on the mode, the
repeater then:

| Mode | Behaviour |
|---|---|
| `off` | Nothing is scored (the default unless the build sets otherwise) |
| `shadow` | Every message is scored and counted; messages at or above the threshold are **flagged** but still forwarded |
| `drop` | As `shadow`, and flagged messages are **not forwarded** |

Start in `shadow`, watch the flagged counter for a while, and only then switch
to `drop`.

Private channels and direct messages are encrypted with keys the repeater does
not have, so they are never scored and always pass through.

## Quick start

```text
filter on
filter spam shadow
filter spam              # status: mode, threshold, counters, name memory
filter spam threshold 80 # optional, see below
filter spam drop         # once you are happy with what it flags
```

## How a message is scored

The model is a small network (up to 8 hidden units, 8-bit weights plus
per-feature scales) over a subset of the 30 computed features (18 in the
shipped model), running on things the repeater sees for itself:

- **The sender name:** its length, whether it is missing entirely, and whether
  this repeater has seen the name in the last one to two weeks. Floods that
  rotate through random throwaway names stand out here.
- **The first repeater on the flood path (the "hub"):** how many messages and
  distinct names came through it in the last 10 minutes and in the last
  minute, its total for the last hour and the last minute's share of that
  hour, how many of those names were new in the last 30 minutes and in the
  last hour, how long since its previous message, how many other new names
  came through it in the last hour, and how many new names came through this
  channel from any hub in the last hour.
- **The text:** its length, whether it carries a link, whether it mentions
  another sender (`@[name]`), and how often the same line (ignoring case,
  punctuation and numbers) was seen recently, by how many distinct other
  senders, and how many of those earlier posts came from new names.
- **The packet:** payload length and hop count.

- **The sender's own repeats:** how many times this same name sent this same
  line in the last 6 hours.
- **The sender's rate:** how many messages this name sent in the last 10
  minutes and the last hour, whatever the text, so changing a word in every
  message does not hide a flood. The same scan also counts how many distinct
  bodies this name sent in the last 10 minutes and what share of its hour
  arrived in those 10 minutes.
- **Convicted lines:** whether the line was convicted earlier (see below).
- **Fast resends:** how many times in the last hour this name sent one of its
  own sentences again within 20 seconds (see below). A softer resend signal
  is also computed for custom models: repeats of this line when this name's
  latest copy is within five minutes.

"The same line" means the same set of words: runs of three or more letters,
in any order and any case, once a message has at least four of them. Counters,
emoji, symbols and reordered sentences fold together, so `1. NEVER trust X` and
`ALWAYS ... NEVER trust X 2.` count as one line. A leading `@[name]` mention is
kept, so a bot's replies to different people stay apart. Shorter messages are
compared character by character, ignoring case, punctuation and numbers.

It does not read meaning into the text, keep the text, or look for words.
Text in other scripts and emoji-only messages get fingerprints of their own,
so they are not mistaken for repeats of each other.

### Floods from one name

A familiar name is not a free pass. Once one name has sent the same sentence ten
times in 6 hours, its next copy scores 100, and that includes bots answering
the same thing over and over. Short text such as `test` never counts here:
radio testing from a stable name is normal.

### Convicted lines

Some lines come back days later under fresh names. The repeater remembers up to
128 lines for 7 days once one is convicted:

- one name sent it 10 or more times in 6 hours, or
- 3 or more names sent it within 6 hours, with at least 2 of those posts from
  names the repeater had never seen.

A later copy of a convicted line scores 100 whatever the model says when it
comes from a name the repeater does not know, or while the line is being pushed
(the sender repeating it, or two or more copies in the last 6 hours). A regular
using the line once is left to the model, so three throwaway posts cannot
silence the regulars who use a common line. A link shared by regulars is not
convicted, because their names are familiar. Only the 32-bit fingerprint and an expiry are kept, never the text.
The list is RAM-only, so a reboot clears it.

### Fast resends

Some senders blast a sentence several times within a minute, then change the
wording and do it again, so no single line repeats enough to count as a flood.
The repeater counts each time a name resends one of its own sentences within
20 seconds, over the last hour and across changes of text. A few fast resends
raise the score, and a name with five fast resends that repeats the same line
again scores 100. The count is only applied to a repeat of a line: someone
resending under a regular's name cannot mark the regular's own new messages.

Short text (fewer than four words of three letters or more, such as `test`,
`ping` or bot commands) never counts, so radio tests are not affected. Replies
that start with `@[name]` do count: a prefix is no way round the rule. A bot
answering different people sends different lines, so it is not affected.

### Rules come first

The scorer sees every decrypted group text, so its history stays complete, but
it decides only when no filter rule matched. An explicit `forward` rule (for
example for a channel you trust) always wins over the scorer.

### The threshold

A message is flagged when its score is at or above the threshold (default 80,
range 1 to 100). Lower catches more floods and risks more false drops. Run in
`shadow` mode first and watch the flagged counter before lowering it.

## Name memory and the warm-up

"Never seen this sender name" is one of the strongest signals, so the
repeater keeps a compact memory of the names it has seen (an 8 KB Bloom filter
that ages names out over one to two weeks). That memory is RAM-only: a reboot
starts with an empty memory.

A new name is not learned while another new name has come through the same
first repeater in the last hour. Campaigns rotate through throwaway names and
often come back to them, and this keeps those names looking new. A regular's
own earlier messages never count against learning their name, and a message
with no name is never treated as familiar.

After every boot the scorer still scores and flags but does not drop while it
relearns who the regulars are. The warm-up clock starts at the first scored
message after boot. The "never seen this name" signal is ramped in
gradually, by whichever comes first: 24 hours since that first message, or
128 distinct new names learned. Right after a restart a sender is scored as if familiar, and
the term grows to full weight as the memory rebuilds, so early scores are not
inflated by cold memory and there is no cliff when drops begin. `filter spam`
shows which state it is in:

| Status ends with | Meaning |
|---|---|
| `warming up Nh (no drops)` | Warm-up in progress: flags only, drops start within N hours (sooner on a busy node) |
| `names learned` | Warm-up finished |

## Command reference

All commands begin with `filter spam`. They work over serial and remote admin.

| Command | Effect |
|---|---|
| `filter spam` | Status, e.g. `spam drop; threshold 80; scored 1520; flagged 41; dropped 39; names learned` |
| `filter spam off` / `shadow` / `drop` | Set the mode (saved in `/fork_cfg`) |
| `filter spam threshold <1-100>` | Set the flag threshold (saved in `/fork_cfg`) |
| `filter spam reset` | Zero the counters. The name memory and convicted lines are kept |
| `filter spam model put <off> <hex>` | Stage part of a replacement model blob at byte offset (hex, at most 48 bytes per call) |
| `filter spam model commit` | Validate and apply the staged blob, then save it in `/fork_cfg` |
| `filter spam model reset` | Restore the compiled-in model weights (saved in `/fork_cfg`) |

Mode, threshold and any custom model ride in the unified `/fork_cfg` store
with the rest of the filter. Counters and all learned state live in RAM and
reset on reboot. A custom model is a blob (at most 466 bytes) carrying the
feature selection (any subset or order of the 30 computed features), hidden
size (1 to 8) and weights: train one from labelled examples of the messages
you want filtered, then push it in chunks (a fleet script can carry a
typical blob in six lines). Test it in `shadow` mode before switching to
`drop`; `model reset` always brings the shipped weights back.

### Model blob format

Version 2, little-endian, at most 466 bytes. Total length is
`8 + n + h*n + 4*(n + 2*h + 1)` for `n` features and `h` hidden units:

| Offset | Size | Meaning |
|---|---|---|
| 0 | 4 | Magic `SMOD` |
| 4 | 1 | Version (2) |
| 5 | 1 | Hidden units `h` (1 to 8) |
| 6 | 1 | Feature count `n` (1 to 30) |
| 7 | 1 | Reserved, 0 |
| 8 | n | Feature table: indices 0 to 29, in model order |
| 8+n | h*n | int8 weights `W1Q`, row-major by hidden unit |
| after | 4n | Float scales, one per feature |
| after | 4h | Float hidden biases `B1` |
| after | 4h | Float output weights `W2` |
| last | 4 | Float output bias `B2` |

The forward pass is `sigmoid(B2 + sum_h W2[h] * relu(B1[h] + sum_j
W1Q[h][j] * scale[j] * x[table[j]]))`, scaled to 0 to 100. Validation
rejects bad magic, version, shape or length, a feature index of 30 or more,
and any NaN or infinite float. Version 1 blobs from before this format was
documented are rejected; retrain as version 2.

Uploads start at offset 0, which clears the staging buffer, and chunks may
then arrive in any order at any offset. `commit` validates the staged bytes
as one blob, applies it, clears the staging length, and saves it. No other
save can disturb a staged upload between chunks.

Feature indices (counts and lengths are log1p, ratios are raw, binaries are
0 or 1; a trainer must reproduce the firmware definitions exactly):

| Index | Feature |
|---|---|
| 0 | Messages on this channel in 10 minutes |
| 1 | Seconds since this hub's previous message (capped at 3600) |
| 2 | Payload length |
| 3 | Hop count |
| 4 | Sender name length |
| 5 | Messages via this hub in 1 hour |
| 6 | Distinct other senders of this line in 6 hours |
| 7 | Earlier new-name posts of this line in 6 hours |
| 8 | Other new-name events via this hub in 1 hour |
| 9 | Hub last-minute share of its hour |
| 10 | Sender name is new |
| 11 | Distinct names via this hub in 10 minutes |
| 12 | Earlier copies of this line in 6 hours |
| 13 | Text length |
| 14 | Text carries a link |
| 15 | New-name events via this hub in 1 hour |
| 16 | New-name share via this hub in 1 hour |
| 17 | Sender 10-minute share of its hour |
| 18 | Distinct bodies from this sender in 10 minutes |
| 19 | Earlier copies of this line by this sender in 6 hours |
| 20 | Line was convicted earlier |
| 21 | Fast resends by this sender in 1 hour (gated on a repeat) |
| 22 | Messages from this sender in 10 minutes |
| 23 | Messages from this sender in 1 hour |
| 24 | New-name events via this hub in 30 minutes |
| 25 | Soft resend: log1p of feature 19 when the latest copy is within 5 minutes, else 0 |
| 26 | New names on this channel in 1 hour (any hub) |
| 27 | Sender name missing |
| 28 | Messages via this hub in 1 minute |
| 29 | Text mentions a sender |

## Limits and good to know

- **Only what it can decrypt.** Add a `#hashtag` channel to the filter's
  channel store (`filter chan add #name`) for the scorer to see it.
- **Behaviour, not opinion.** A single rude message from a regular scores low.
  A harmless line pushed through 30 rotating names scores high.
- **Each repeater sees its own slice of the mesh.** A repeater far from where a
  flood enters may see only part of a burst and score it lower than one next to
  the source.
- **Memory:** about 14.4 KB of RAM (a 512-entry event ring, the two 4 KB Bloom
  generations, 1 KB of convicted lines, model weights and the 466-byte model
  staging buffer). All learned state is RAM-only: every reboot starts with a cold
  name memory and no convicted lines, and the warm-up ramp starts again. The
  model weights themselves persist in `/fork_cfg` (at most 466 bytes) when customized.
- **The first name of a burst is learned.** After a quiet spell, the first
  throwaway name a campaign sends is learned like any other newcomer, because
  nothing yet marks it as a burst. If the campaign reuses that one name later,
  those messages score lower; every other name in the burst stays new.
- **Builds can ship in shadow mode:** `-D SPAM_DEFAULT_MODE=1` sets the mode a
  node starts in when it has no saved config. A saved config always wins.
- **The model is data.** `SpamModel.h` is generated from labelled traffic and
  can be replaced without touching the scorer, at build time or at runtime
  with `filter spam model put|commit|reset`. The parity vectors in
  `test/test_spam_scorer/vectors.h` are synthetic, so the tests carry nothing
  from a real mesh. The trainer itself is not shipped in this repo; the blob
  format above is the contract a trainer must produce.
- **How the shipped defaults were trained.** The shipped model is MLP4 over
  18 features, trained on the synthetic vectors, generated attack scenarios,
  and labelled real traffic from two meshes (best-guess labels from message
  context; uncertain cases and dedicated-automation channels excluded from
  primary training, and burst-only frequent-sender cases excluded as
  inconsistent between the two meshes). Feature set, hidden size and seed
  were chosen on cross-mesh and scenario-disjoint holdout evaluation, favouring
  the best worst-direction Public false-flag rate, and the final model was
  then retrained on all data. Held-out, that configuration flagged 0.07% of
  the other mesh's Public negatives in the worst direction. End-to-end with
  the floors on the training corpora at threshold 80: synthetic 90 caught,
  4 false flags, 2 missed against reference flags; generated attacks 503 of
  550 with 7 benign flags; real labelled primary negatives flagged 0.02% and
  0.09% on the two meshes. Those corpus numbers are partly in-sample. Slow
  drip campaigns spaced over a day or more, and varied-text rotation, remain
  the weakest patterns: the 6-hour event ring cannot see a 24-hour spacing,
  and varied texts rely on hub and rate signals alone. Run `shadow` mode on
  your own mesh before trusting `drop`.
