# Second Radio Preset (radio2): User Guide

Give a repeater a second LoRa preset. The same transceiver time-shares between
the normal preset (`radio`) and the new one (`radio2`), so the node can hear two
networks, but only one at a time. While radio2 is on, the two presets share the
radio equally; the primary preset remains the fallback whenever radio2 is off.

**Off by default.** With `radio2` off, the repeater behaves like stock
firmware: no extra radio activity, no extra timers, and no change to sleep or
power behaviour. The preset and policy you save are simply remembered.

---

## What it does

- **One radio, two presets.** The repeater alternates between the primary and
  the secondary preset, visiting each in turn.
- **Equal share.** Neither preset gets priority and there is no busy or quiet
  mode: visit lengths are calculated from the two presets alone, so each preset
  is missed about as often as the other. See
  [How listening time is shared](#how-listening-time-is-shared).
- **Broadcast flood only.** Adverts, group text and group data heard as flood
  traffic can be repeated on the other preset. Direct messages, ACKs, path
  returns and traces never cross.
- **Replies follow the request.** A reply (CLI, ACK, path return, control
  response, fleet acknowledgement) goes back out on the preset the request
  arrived on.
- **Useful for:**
  - joining two nearby communities that use different radio presets;
  - repeating adverts and group traffic between two presets;
  - serving two networks from one repeater.
- **Not a second receiver.** It cannot hear both presets at once. A packet can
  be missed while the radio is listening on the other preset or transmitting:
  that is the price of one transceiver.

## Quick start

1. Connect to the repeater CLI, locally or remotely.
2. Check that it is off:

   ```text
   radio2
   > off
   ```

3. Choose a secondary preset that does not overlap the primary. The command
   **turns radio2 on** and saves the preset:

   ```text
   radio2 915,125,10,5
   OK - radio2 915,125,10,5
   ```

   The four values are **frequency MHz, bandwidth kHz, spreading factor,
   coding rate**, the same order as `set radio`.

4. Wait a couple of seconds, then check it is running:

   ```text
   radio2 status
   > on; at=primary; swf=0; rx=4/9; tx=1/6; both=0; preset=915,125,10,5
   ```

5. Pick what should cross:

   ```text
   radio2 policy same other
   OK - radio2 policy primary=same,secondary=other
   ```

   This example keeps primary traffic on primary and sends secondary-network
   broadcast flood traffic out on primary (a one-way bridge).

6. To turn it off again, keeping the preset and policy:

   ```text
   radio2 off
   OK - radio2 off
   ```

### If radio2 refuses to start

The most common reasons are:

- `Err - state`: conflicts with `radio.rxps`, `extra.sf`, the primary radio
  preset, or an active temporary radio change.
- `Err - value`: the secondary preset is malformed, unscannable, or the policy
  or advert value is invalid.

See [Troubleshooting](#troubleshooting).

## Choosing a preset

`radio2 <freq>,<bw>,<sf>,<cr>` accepts the same ranges as `set radio`:

| Value | Meaning | Accepted range |
|---|---|---|
| `freq` | Frequency | 150–2500 MHz |
| `bw` | Bandwidth | 7–500 kHz |
| `sf` | Spreading factor | 5–12 |
| `cr` | Coding rate | 5–8 |

Two rules apply:

- **It must not overlap the primary.** The repeater refuses a preset whose
  tuned band overlaps `radio` (half of each bandwidth, plus a 6 kHz guard).
  Separate frequencies are required, not merely different spreading factors.
- **The pair must be scannable.** The visit lengths are calculated so a
  primary preamble can still be caught after a secondary visit, and a secondary
  preamble can still be caught after a primary visit. Very fast presets, or
  pairs with very different airtime, can fail this test and are refused.

`radio2 timing` shows the numbers the scheduler will use. They depend only on
the two presets and the measured retune time, not on recent traffic:

```text
radio2 timing
> primary=61ms; secondary=61ms; split=50/50; switch=3ms
```

If the pair cannot be used, the reply names the bound that failed. It may be
either direction:

```text
> unusable: secondary capture 49ms > primary-safe 20ms
> unusable: primary capture 16ms > secondary-safe 8ms
```

The numbers depend on the radio family: an LR11x0 chip needs a few more preamble
symbols than an SX126x, so a pair that is accepted on one can be refused on the
other. `unusable: no preset configured` means no secondary preset has been set
yet.

The `switch=` value is this node's learned retune time. It starts at a
conservative 3 ms after every boot and adapts to the retunes the node actually
performs, kept in RAM only. If the learned time grows past what the configured
pair can fully support, scanning continues with visits capped at the pair's
ceiling and the reply gains a `lossy` flag; some packets may then be missed on
either preset. A pair whose presets are very different can sit in that state, so
check `radio2 timing` if both networks seem degraded.

## Command reference

| Command | What it does |
|---|---|
| `radio2` | Same as `radio2 status`. |
| `radio2 status` | Show whether radio2 is on, which preset is listening, and the counters. |
| `radio2 timing` | Show the visit and split calculations for the current pair. |
| `radio2 <freq>,<bw>,<sf>,<cr>` | Save a secondary preset and turn radio2 on. |
| `radio2 off` | Turn radio2 off; the preset and policy are kept. |
| `radio2 policy` | Show the two policy actions. |
| `radio2 policy <action>` | Set the same action for both origins. |
| `radio2 policy <primary> <secondary>` | Set the action for primary-heard and secondary-heard packets separately. |
| `radio2 advert` | Show the advert setting. |
| `radio2 advert primary\|both` | Send local adverts on the primary only, or once on each preset. |

Actions are `same`, `other`, `both` and `drop`; see
[How packets are handled](#how-packets-are-handled).

### Preset and switch commands

```text
radio2 915,125,10,5
OK - radio2 915,125,10,5

radio2 off
OK - radio2 off
```

`radio2 off` does not erase the preset, and the radio returns to the primary
preset after the deferred apply. Re-running `radio2 <preset>` turns it back on.
There is no separate `on` command: setting a preset is enabling.

The radio change is **deferred by about two seconds** and waits until no
outbound packet is queued. That lets a remote admin's reply go out on the old
settings before the radio retunes. A reply that is never acknowledged cannot
hold it forever: about ten seconds after the command the change applies even
if a packet is still queued. While waiting, status says:

```text
> on; apply=pending; at=primary; preset=915,125,10,5
```

### Policy commands

```text
radio2 policy
> primary=same,secondary=same

radio2 policy other
OK - radio2 policy primary=other,secondary=other

radio2 policy same other
OK - radio2 policy primary=same,secondary=other
```

The first word is the action for packets heard on the **primary** preset; the
second is for packets heard on the **secondary**. One word sets both.

### Advert commands

```text
radio2 advert
> primary

radio2 advert both
OK - radio2 advert both
```

`primary` (the default) keeps this repeater's own adverts on the primary
preset. `both` sends one advert on each preset, making the node visible in both
networks. Received adverts are handled by the policy matrix like any other
broadcast flood packet.

`radio2 advert both` is inert while radio2 is off.

### Status fields

A full status line looks like:

```text
on; at=primary; swf=0; rx=4/9; tx=1/6; both=0; preset=915,125,10,5
```

| Field | Meaning |
|---|---|
| `on` / `off` | Whether radio2 is enabled. |
| `preset=F,BW,SF,CR` | Configured secondary preset (frequency MHz, bandwidth kHz, spreading factor, coding rate). Present on every status line. |
| `apply=pending` | The RF change is waiting for the deferred apply. |
| `at=primary` / `at=radio2` | Which preset the radio is listening on right now. |
| `swf` | Failed retunes. |
| `rx=P/S` | Packets received on primary / secondary. |
| `tx=P/S` | Transmissions attempted on primary / secondary. |
| `both` | Duplicate copies queued by a `both` policy. |

Other forms:

```text
off; preset=915,125,10,5
off; conflict=radio.rxps; preset=915,125,10,5
off; conflict=extra.sf; preset=915,125,10,5
off; conflict=preset; preset=915,125,10,5
off; conflict=timing; preset=915,125,10,5
off; conflict=switch; preset=915,125,10,5
off; paused; preset=915,125,10,5
```

`off; paused` means a temporary radio change is in progress; radio2 resumes
after the temporary settings revert.

### Error messages

| Reply | What to do |
|---|---|
| `Err - usage` | The command form was not recognised. |
| `Err - value` | Check the preset tuple (four comma-separated values), the policy names (`same\|other\|both\|drop`), the advert value (`primary\|both`), and that the pair fits together and can be scanned. |
| `Err - state` | Turn off conflicting `radio.rxps` or `extra.sf` settings, or move the preset away from the primary. |
| `Err - radio2 is on; set radio2 off first` | Turn radio2 off before turning `radio.rxps` on or changing its level. |
| `Err - tempradio active; wait for it to revert` | Wait for the temporary radio preset to revert. |

## How packets are handled

Each received packet has an **origin**: primary or secondary. The policy decides
what happens to it.

| Action | Meaning |
|---|---|
| `same` | Repeat only on the preset it was heard on. |
| `other` | Repeat only on the other preset. |
| `both` | Transmit two copies, one on each preset. |
| `drop` | Do not repeat it. The node may still process it locally (for example, answer a CLI request). |

The policy is chosen separately for each origin:

| Heard on | `same` | `other` | `both` | `drop` |
|---|---|---|---|---|
| primary | TX primary | TX secondary | TX both | no TX |
| secondary | TX secondary | TX primary | TX both | no TX |

`both` is two transmissions, not simultaneous. It uses two packet-pool slots
while queued, two airtime charges, and the same duty-cycle budget.

### What may cross profiles

Cross-profile actions (`other` and `both`) apply only to **broadcast flood**
traffic:

- adverts, including zero-hop adverts;
- group text with flood routing;
- group data with flood routing.

Everything else stays on the preset it was heard on:

- direct and transport-direct packets;
- ACKs;
- path returns;
- traces;
- anonymous requests;
- direct messages, requests, responses and unicast flood DMs;
- control/discovery packets;
- raw custom packets.

If the configured action is `other` or `both` but the packet is not
crossable, the effective action is `same`. `drop` still drops it.

That rule is deliberate. A direct message flooded across profiles would need its
ACK or path return to cross too, and the two sides can disagree about paths,
timing and which preset is primary. Keeping private traffic on its origin
avoids that trap.

### Replies

Replies always go back on the preset the request arrived on:

- CLI replies;
- ACKs created by the node;
- path returns;
- control and discover responses;
- fleet acknowledgements, including after `!delay` or `!at`.

There is no “reply preset” setting: origin is the rule.

Locally originated traffic:

- adverts follow `radio2 advert` (primary by default);
- battery and fleet alerts go on the primary preset;
- scheduled fleet scripts originate on primary, unless the script is a reply to
  a received fleet message, in which case the captured origin is used.

### Filters

The packet filter applies to both presets equally. A packet heard on either
preset goes through the same rule list. There is no per-profile filter rule in
this version, so a rule that drops a sender drops it on both.

## How listening time is shared

While radio2 is on, neither preset is home ground for scheduling. The radio
alternates between the two presets in bounded visits, and returns to the
primary only when radio2 is off, paused, or cannot scan.

- **Equal visits.** Each visit is at least long enough to catch a preamble on
  that preset, and at most short enough that a preamble on the other preset
  survives until the next visit. When one common visit length fits both
  limits, both visits use the shortest common safe length, the longer of the
  two capture times. Shorter visits mean more visits per preamble, so a packet
  whose sync word would otherwise land during the other visit still gets
  another chance; a longer visit only buys margin below the bound while
  stretching the scan cycle toward the preamble length. When no common length
  fits, the visits take the closest safe lengths instead: the split can skew
  toward one preset, but neither preamble is modeled lost. `radio2 timing`
  shows the resulting visits and split for your pair.
- **Packet in progress.** Once a packet has started on either preset, it is
  allowed to finish: switching away mid-packet would lose it, and the other
  preset stands to miss only that one packet. The wait is bounded by the
  largest packet the current preset can carry; a receive that somehow exceeds
  that bound is abandoned.
- **Transmit:** the radio never abandons a transmission to switch presets. The
  scheduler waits for it. A transmit targeted at a preset retunes first, then
  sends.

There is no way to listen on both presets at once. The visit lengths are chosen
so the *preamble* of a packet on the other preset survives until the next visit,
not so the whole packet is heard. They are also kept as short as the pair
allows, so the scan cycle stays under the preamble length and every packet gets
more than one chance to be seen.

## Common setups

### Two separate networks, one repeater

The default:

```text
radio2 policy same same
```

Each network repeats only within itself. This is a repeater that happens to
listen to two networks, not a bridge.

### One-way bridge

From the secondary network into the primary network:

```text
radio2 policy same other
```

Primary traffic stays on primary; broadcast flood traffic heard on secondary is
repeated on primary.

The other direction:

```text
radio2 policy other same
```

### Two-way bridge, one copy per direction

```text
radio2 policy other other
```

Each broadcast flood packet heard on one preset is repeated on the other, and
not repeated back into its origin. This is usually the cleanest bridge.

### Two-way bridge, keep the local copy too

```text
radio2 policy both both
```

Each packet is repeated on both presets: one copy stays in the origin network,
one crosses. This doubles the traffic and the airtime. Use it only when the
origin network genuinely needs the local repeat.

> **Use one bridge.** If two repeaters both use `both` between the same pair of
> networks, traffic can be duplicated. MeshCore will suppress duplicates it has
> already seen and hop limits bound loops, but `other` on a single bridge is the
> safer design.

### Listen but do not repeat

```text
radio2 policy same drop
```

The secondary is monitored for local processing, but nothing heard there is
repeated. The node still answers CLI requests and can run fleet jobs heard on
that preset.

### Be visible in both networks

```text
radio2 advert both
```

One advert on each preset. Received adverts still follow the policy matrix.

## Interactions with other features

### Receive duty cycle (`radio.rxps`)

`radio.rxps` and radio2 cannot both be enabled. The commands refuse in both
directions:

- `radio2 <preset>` is refused while RXPS is enabled;
- `set radio.rxps on` (or a level change) is refused while radio2 is enabled;
- `set radio.rxps off` is always allowed.

If both settings are somehow saved, radio2 does not start; the primary radio
continues with RXPS, and `radio2 status` reports:

```text
off; conflict=radio.rxps
```

Turn RXPS off and re-enable radio2 (or reboot) to recover.

### Powersaving (light sleep)

`powersaving` and radio2 can be used together on **nRF52 and ESP32** boards.
The scheduler gives the MCU a wake deadline so it can sleep between visits.

On other board families there is no sub-second timed wake: radio2 still works,
but the MCU busy-polls and `powersaving` saves no power. For a solar or battery
node, use an nRF52 or ESP32 board.

With radio2 off, the sleep path is exactly the stock path.

### `extra.sf` side detectors

Side detectors are primary-only in this version. If `extra.sf` is configured,
radio2 refuses to start and `radio2 <preset>` is refused:

```text
Err - state
```

Clear the extra SF settings with the core command before enabling radio2.

### Temporary radio (`set radio` / `tempradio`)

A temporary primary preset pauses radio2. It retunes the radio to primary,
applies the temporary settings, and revalidates the secondary pair when the
temporary settings revert. If the pair is no longer usable, radio2 stays off
and reports the reason.

Changing radio2's preset or turning it off is refused while a temporary radio
change is pending.

### Changing the primary preset (`set radio`)

`set radio` takes effect on reboot. At boot, radio2 validates the saved
secondary preset against the new primary. If they overlap or the pair is not
scannable, radio2 stays off and reports the conflict in status. The primary is
never modified to accommodate radio2.

### Packet filter

See [Filters](#filters). The filter’s rate limiter also applies to both
presets.

### Battery gate and fleet

While the battery gate is suspended, radio2 is held off without changing its
saved preset, policy or enabled flag. Scanning and transmit stop, the radio
returns to the primary preset, and `radio2 status` reports
`off; battery; preset=...`. Changes made while held are saved and take effect
when the gate clears. On resume, radio2 revalidates its `radio.rxps` and
`extra.sf` conflicts before scanning again; if the battery gate had switched
RXPS on temporarily because the stored setting was off, the stored RXPS config
is restored first, so an operator RXPS setting still takes precedence.

The rest of the battery gate and fleet behaviour is unchanged:

- a policy `drop` is a deliberate routing decision, checked before the battery
  gate and the forwarding filter check. Decrypted
  group content still passes through the filter’s content rules (the same as
  stock), and fleet jobs still run;
- fleet-channel group traffic still relays while the battery gate is suspended;
- fleet acknowledgements use the preset the script arrived on, even after a
  delay or a scheduled `!at` run;
- battery and fleet alerts originate on primary.

### Noise floor

There is one shared noise floor, as before. There is no per-preset floor. While
the radio is visiting both presets, `int.thresh` (if enabled) sees the shared
value and may be approximate. The repeater stats summary carries the same
shared value.

### MQTT observer

The observer captures traffic heard on both presets, including packets the node
will not forward. The current observer message format does not label which
preset a packet arrived on.

## Persistence and restarts

- radio2 saves its settings in the unified fork config file, `/fork_cfg` (radio2 field).
- The preset, policy, advert setting and enabled flag survive reboots.
- The learned retune time is RAM only: it resets to the 3 ms default at boot
  and adapts as retunes are measured (a slower radio registers on the first
  retune; a faster one takes a few hundred retunes to release). It is never
  saved.
- Saves are staged with a backup; a torn write falls back to the last good copy.
- `radio2 off` keeps the preset and policy.
- The RF change is deferred by about two seconds and waits for the outbound
  queue to drain, so a remote reply can leave before the retune. It applies
  anyway after about ten seconds, so a lost reply cannot strand the node on
  the secondary preset.
- If the config file is missing or invalid, radio2 starts off.
- Flashing stock MeshCore later ignores the file.

## Defaults

| Setting | Default |
|---|---|
| radio2 | off |
| Policy, primary origin | `same` |
| Policy, secondary origin | `same` |
| Adverts | `primary` |
| Replies | origin preset |
| Filters | both presets equally |
| RXPS | must be off |
| Powersaving | allowed (nRF52/ESP32) |
| Retune estimate | 3 ms at boot, then learned on this node (RAM only) |
| Deferred apply | about 2 seconds, 10 s bound |
| Overlap guard | 6 kHz |

## Limits and tradeoffs

- **One transceiver.** The node cannot receive both presets at once. A packet
  can be missed while the radio is on the other preset or transmitting. The
  shortest-safe visits keep the scan cycle short, but real-world losses
  (retune overhead, transmit time, noise) still apply to both presets.
- **A packet in progress holds the radio.** A packet that has started on
  either preset is allowed to finish, up to one maximum-length packet for
  that preset, so the other preset can be blind for that long. A receive
  exceeding the bound is abandoned.
- **Only broadcast flood crosses.** Direct messages, ACKs, path returns,
  traces and unicast flood DMs stay on their origin preset.
- **No per-preset filters or noise floor** in this version.
- **`both` duplicates traffic.** Use one bridge or `other` where possible.
- **`powersaving` saves nothing on non-nRF52/ESP32 boards** when radio2 is
  scanning.
- **Retune time is learned, bounded by the pair.** Each node measures its own
  retunes and adapts, starting from a conservative 3 ms. If a radio turns out
  slower than the configured pair wants, `radio2 timing` reports `lossy` and
  visits stay at the pair's ceiling; choose a slower or closer pair to clear
  it.

## Troubleshooting

| Symptom | Likely cause | What to do |
|---|---|---|
| `radio2` says `off` | Not enabled | Set a preset with `radio2 <freq>,<bw>,<sf>,<cr>`. |
| `off; conflict=radio.rxps` | RXPS is enabled | `set radio.rxps off`, then re-enable radio2 or reboot. |
| `off; conflict=extra.sf` | Side detectors configured | Clear `extra.sf`, then re-enable or reboot. |
| `off; conflict=preset` | Overlap or bad preset after a primary change | Choose a new secondary preset, or fix the primary. |
| `off; conflict=timing` | Pair cannot be scanned safely | Use closer/slower presets. |
| `off; conflict=switch` | Repeated retune failures | Re-check the preset/antenna; change the config to retry. |
| `off; paused` | Temporary radio change in progress | Wait for it to revert. |
| `apply=pending` | Deferred apply waiting | Wait about two seconds; a stuck reply clears within about ten. |
| Nothing crosses | Policy is `same`, or the packet is not broadcast flood | Check the policy and the packet class. |
| Replies arrive on the “wrong” preset | The reply should follow origin | Check that the request was heard on the preset you expect. |
| Traffic is missed on either preset | Packet started while the radio was on the other preset or transmitting, or presets very different | Check `radio2 timing`; a closer/slower pair narrows the modeled loss. |
| `radio2 timing` says unusable | Pair too fast or too different | Choose a slower/closer pair. |
| `radio2 timing` shows `lossy` | This node's retunes are slower than the pair wants at its ceiling | Scanning continues; choose a slower/closer pair to clear `lossy`. |

## Safety and operational notes

- radio2 bridges **broadcast flood** traffic between two radio presets. Group
  messages and adverts from one network can become visible in the other. Make
  sure you are authorised to carry that traffic.
- The feature does **not** bridge direct messages, ACKs, path returns or traces,
  so private conversations stay on their origin preset.
- Use the packet filter to restrict what may cross, and prefer `other` over
  `both` when one bridge is enough.
- Holding the CLI (serial or remote admin) is still the authority; radio2 does
  not add or remove any administrator credential.
