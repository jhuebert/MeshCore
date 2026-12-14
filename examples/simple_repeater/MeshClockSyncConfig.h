// MeshClockSyncConfig.h: build-time tunables for mesh clock sync
// (MeshClockSync.h/.cpp). All values have an #ifndef default; override via
// build_flags (e.g. in platformio.local.ini: -DMESHCLOCK_SLOTS=15) or by
// editing the defaults below. See MESHCLOCK.md for the user manual.

#ifndef _MESH_CLOCK_SYNC_CONFIG_H
#define _MESH_CLOCK_SYNC_CONFIG_H

// distinct sources held per batch. This is also the quorum size: the batch
// fills, decides once, then clears, so there is no separate time window or
// second threshold. This is both the shipped default and the compile-time
// upper bound the sample array is sized for; at runtime it can be lowered
// (with the quorum below) via `clock mesh slots`, see MESHCLOCK.md.
// 33 is odd, so the median is the single middle value.
#ifndef MESHCLOCK_SLOTS
  #define MESHCLOCK_SLOTS 33
#endif

// a candidate counts as agreeing with the median when it is within this many
// seconds of it (default; runtime-tunable via `clock mesh tolerance`)
#ifndef MESHCLOCK_TOLERANCE_SECS
  #define MESHCLOCK_TOLERANCE_SECS 60
#endif

// agreeing sources required before the clock is stepped: two thirds of the
// default batch. This is the shipped default; `clock mesh slots` sets it at
// runtime together with the batch size.
#ifndef MESHCLOCK_MIN_AGREE
  #define MESHCLOCK_MIN_AGREE 22
#endif

// deadband: a median closer than this to the node's own clock is "close
// enough", so the RTC is left alone and the batch reports in-sync
// (default; runtime-tunable via `clock mesh tolerance`)
#ifndef MESHCLOCK_MIN_DIFF_SECS
  #define MESHCLOCK_MIN_DIFF_SECS 60
#endif

// pinned trusted keys: full 32-byte pubkeys whose advert times are taken as
// truth in trusted/auto mode (see MESHCLOCK.md). Each advert stands alone
// (no combining across keys), so this cap is only a list size.
#ifndef MESHCLOCK_TRUSTED_MAX
  #define MESHCLOCK_TRUSTED_MAX 3
#endif

// trusted failover timeout in hours: how long all pinned keys may be silent
// (on the monotonic clock) before auto falls back to the mesh median. The
// default covers the 47 h flood advert default plus jitter.
#ifndef MESHCLOCK_TIMEOUT_HOURS
  #define MESHCLOCK_TIMEOUT_HOURS 72
#endif
#define MESHCLOCK_TIMEOUT_MIN_HOURS 1
#define MESHCLOCK_TIMEOUT_MAX_HOURS 168

// persisted legacy config (see MeshClockSync.cpp for the record): v2 carries
// the enabled flag plus the runtime batch-size/quorum and tolerance/deadband
// knobs. It stays v2 unchanged: it is only a migration source for the unified
// /fork_cfg store, where mode, timeout and trusted keys ride as fields 6-8.
#ifndef MESHCLOCK_CFG_FILE
  #define MESHCLOCK_CFG_FILE "/meshclock"
#endif
#define MESHCLOCK_CFG_VERSION 2

// hard floor for the runtime batch size (`clock mesh slots`); a smaller batch
// has no median worth taking. Not a tunable: a range bound the CLI and the
// loader both enforce.
#define MESHCLOCK_SLOTS_MIN 3

static_assert(MESHCLOCK_MIN_AGREE >= 2 && MESHCLOCK_MIN_AGREE <= MESHCLOCK_SLOTS,
              "MESHCLOCK_MIN_AGREE must be within the batch");
static_assert(MESHCLOCK_SLOTS_MIN >= 2 && MESHCLOCK_SLOTS_MIN <= MESHCLOCK_SLOTS,
              "MESHCLOCK_SLOTS_MIN must be within the batch");
// The shipped defaults are also the persisted record's initial values, so a
// build-time override outside the loader's ranges would save a record the
// loader then rejects (and the staged save would retry forever). Fail at
// compile time instead: these are the same bounds the setters enforce.
static_assert(MESHCLOCK_SLOTS <= 255, "MESHCLOCK_SLOTS must fit the uint8 record field");
static_assert(MESHCLOCK_TOLERANCE_SECS >= 1 && MESHCLOCK_TOLERANCE_SECS <= 65535,
              "MESHCLOCK_TOLERANCE_SECS must be 1..65535");
static_assert(MESHCLOCK_MIN_DIFF_SECS >= 0 && MESHCLOCK_MIN_DIFF_SECS <= 65535,
              "MESHCLOCK_MIN_DIFF_SECS must be 0..65535");
static_assert(MESHCLOCK_TIMEOUT_HOURS >= MESHCLOCK_TIMEOUT_MIN_HOURS &&
              MESHCLOCK_TIMEOUT_HOURS <= MESHCLOCK_TIMEOUT_MAX_HOURS,
              "MESHCLOCK_TIMEOUT_HOURS must be within the CLI timeout range");
static_assert(MESHCLOCK_TRUSTED_MAX >= 1 && MESHCLOCK_TRUSTED_MAX <= 255,
              "MESHCLOCK_TRUSTED_MAX must be 1..255");

#endif // _MESH_CLOCK_SYNC_CONFIG_H
