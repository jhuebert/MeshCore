# Mesh Clock Sync: User Guide

Give a repeater a plausible UTC from the adverts it already hears, so features
that need a clock, most importantly fleet `!at` scheduling, work on a node with
no GPS, no NTP and no battery-backed RTC.

**Off by default.** Enabling it changes nothing else; disabling it changes
nothing else either.

---

## Why

A repeater with no clock source starts its RTC at a fallback date. Anything that
compares times is then wrong, and the fleet feature refuses `!at` scripts because
it cannot trust the node's clock (`FLEET_AT_CLOCK_FLOOR`). If you already have
GPS, NTP, or set the clock with the `time` command, you do not need this.

## Behaviour

Every advert carries a signed Unix-epoch timestamp from its sender. An advert
is eligible only when its timestamp is **at or after this firmware's build
epoch** (`__DATE__`/`__TIME__`, interpreted as UTC). There is no grace period:
an older timestamp is rejected and never enters the batch. The comparison is
wrap-safe. The compiler supplies local build time, so sites whose build host uses
a non-UTC timezone may conservatively reject some otherwise-current adverts.

When mesh clock sync is **on**, each distinct source contributes **one vote** per batch (up to the configured batch size, default 33).
When the batch fills, the repeater takes the **median** of the sources' predicted
"now" and counts how many sources agree with it:

- **too few agree**: nothing happens; the batch is dropped and a new one starts.
- **the median is close to the node's own clock** (within 60 s): nothing happens;
  the node is already in sync.
- **enough sources agree and the clock differs**: the RTC is stepped **once** to
  the median, and a new batch starts.

The median is deliberately robust: a minority of sources with a wrong clock
cannot drag the result. Agreement (an inlier count) answers "is there a cluster?"
directly; a standard deviation would be inflated by any single extreme value.

A sample's age does not matter. Because the node's clock advances at roughly real
rate even while wrong, every sample predicts the same "now", so a batch may be
collected over hours and its samples still cluster within seconds.

That median mode is the default (`mode=mesh`). Two further modes pin time to
specific keys instead, described next.

## Modes and trusted keys

`clock mesh mode mesh|trusted|auto` selects the source of time. The mode
persists, and existing configs migrate to `mesh`, so an upgrade changes
nothing until you opt in.

- `mesh` (default): the median behaviour above, unchanged.
- `trusted`: only pinned pubkeys decide. Non-trusted adverts are ignored. If
  the trusted source goes silent, the clock holds its last value and drifts
  naturally. There is no mesh fallback in this mode, and choosing it means
  choosing to never fall back.
- `auto`: trusted is primary, mesh is fallback. Until a trusted advert is
  heard this boot, `auto` behaves as `mesh` (there is no dead period waiting
  for a trusted node that may not exist). Once trusted owns the clock, mesh
  samples keep collecting silently but never step, so the batch is warm for a
  failover. If every pinned key is silent for longer than the timeout, the
  node falls back to the mesh median. The first trusted advert after an
  outage reclaims the clock at once.

Pin keys with `clock mesh trusted add <64-hex-pubkey>` (full 64 character hex
public key only, the same form as `setperm {pubkey-hex}`; no contact name
lookup). At most 3 keys can be pinned (`MESHCLOCK_TRUSTED_MAX`). One
well-run GPS- or NTP-backed node is sufficient; pinning more buys
availability (another source if the first dies), not agreement, because
adverts are not combined (see below). Trusted nodes are expected to advert
with time from a trusted source (GPS, NTP over WiFi, or a manually set
clock). Matching is a full 32-byte compare of the advert key, so a Sybil
key that merely collides on the 4-byte mesh fingerprint does not count.

Trusted adverts are not combined. Each one is taken as truth on its own,
like querying a single NTP server: its timestamp is compared with the local
clock under the `min-diff` deadband only. Within the deadband the node is
in-sync and trusted owns the clock; beyond it the RTC steps to the advert
timestamp. The mesh `slots`, `min-agree` and `tolerance` knobs do not apply
to trusted sources. When several keys are pinned, the latest trusted advert
heard wins, so accurate sources (each NTP-synced well within the deadband)
never fight, while a pinned key with a broken clock drags followers until
another trusted advert, or the mesh fallback in `auto`, supersedes it. That
is the single-NTP-server risk: a pinned key that is compromised, or whose
GPS/NTP source is spoofed, fully compromises followers while it is heard.
An advert timestamp is set when the advert is generated, so a flooded copy
sets the clock behind true time by its transit delay (usually seconds).

