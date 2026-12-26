# Repeater Power Profile: User Guide

Three knobs that cut an idle repeater's current by an order of magnitude:
**light sleep** (`powersaving`), the radio's **receive duty cycle**
(`radio.rxps`) and the **CPU clock** (`cpu.freq`). All three are runtime
settings: persisted, tunable over the CLI, no rebuild required.

Measured on a Seeed XIAO ESP32-S3 + Wio-SX1262 (SF7 / 62.5 kHz, US preset,
bench PSU, WiFi off):

| State | Current |
|---|---|
| Stock: 240 MHz, continuous RX, no sleep | 54 mA |
| `powersaving on` (light sleep) | 6 mA |
| + `radio.rxps` level 6 (73 % RX duty, 16-symbol profile) | 4 mA |
| + `cpu.freq 80` | 4 mA idle (3.75 mA on a DMM), 32 mA awake |

The CPU knob does not show at idle (the CPU is asleep almost all the time)
but it cuts every awake window roughly in half (54 → 32 mA in the two-minute
window after boot, and during any packet work).

## Attribution

Only one of the three knobs is this fork's own work, and the credit matters:

- **`powersaving` (light sleep)** is **upstream MeshCore**
  ([meshcore-dev/MeshCore](https://github.com/meshcore-dev/MeshCore)) and is
  used here unchanged.
- **`radio.rxps` (the receive duty cycle)** comes from **EasySkyMesh**:
  [IoTThinks/MeshCore](https://github.com/IoTThinks/MeshCore), branch
  `PowerSaving-v18` (the source behind the EasySkyMesh PowerSaving18 release,
  by Kevin Le). The policy, level ladder, preamble guard, CLI and radio-wrapper
  integration are theirs; this fork's copies of `RXPowerSaving.*` and
  `RXPowerSavingCLI.*` are their code, and the host tests are their cases
  wired into this repo's test runner. The SX1262 post-preamble-timer fix is
  by **Dom4n** ([PR #27](https://github.com/IoTThinks/MeshCore/pull/27),
  measured on eight boards including a XIAO S3 WIO); it arrived on EasySkyMesh's
  `Dev-PS18` branch and is ported here unchanged. That branch also carries two
  later RXPS fixes, ported here with their tests: the noise-floor settle window
  after every continuous RX start (by Kernel-Error,
  [PR #36](https://github.com/IoTThinks/MeshCore/pull/36)) and the SX1262 symbol
  timeout that ends a false preamble quickly (by Dom4n,
  [PR #37](https://github.com/IoTThinks/MeshCore/pull/37)).
- This fork added the port into the repeater/observer firmware, the persisted
  **`cpu.freq`** setting, the `PowerProfile` glue, the pre-feature defaults,
  and this guide.

---

## Purpose

A repeater's radio has to listen continuously, and continuous RX is what keeps
a solar or battery node from surviving a cloudy week. The profile attacks the
two costs that dominate idle:

- **the CPU**, which is idle but awake (light sleep removes it), and
- **the radio's RX**, which only has to listen for the *preamble* of an
  incoming packet to know a packet is arriving (the duty cycle removes the
  time spent listening when nothing is on air).

Each knob is independent and each can be reverted with one command. The
defaults reproduce the pre-power-feature behaviour exactly: light sleep off,
RX duty cycle off (continuous RX), CPU at the board's compiled clock
(`ESP32_CPU_FREQ` where a variant sets it, otherwise 240 MHz). An existing
installation sees no change until it opts in. `set radio.rxps on` and
`powersaving on` are one command each; `cpu.freq 0` restores the board default.

## Behaviour

### Light sleep: `powersaving`

With `powersaving on`, the node enters ESP32 light sleep whenever it has no
pending work. The first sleep waits **2 minutes** after boot; afterwards the
loop sleeps in **30 s** chunks and wakes earlier on two events:

- a LoRa packet (the radio's IRQ line is a GPIO wake source), and
- any scheduled job that comes due.

The radio stays in RX while the MCU sleeps, so packets are not missed: the
chip wakes on the preamble/first IRQ and the message is read normally. On
NRF52 boards the same setting uses the platform's low-power path instead.

`powersaving off` returns the node to a busy loop at the board's default
clock. A reboot re-reads the setting; the sleep itself starts again 2 minutes
after boot.

### RX duty cycle: `radio.rxps`

The SX126x, LLCC68 and LR11x0 radios can listen in **duty-cycled windows**:
the radio wakes for a short window, looks for a preamble, and sleeps if there
is none. Once a preamble is detected the chip stays awake for the whole packet,
so a window only has to be shorter than the sender's preamble. The rest of the
time is free.

The setting is expressed as a **level**, and a level is a promise about the
preamble, not a raw timer value:

> Level *N* means: at least *N* symbols of the sender's preamble land inside an
> open RX window, in the worst case where the preamble starts the instant a
> window closes.

The sleep period follows directly (`sleep = preamble − catch`), and the chip's
capture cost (≈6 symbols on SX126x, ≈8 on LR11x0) is a validation floor: no
level may ask for fewer symbols than the radio needs to latch a preamble.
Levels run **1–8** on the guarded scale. `9` (`overdrive`) and `10`
(`riskyWorkingMax`) run outside the datasheet's timer condition on purpose:
`9` is measured lossless and a few percent cheaper, `10` is the measured
working edge and drops roughly 2 % of packets. Neither is a default.

The profile has to match the *sender's* preamble length, because that is what
the receiver can see. MeshCore sends 32 symbols at SF ≤ 8 and 16 above, so the
level scale has a ladder per profile and the preset commands assume the
worst case (16). `max preamble 32` and `level <N> preamble <32>` pick the
longer, cheaper profile when the whole network is on it.

The driver stops the duty cycle to read packets, transmit, or reconfigure the
radio, and re-arms it when receive resumes. While armed, airtime estimates use
the active LoRa settings without waking the radio. With RXPS enabled, a short
continuous-RX calibration keeps the `stats-radio` noise floor meaningful.
In-passing samples skip the first 20 ms after each continuous-RX start to let
the RSSI reading settle.

`radio.rxps off` returns the radio to continuous RX immediately. Changing the
radio parameters (`set radio …`) re-normalises the periods for the new spreading
factor and bandwidth and reports `reboot to apply` as usual.

When the battery gate is suspended and `radio.rxps` is off, the repeater
temporarily applies the balanced RXPS preset (level 6, 16-symbol profile) to
cut receive current. The stored setting is not changed, and `get radio.rxps`
reports the temporary config while active. RXPS is armed only after Radio2, if
configured, has returned to the primary preset. On resume the stored config is
restored before Radio2 is released; an explicit `set radio.rxps …` command
while suspended takes over the stored setting. See
[BATTERY.md](./BATTERY.md#radio-power-while-suspended).

With RXPS off, the radio wrapper takes the pre-RXPS path: continuous RX, no
duty cycle, no RXPS calibration, and `getLastRSSI`/`getLastSNR` read the radio
directly instead of returning the cached packet metrics. Two fork-wide changes
remain visible while RXPS is off: the TCXO start-up delay is 1.6 ms
(RadioLib's default is 5 ms), applied at radio begin, and `get cad` also
reports the CAD-busy count. Neither changes the receive/sleep state or the
on-air protocol.

### FEM LNA bypass: `radio.fem.rxps`

On Heltec boards with a switchable LoRa FEM LNA (Heltec V4 / V4.3, V4 R8 and
Tracker V2), the FEM's low-noise amplifier keeps drawing current while the MCU
is in light sleep, even when the RXPS radio is sleeping. With
`radio.fem.rxps` on (the repeater default), the ESP32-S3's ULP co-processor
mirrors the SX1262 BUSY line onto the FEM CTX pin for the duration of each
light sleep, so the LNA is bypassed while the radio sleeps and restored before
it wakes. The gate only engages when `powersaving` is on, `radio.rxps` is
armed, the board can control its LNA and the LNA is enabled; otherwise it
stays inactive and the sleep path is unchanged. Non-ESP32-S3 targets compile a
no-op stub, and the Heltec T096 is not wired.

| Command | Effect |
|---|---|
| `get radio.fem.rxps` | Status: `off`, or `on` with gated-sleep count, or `on, inactive (<reason>)` |
| `set radio.fem.rxps on` / `off` | Enable / disable the LNA bypass during light sleep |

The setting is stored in `/prefs.json` as `fem_rxps` and survives reboots. The
ULP program lives in RTC slow memory at the top of the region; if a build's
RTC memory layout reaches it, the gate disables itself (`RTC memory in use`)
rather than overwrite live data. Adapted from EasySkyMesh's FEM RXPS work by
D.Roberts ([PR #38](https://github.com/IoTThinks/MeshCore/pull/38)).

### CPU frequency: `cpu.freq`

`set cpu.freq <mhz>` caps the CPU clock while the node is awake. Supported
values are **40, 80, 160 and 240**; `0` restores the frequency the board booted
with. A new install defaults to `0`, so a variant's compiled `ESP32_CPU_FREQ`
(80/160 MHz on many boards) is preserved until the operator asks otherwise. The
setting is applied immediately and again at boot.

Repeater work is I/O-bound: packet handling is dominated by SPI and airtime,
and the filter's pattern matcher is bounded by a **step budget**, not a time
budget: at 80 MHz the pathological worst case grows from about 1 ms to about
3 ms against packets that hold the channel for hundreds of milliseconds. WiFi
on the ESP32-S3 needs at least 80 MHz, so 80 is the useful floor for observer
builds.

A UART console is re-initialised after a clock change so its baud rate follows
the new bus clock; USB CDC consoles are unaffected.

## CLI reference

| Command | Effect |
|---|---|
| `powersaving` | Status: `on` / `off` |
| `powersaving on` / `powersaving off` | Enable / disable light sleep |
| `get radio.rxps` | Duty-cycle status: desired/effective, armed, supported, level, catch margin, preamble, periods |
| `set radio.rxps off` | Continuous RX |
| `set radio.rxps on` (or `conservative`) | Level 3, 16-symbol profile |
| `set radio.rxps balanced` | Level 6, 16-symbol profile |
| `set radio.rxps max` | Level 8 (guarded floor), 16-symbol profile |
| `set radio.rxps overdrive` | Level 9: lossless but outside the datasheet timer condition |
| `set radio.rxps riskyWorkingMax` | Level 10: measured working edge, drops ~2 % |
| `set radio.rxps level <1-10>` | Pick a level directly |
| `set radio.rxps level <1-10> preamble <16\|32>` | Pick a level and the preamble profile |
| `set radio.rxps max preamble <16\|32>` | Preset with an explicit profile |
| `set radio.rxps <rx_us> <sleep_us>` | Raw periods (advanced; no guard) |
| `get cpu.freq` | Status: `> 80` or `> default` |
| `set cpu.freq <0\|40\|80\|160\|240>` | Cap the CPU clock (`0` = board default) |

`get radio.rxps` reports the levels the hardware actually runs with, not only
the requested ones: `effective=armed` means the cycle is programmed, `err`
is the last driver error, `fail` counts consecutive arm failures, and
`catch=N.N` is the preamble margin the configured periods really give.
`erx`/`eslp` report the periods the driver actually programmed, which on
SX1262 are adjusted at arm time for its measured post-preamble timer
(P32-sender headers are covered even when the node is set up for the
16-symbol profile). Levels 1-9 round that window down by at most 63 timer
ticks, so the cycle never listens longer than the level asks for; level 10
and raw periods keep the old rounding. While duty-cycled, SX1262 also gets a
symbol timeout, so a preamble with no packet behind it ends RX quickly
instead of holding full receive current until the timer runs out. Long raw
windows run without the timeout.

`preamble=0` in the report means the profile follows the spreading factor
(SF ≤ 8 → the 32-symbol profile, matching MeshCore's senders at SF ≤ 8);
`16` or `32` mean the explicit profile was set. Set the profile explicitly
when the network is not SF ≤ 8.

## Persistence

All three live in the normal preference file (`/prefs.json`), so they survive
reboots and OTA updates:

| Key | Setting |
|---|---|
| `power.pwr_sav_en` | light sleep |
| `power.cpu_mhz` | CPU frequency (`0` = default) |
| `radio.rxps_en`, `radio.rxps_rx_us`, `radio.rxps_sleep_us`, `radio.rxps_level`, `radio.rxps_preamble` | duty cycle |

A full flash erase returns every one of them to the defaults. The duty-cycle
periods are stored alongside the level, so a stored level still reports the
periods it was calculated with.

## What this does not do

- **No deep sleep.** A repeater has to hear packets; the MCU can only sleep
  between them. `poweroff` (deep sleep, wake on power cycle only) exists for
  parking a node, not for running one.
- **No wireless interface changes.** This profile does not touch WiFi power
  save or the observer's broker connection; an observer that keeps a station
  link will spend more than the numbers above.
- **No flash/PSRAM rail power-down.** The ESP32 light sleep used here does not
  cut VDD_SPI; the Arduino core is not built with
  `CONFIG_ESP_SLEEP_POWER_DOWN_FLASH`, which is worth roughly another 0.5–1 mA
  but needs a framework rebuild.
- **No network-level tricks.** A longer transmit preamble would let every node
  sleep proportionally longer, but it costs airtime for every sender on the
  mesh, so it is not a per-node setting.

## Choosing a level

| Situation | Setting |
|---|---|
| Battery/solar node, mixed network | `balanced` (level 6), the default |
| Best battery life, mixed network, can accept a rare miss | `max` (level 8) |
| Whole network on 32-symbol preambles (SF ≤ 8) | `set radio.rxps level 6 preamble 32`, much cheaper than the 16-symbol default |
| Need every packet, radio must never sleep | `off` |

Measured delivery at level 6 on a 0-hop path: **8/8** direct CLI round trips
acknowledged. The guard math is what makes that hold at every level; the
capture margin shrinks as the level rises, which is why 9 and 10 are named
rather than numbered into the default scale.

## Examples

```
> powersaving
on

> get radio.rxps
> desired=on,effective=armed,supported=yes,err=0,fail=0,level=6,catch=10.2,preamble=16,rx=25313,sleep=11882

> set radio.rxps balanced
OK - on,level=6,preamble=16,rx=25313,sleep=11882

> set cpu.freq 80
OK - 80 MHz

> get cpu.freq
> 80
```
