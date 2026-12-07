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

Start in `shadow`, watch what it flags for a while (`filter spam last`), and
only then switch to `drop`.

Private channels and direct messages are encrypted with keys the repeater does
not have, so they are never scored and always pass through.

## Quick start

```text
filter on
filter spam shadow
filter spam              # status: mode, threshold, counters, name memory
filter spam last         # the most recent flagged messages
filter spam threshold 80 # optional, see below
filter spam drop         # once you are happy with what it flags
```

## How a message is scored

The model is a 19-input, 16-hidden-unit network (about 340 weights) running on
things the repeater sees for itself:

- **The sender name:** its shape (length, capitals, digits, spaces, symbols,
  symbols that real names rarely use such as `%`, `$`, `<` or `=`, and how often
  it switches between letters, digits and symbols) and whether this repeater
  has seen the name in the last one to two weeks. Floods that rotate through
  random throwaway names stand out here.
- **The first repeater on the flood path (the "hub"):** how many messages and
  distinct names came through it in the last 10 minutes, how many of those
  names were new in the last hour, and how long since its previous message.
- **The text:** its length, whether it carries a link, and how often the same
  line (ignoring case, punctuation and numbers) was seen recently.
- **The packet:** payload length and hop count.

It does not read meaning into the text, keep the text, or look for words.
Text in other scripts and emoji-only messages get fingerprints of their own,
so they are not mistaken for repeats of each other.

### Rules come first

The scorer sees every decrypted group text, so its history stays complete, but
it decides only when no filter rule matched. An explicit `forward` rule (for
example for a channel you trust) always wins over the scorer.

### The threshold

A message is flagged when its score is at or above the threshold (default 90,
range 1 to 100). Lower catches more floods and risks more false drops. Check
`filter spam last` in shadow mode before lowering it.

## Name memory and the warm-up

"Never seen this sender name" is one of the strongest signals, so the
repeater keeps a compact memory of the names it has seen (an 8 KB Bloom filter
that ages names out over one to two weeks). That memory is saved to flash
(`/spam_names`) once an hour and restored at boot, so a reboot does not make
every regular look new.

A new name is not learned while another new name has come through the same
first repeater in the last hour. Campaigns rotate through throwaway names and
often come back to them, and this keeps those names looking new. A regular's
own earlier messages never count against learning their name, and a message
with no name is never treated as familiar.

With nothing to restore (the first boot on this firmware, or a damaged file),
the scorer still scores and flags but **does not drop for 24 hours** while it
relearns who the regulars are. `filter spam` shows which state it is in:

| Status ends with | Meaning |
|---|---|
| `warming up Nh (no drops)` | No saved memory yet: flags only, drops start in N hours |
| `names restored` | Memory was restored from flash at boot |
| `names learned` | Warm-up finished without a restore |

A repeater needs to have been up for an hour for the first save to happen.
Reboot it sooner and it warms up again. A firmware update that changes the
memory's format also starts a fresh warm-up.

## Command reference

All commands begin with `filter spam`. They work over serial and remote admin.

| Command | Effect |
|---|---|
| `filter spam` | Status, e.g. `spam drop; threshold 80; scored 1520; flagged 41; dropped 39; names restored` |
| `filter spam off` / `shadow` / `drop` | Set the mode (saved) |
| `filter spam threshold <1-100>` | Set the flag threshold (saved) |
| `filter spam last` | The last 5 flagged messages, newest first: age, channel, sender (shortened), hops, score. Never the message text |
| `filter spam reset` | Zero the counters and the `last` list. The name memory is kept |

Mode and threshold are saved in `/spam_cfg`. Counters and the `last` list live
in RAM and reset on reboot.

## Limits and good to know

- **Only what it can decrypt.** Add a `#hashtag` channel to the filter's
  channel store (`filter chan add #name`) for the scorer to see it.
- **Behaviour, not opinion.** A single rude message from a regular scores low.
  A harmless line pushed through 30 rotating names scores high.
- **Each repeater sees its own slice of the mesh.** A repeater far from where a
  flood enters may see only part of a burst and score it lower than one next to
  the source.
- **Memory:** about 12 KB of RAM (a 512-entry event ring plus the two 4 KB
  Bloom generations) and an 8 KB file.
- **The first name of a burst is learned.** After a quiet spell, the first
  throwaway name a campaign sends is learned like any other newcomer, because
  nothing yet marks it as a burst. If the campaign reuses that one name later,
  those messages score lower; every other name in the burst stays new.
- **Builds can ship in shadow mode:** `-D SPAM_DEFAULT_MODE=1` sets the mode a
  node starts in when it has no saved config. A saved config always wins.
- **The model is data.** `SpamModel.h` is generated from labelled traffic and
  can be replaced without touching the scorer. The parity vectors in
  `test/test_spam_scorer/vectors.h` are synthetic, so the tests carry nothing
  from a real mesh.