A replay guard remembers the highest advert timestamp seen per trusted key
and ignores adverts at or below it, so a captured trusted advert replayed
days later cannot roll the clock back once the key has been heard. A
first-ever replay against a fresh node that has never heard the key is
indistinguishable from a legitimate late flood copy: setting the node's time
out of band first does not separate the two, because a replayed advert beyond
the deadband steps a correctly set clock just the same. The guard is a
high-water mark, so a trusted source whose own clock steps backward (for
example an NTP correction after running ahead) is ignored until a trusted
configuration change or a reboot clears it; other pinned keys are
unaffected.

Any trusted decision (step or in-sync) and any mesh step clears the mesh
batch, because samples gathered under the old clock must not decide under
the new one. Changing the mode, the timeout, or the trusted list clears the
replay guard and resets the source to mesh, and a mode change also clears
the mesh batch.

Failover uses a fixed timeout in hours, set with `clock mesh timeout <hours>`
(default 72, range 1 to 168). Any new trusted advert resets the timer,
including a manual advert (a flood repeat of an advert already counted does
not), and no adaptive cadence estimate is used, so cadence changes
cannot drag the threshold around. The default covers the 47 hour flood advert
default plus jitter. Set it just above your trusted nodes' advert cadence:
for example `clock mesh timeout 36` for a 12 hour flood cadence, or
`clock mesh timeout 6` for a directly heard 2 minute zero-hop node. The
1 hour floor is the accepted cost of hour granularity.

A filter rule or advert rate limiter on another node that drops a trusted
node's adverts can stop copies reaching you, which looks exactly like that
node being down, and `auto` will fail over. Keep trusted nodes' adverts
exempt from advert-dropping rules along the path. A forwarding drop on this
node itself does not hide an advert it heard: the clock learns from heard
adverts whether or not they are relayed.

### Recommended setup

1. Set the node's time out of band first (serial `time` command), so honest
   sources start in-sync instead of stepping a fallback clock before the
   trusted source is heard. This does not protect against a first-contact
   replayed trusted advert (see above).
2. Pin your GPS- or NTP-backed node(s): `clock mesh trusted add
   <64-hex-pubkey>`. One well-run node is enough; pin spares only for
   availability if it goes down. Check the list with
   `clock mesh trusted list`.
3. Set the timeout just above their advert cadence, then enable:
   `clock mesh timeout 36`, `clock mesh mode auto`, `clock mesh on`.

## When not to use it

- You have a real clock source (`time`, GPS, NTP). Mesh clock sync does not
  detect or defer to one; leave it off.
- **Public adverts are not a root of trust.** N distinct fingerprints are N keys,
  not N independent operators. The quorum filters broken clocks, nothing more. On
  a mesh where anyone can inject keys, this is not a security boundary; treat the
  result as "plausible", not "authoritative". Median mode assumes an honest
  majority, trusted mode assumes the pinned keys are honest, and `auto`
  assumes the pinned keys are honest while heard and an honest majority when
  they are not.
- A dense, long-lived mesh may hold stale signed adverts dated on or after this
  firmware's build epoch that happen to agree and look like consensus. The strict
  build-time floor rejects pre-build timestamps, but advert signatures prove
  authorship, not freshness; do not enable this where a wrong clock has serious
  consequences.

## CLI reference

| Command | Effect |
|---|---|
| `clock mesh` | Status: `off mode=<mode> src=<source> slots=<a>/<s> tol=<t>/<d> timeout=<h>h now=<iso-time>`, or `on mode=<mode> src=<source> samples=<n>/<cap> last=<result> slots=<a>/<s> tol=<t>/<d> timeout=<h>h now=<iso-time>` |
| `clock mesh on` | Enable |
| `clock mesh off` | Disable |
| `clock mesh slots <slots> <min-agree>` | Set the batch size and the quorum: both values are required and applied as a pair; persists |
| `clock mesh tolerance <tolerance-s> <min-diff-s>` | Set the inlier window and the deadband: both values are required and applied as a pair; persists |
| `clock mesh mode mesh\|trusted\|auto` | Select the source of time; persists. Drops the mesh batch, clears the replay guard, resets the source |
| `clock mesh timeout <hours>` | Set the trusted failover timeout in hours (`1..168`, default 72); persists. Clears the replay guard, resets the source |
| `clock mesh trusted add <64-hex-pubkey>` | Pin a trusted key; persists. Refuses duplicates and a full list of 3 |
| `clock mesh trusted del <idx>` | Remove the trusted key at the 0-based index (later keys shift down); persists |
| `clock mesh trusted clear` | Remove all trusted keys; persists |
| `clock mesh trusted list [<start-idx>]` | List trusted keys as `0:<64hex> 1:<64hex>`; a truncated listing ends with `; next=N`. Empty list: `no trusted keys` |
| `clock mesh stats` | Statistics of the last evaluated mesh batch: `median=+4s range=-3s/+9s inliers=30`, or `none` if no mesh batch has evaluated |

