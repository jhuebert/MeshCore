# Opt-in QA log: work in progress

Status: checkpoint. Not mergeable yet. The feature builds and its unit tests
pass, but a flashed diagnostic build is unstable on the ESP32 board and the
cause is not yet confirmed.

Branch: `repeater-filter-qa-log` (cut from `repeater-filter`).

## What it is

A developer-only, bounded diagnostics log for the repeater fork. It exists so a
node with no serial access can still be debugged: temporary log lines survive
reboots and hangs, and the tail is readable over the normal CLI.

Normal and release builds contain none of it. It compiles only when
`WITH_QA_LOG` is defined, and it is never set by release tooling.

## What was done

- New fork-owned module: `examples/simple_repeater/QaLog.h`, `QaLog.cpp`,
  `QaLogConfig.h`.
  - When `WITH_QA_LOG` is undefined, every entry point is a real empty inline
    function, not a macro. Argument side effects still run, so a temporary call
    cannot change behaviour, and the optimizer removes it entirely.
  - When defined, lines are written through to `/qa_log`, capped at 24 KiB. At
    the cap the file is reset rather than growing without bound.
  - Each line is `t=<millis> tag=<TAG> <payload>`.
- CLI, dispatched from `MyMesh::handleCommand()` after the companion `xx|`
  prefix is stripped:
  - `qa log [<ofs>]` returns `ofs=N tot=N <chunk>`, with `next=M` while more
    remains. Newlines render as `;` so a remote reply stays one line.
  - `qa clear` removes the file.
  - `qa status` reports bytes used, cap and boot count.
- Generic call sites only, all in fork-owned code:
  - CLI entry, one line per handler, logging the verb only so PSKs and
    passwords never reach flash: filter, battery, fleet, clock, ham, radio2,
    ota, onlineOta, bot, mqtt, rxps, power.
  - Persistence load and save with tag, operation and result: FilterRules,
    BatteryGate, FleetManager, HamMode, MeshClockSync, ChatBot, Radio2,
    MQTTObserver.
  - State changes: feature enable/disable, battery suspend/resume, OTA
    stage/apply/abort/rollback, online OTA phase, RXPS and CPU frequency apply,
    MQTT connect/disconnect.
- `PersistUtil.h` gained `fsOpenAppend()`, and `MyMesh::openAppend()` now
  delegates to it, so the platform-specific append-open has one home.
- `MyMesh.cpp` carries glue only: include, `qaLogInit()` in `begin()`, the
  `qaCli()` dispatch, and the `openAppend()` delegation. There are no log
  statements in upstream files. `MyMesh.h` is unchanged.
- ESP32 builds log `esp_reset_reason()` on the BOOT line, which is what the
  next debugging step depends on.
- New native suite `test/test_qa_log/` and environment `native_qa_log`, added
  to the promote-stable gate. 6 tests, all passing, covering the BOOT line,
  verb-only CLI logging, persistence and state lines, chunked read with `next=`,
  offset clamping and the cap reset.
- `AGENTS.md` records the convention: opt-in diagnostics compile only behind
  their flag, an agent may add `qaLog*()` statements anywhere to debug a live
  problem, and those temporary statements are removed when the investigation
  ends.
- The local QA skill (`~/.opencode/skill/meshcore-release-hardware-qa`) was
  updated with a diagnostics-build section and lessons. It is outside this
  repository and is not part of this branch.

## What was verified

- Full host gate green: 1062 tests across all native environments, plus the
  tooling tests.
- Both firmware targets build with and without the flag. The release build
  contains zero `qaLog` symbols, and the stack gate reports no frame at or
  above 2048 B.
- On hardware, the log itself works: BOOT, PERSIST, STATE and CLI lines appear,
  `qa log` reads them back, and `qa clear` empties the file.

## What is in progress

The diagnostic build is unstable on the ESP32-S3 (Xiao S3 WIO). After a flash
the node reboots repeatedly, roughly one boot sequence (about 850 bytes of log)
per cycle, so most CLI commands time out and only short `qa` commands sometimes
answer in the gap. The release build flashed the same way is stable.

Ruled out so far: the `qaCli()` dispatch. Disabling it and rebuilding changed
nothing, so the CLI hook is not the trigger.

Leading hypothesis, not yet confirmed: the log writes during `begin()` slow
startup enough to disturb the OTA boot-health check, which then rolls back and
reboots. That would explain a boot loop that only appears on builds carrying the
extra boot-time file writes.

The build currently on the Xiao already logs `esp_reset_reason()`, so one boot
line settles whether this is a panic, a watchdog reset or a software rollback.

## What is left to do

1. Power-cycle the Xiao. It is unresponsive to CLI commands and has no USB
   attached here. It is running a diagnostic build, not a release build.
2. Read `qa log 0` and check `reset=` on the BOOT line.
3. Reduce boot-time cost regardless of the answer:
   - do not write the BOOT line from `qaLogInit()`, defer it to the first loop
     pass;
   - drop the file-size probe at init, or defer it as well;
   - consider not opening the file at all until the first real log line.
4. Re-test on hardware: idle stability, then `ver`, `filter` and `battery` with
   the log empty and again after it has content.
5. Run the T1000-E (nRF52) through the same checks, since the append-open path
   differs per filesystem family.
6. Re-run the full host gate and the off-path check (no `qa` command, no
   `/qa_log` file, no symbols), then re-read the diff.
7. Only then commit as a normal feature and open it for review.

## Known gaps

- The reader was originally using `seek()`, which some platform `File` handles
  ignore in read mode; that handed back the head of the file forever. It now
  skips by reading. Keep it that way.
- `qaLog` writes one file open per line. That is deliberate for write-through
  robustness, but it is the main cost to watch on the boot path.
- No runtime on/off switch and no category levels, by decision.