`slots` is the distinct-sources-per-batch figure the batch fills at (the
compile-time `MESHCLOCK_SLOTS`, 33, is both the shipped default and the upper
bound; the valid runtime range is `3..33`). `min-agree` is the agreeing sources
the batch needs before the RTC is stepped (`2..slots`). `tolerance` is how
close a source must be to the median to count as an inlier (`1..65535`
seconds, zero is refused: it would deadlock consensus outright). `min-diff`
is the deadband: a median this close to the node's clock is left alone
(`0..65535` seconds; zero means the clock always steps). Both pairs are
validated independently: a bad pair is rejected as a whole, nothing is
applied, and the batch already in flight is dropped when a setting changes:
samples gathered under old rules never decide under new ones. An even `slots`
value is allowed; the median is then the upper-middle value.

```
> clock mesh slots 9 6
OK - mesh clock slots 9/6

> clock mesh tolerance 300 120
OK - mesh clock tolerance 300/120
```

Like the other fork CLIs (`filter`, `battery`, `fleet`), the command is refused
whole (nothing is enabled or disabled) when it is too long for the CLI's
buffer (`Err - command too long`) or carries an odd number of double quotes
(`Err - unbalanced quotes`); an unexpected extra word answers
`Err - clock mesh takes on|off|slots|tolerance|mode|timeout|trusted|stats`.

The status fields, in order, are: `mode=` (the configured mode), `src=` (the
source that currently owns the clock: `trusted`, `mesh`, or `none` when off or
when trusted mode has heard nothing yet),
`samples=` and `last=` (mesh batch progress and the last decision, shown when
on), `slots=` (quorum over capacity, `22/33` by default; it shares the
batch-size denominator with `samples=`, so the line reads as collected,
required, out of capacity. This order changed from capacity over quorum in
the release that added trusted mode, so scripts that read the first `slots=`
number as capacity must be updated), `tol=` (tolerance over deadband),
`timeout=` (the trusted failover timeout in hours) and `now=` (below).
`last=` describes the last decision from the active source, so in `auto`
while trusted is primary it describes the trusted decision, while
`clock mesh stats` describes the last silent mesh batch. Those two medians
can legitimately differ (for example a trusted step alongside a mesh median
that is far off), and that divergence is the diagnostic signal for a trusted
source that disagrees with the mesh.

`clock mesh stats` shows only the mesh batch: `median=` is the mesh median
delta against local time, `range=` is min to max delta in that batch, and
`inliers=` is the inlier count to compare against the quorum in `slots=`.
Statistics are recorded on every mesh evaluation, including no-consensus and
build-floor rejections, so the failed batch is exactly the one stats
describes. Before any mesh batch has evaluated, including in pure `trusted`
mode, it replies `none`. There is no trusted batch statistics and no
`trusted_delta=` field; mesh statistics are sufficient for diagnosis, and
trusted decisions are visible through `src=` and `last=`.

The status `last=` field is one of:

| Value | Meaning |
|---|---|
| `idle` | no batch has decided yet |
| `set(+N s)` / `set(-N s)` | clock stepped to the decided time |
| `in-sync(N s)` | decided time was within the deadband of the node clock; nothing changed |
| `no-consensus` | not enough sources agreed; batch dropped |

`last=` is status only: it is **not** persisted, so a reboot reports `idle`.

`now=` is the node's current RTC time as an ISO 8601 UTC timestamp
(`YYYY-MM-DDTHH:MM:SSZ`), e.g. `2026-11-01T14:05:00Z`; the trailing `Z` means
UTC. It is shown in both states, so you can see what the node currently believes
even while sync is off.

### Examples

```
> clock mesh
off mode=mesh src=none slots=22/33 tol=60/60 timeout=72h now=2026-11-01T14:02:00Z

> clock mesh on
OK - mesh clock sync on

> clock mesh
on mode=mesh src=mesh samples=12/33 last=idle slots=22/33 tol=60/60 timeout=72h now=2026-11-01T14:05:00Z

> clock mesh slots 15 10
OK - mesh clock slots 15/10

> clock mesh
on mode=mesh src=mesh samples=12/15 last=idle slots=10/15 tol=60/60 timeout=72h now=2026-11-01T14:06:00Z

# later, once a batch of sources has agreed
> clock mesh
on mode=mesh src=mesh samples=0/15 last=set(+31536000s) slots=10/15 tol=60/60 timeout=72h now=2027-11-01T14:05:00Z

> clock mesh stats
median=+31536000s range=+31536000s/+31536000s inliers=15

> clock mesh mode auto
OK - mesh clock mode auto

> clock mesh trusted add 00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff
OK - mesh clock trusted added

> clock mesh timeout 36
OK - mesh clock timeout 36h

> clock mesh
on mode=auto src=trusted samples=18/33 last=in-sync(4s) slots=22/33 tol=60/60 timeout=36h now=2026-12-05T12:00:00Z

> clock mesh stats
median=+4s range=-3s/+9s inliers=30
```

## Persistence

The enabled flag, the four tuning knobs, the mode, the trusted timeout and
the trusted key list persist in the unified **`/fork_cfg`** file (mesh clock
field, CRC-checked). The batch, the replay guard, the source state, the mesh
statistics, the last result and its delta are RAM-only: a reboot always
starts a fresh, empty batch in mesh state. A `clock mesh` command is written
to flash about **3 seconds** later, staged the same way as the other configs
(scratch file, read back and checked, previous config kept as a backup, then
swapped in). Records in the original per-feature format (`/meshclock`) are
still read once on the first boot with the unified file and migrated: the
v2 record (enabled plus knobs) carries its flag and knobs over, and a v1
record (enabled flag only) carries the flag with the knobs at their
defaults. Neither legacy record has trusted fields, so mode, timeout and
trusted list take `mesh`, the default timeout and an empty list on that
migration; set them afterwards with the `clock mesh` commands above.

## Defaults

| Setting | Default | Meaning |
|---|---|---|
| `MESHCLOCK_SLOTS` | 33 | distinct sources held per batch; also the runtime upper bound |
| `MESHCLOCK_MIN_AGREE` | 22 | agreeing sources required to step the clock |
| `MESHCLOCK_TOLERANCE_SECS` | 60 | how close a source must be to the median to agree |
| `MESHCLOCK_MIN_DIFF_SECS` | 60 | below this difference the clock is left alone |
| `MESHCLOCK_TRUSTED_MAX` | 3 | pinned trusted keys held (a list size only; each advert stands alone) |
| `MESHCLOCK_TIMEOUT_HOURS` | 72 | trusted failover timeout in hours (`1..168`); set just above your trusted nodes' advert cadence |

The defaults are also the compile-time fallback; `MESHCLOCK_SLOTS` doubles as
the runtime upper bound (the sample array is sized for it). Sites can override
them at build time (e.g. in `platformio.local.ini`), or, without rebuilding,
set them at runtime with `clock mesh slots` and `clock mesh tolerance`; the
runtime values persist. Sparse meshes may never hear 33 distinct sources: lower
the batch and quorum to fit what the mesh actually hears (e.g. `clock mesh
slots 9 6`), and set a wider tolerance if adverts' clocks wobble by more than
60 s. The estimator uses the batch's middle value, so an odd `slots` is
recommended.

## Limits

- The design does not detect an external clock step mid-batch. If something walks
  the clock while a batch is filling and enough stale samples are already held,
  the batch can commit a clock that is off by the step. Any step by this
  feature itself clears the mesh batch, so a trusted step cannot be undone
  by a stale mesh batch. Not a concern if mesh clock sync is the node's only
  clock source.
- In `auto`, a fresh node can still be poisoned by the mesh before the trusted
  source is first heard, and in `trusted` a fresh node can be poisoned at first
  contact by a replayed trusted advert. Setting the time out of band first
  does not prevent either; it only makes honest sources in-sync.
- Trusted is per advert and absolute while heard: a pinned key whose clock
  breaks (for example its NTP is unreachable for days, so it drifts past the
  deadband) steps its followers until another trusted advert supersedes it.
  Pin only nodes whose clocks you trust, and keep their adverts exempt from
  filters. No status field counts heard pins, so in `trusted` mode a pin
  that goes silently quiet is invisible; in `auto` the timeout failover
  still shows as `src=mesh`.
- The build epoch comes from the compiler's local `__DATE__`/`__TIME__`,
  interpreted as UTC. A non-UTC build host can make the strict floor conservative
  by its timezone offset.
- A 4-byte source fingerprint can collide, dropping the second key's vote for one
  batch. Rare; accepted to keep RAM tiny.
- Modular (32-bit) arithmetic keeps timestamps correct across 2038/2106; the only
  limit is the same ±68-year ambiguity the RTC already has.
