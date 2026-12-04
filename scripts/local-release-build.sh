#!/usr/bin/env bash
#
# local-release-build.sh — build a filter release's firmware locally and upload
# the assets to its GitHub release, without burning GitHub-hosted runner time.
#
# Usage:
#   scripts/local-release-build.sh [options] <release-url-or-tag>
#
# A release URL works from any clone; a bare tag additionally assumes the
# clone has a remote named "fork" pointing at the release's repo (falling
# back to the URL works everywhere). Requires gh (authenticated), git,
# python3, and bash 4.4+.
#
#     -j, --jobs N        parallel build workers (default: 4)
#     --targets LIST      comma/space/newline-separated target list
#                         (default: every repeater target, observers included)
#     --filter REGEX      build only targets matching REGEX (subset of default)
#     --retry-failed      rebuild only the targets the previous run failed: a
#                         second pass for failures a busy runner causes
#                         (resource exhaustion, registry hiccups), once the
#                         first pass has left the machine to itself
#     --no-upload         build and collect artifacts only
#     --no-warmup         skip the serial first-build-per-platform phase (faster
#                         start, but concurrent first-time toolchain installs
#                         into the PlatformIO home can race)
#     --prune             delete a target's .pio/build and .pio/libdeps dirs as
#                         soon as its artifacts are collected, and as soon as a
#                         failed target is given up on: a full release needs
#                         ~50 GB of per-target trees otherwise, which no hosted
#                         runner has (reruns stop being incremental)
#     --build-dir DIR     persistent work dir
#                         (default: ~/.cache/meshcore-release-build/<tag>)
#     --allow-build-failures
#                         report targets that failed to build but exit 0: the
#                         release keeps the targets that did build (a rerun with
#                         --filter or --retry-failed rebuilds the rest). An
#                         incomplete run or a failed upload still exits non-zero.
#     --dry-run           resolve the release, list targets, exit
#     -h, --help          this help
#
# What it does:
#   1. Resolves the release (URL or tag) via gh, and the exact source commit it
#      names (target_commitish) so file versions match the release body.
#   2. Checks that commit out into a persistent git worktree — reused between
#      runs of the same tag, so .pio/build makes reruns incremental.
#   3. Lists the release tree's repeater targets with build.sh (observers
#      included, so every release ships the full set).
#   4. Builds them N at a time, mirroring build.sh's per-target logic (it cannot
#      be called directly in parallel: it wipes out/ on every invocation).
#      A target that fails on a transient registry, toolchain or host-resource
#      error is retried automatically; a compile or link error fails at once.
#      The tail of a failed target's log is printed, so the job log keeps the
#      reason after the runner is gone.
#   5. Uploads each target's artifacts as soon as it finishes (a small capped
#      pool of gh release upload --clobber runs beside the build pool).
#
# Environment parity with the releases CI cuts: FIRMWARE_VERSION is the tag
# itself (v<version>, no commit sha, exactly what filter-release.yml's version
# job derives) and PLATFORMIO_BUILD_FLAGS starts with -fstack-usage. Uploaded
# app images are named <env>-v<version>.bin. Artifacts land in
# <build-dir>/<tag>/out/ as well as on the release, so a failed upload never
# loses a build.
#
# Build environment isolation: PlatformIO runs from a dedicated venv (not your
# system Python packages), and every compiler/toolchain comes from the
# PlatformIO home — pinned, self-contained downloads, the same ones CI installs.
# Nothing else on the machine participates in the build. The bytes that vary
# with where/when a build runs are only the embedded build date, the IDF
# compile time-of-day, the PlatformIO home path prefix that the Arduino
# framework embeds via __FILE__, and the SHA256 trailers derived from those —
# all benign, and all shared by every asset in one release (CI's own reruns
# vary the same way; to match CI's exact bytes, export
# PLATFORMIO_CORE_DIR=/home/runner/.platformio after creating that path —
# PlatformIO 6 reads PLATFORMIO_CORE_DIR, not the older PLATFORMIO_HOME_DIR).
#
set -euo pipefail

die() { echo "local-release-build: $*" >&2; exit 1; }
info() { echo "local-release-build: $*"; }

# Hosted runners pair a four-core CPU with a small disk, and a full release
# plus the restored PlatformIO cache sits close to both limits. Log the
# headroom at the start and end so a resource-driven failure can be told from a
# compile error instead of reading like a random target failure.
resource_report() {
  df -Pk "$build_dir" 2>/dev/null \
    | awk 'NR == 2 { printf "local-release-build: disk: %.1f GB free\n", $4 / 1048576 }'
  if command -v free >/dev/null 2>&1; then
    free -h 2>/dev/null | awk '/^Mem:/ { print "local-release-build: memory: " $7 " available of " $2 }'
  fi
}

# Ctrl-C must take the whole tree down: the build workers and the uploader run
# as asynchronous commands, which bash makes ignore SIGINT when job control is
# off, so the terminal's INT would otherwise leave them building and uploading
# after the main script exits (and the uploader's poll loop has no other exit).
kill_tree() {  # kill_tree <pid> — SIGTERM a process and all its descendants
  local pid=$1 kid
  for kid in $(ps -o pid= --ppid "$pid" 2>/dev/null); do
    kill_tree "$kid"
  done
  kill -TERM "$pid" 2>/dev/null || true
}
interrupted=""
cleanup() {
  trap - INT TERM EXIT   # no re-entry via exit
  local pid
  for pid in ${build_pids[@]+"${build_pids[@]}"}; do
    kill_tree "$pid"
  done
  [[ -n ${uploader_pid:-} ]] && kill_tree "$uploader_pid"
  if [[ -n $interrupted ]]; then
    info "interrupted — builds and uploads stopped; a rerun is incremental"
    exit 130
  fi
}
trap 'interrupted=1; cleanup' INT
trap 'interrupted=1; cleanup' TERM
trap cleanup EXIT

usage() { sed -n '2,/^set -euo/p' "${BASH_SOURCE[0]}" | sed '$d' | sed 's/^# \{0,1\}//'; }

# ---------------------------------------------------------------- modes ----
# Internal modes run inside the release checkout (WORKER_DIR) with the build
# environment already prepared by the orchestrator (venv PATH). Target listing,
# platform mapping and building share one code path.

# every repeater target of the checked-out tree, including the optional MQTT
# observer targets, so each release ships the full set (no separate observer
# channel). build.sh list already covers envs from observer_targets.ini.
if [[ ${1:-} == __list ]]; then
  cd "$WORKER_DIR"
  # STM32WLE5 repeaters (256 KB flash, ~224 KB app region) no longer fit the
  # fork's repeater firmware at HEAD (radio2 etc. overflow .rodata):
  # wio-e5_repeater by 5.7 KB even with library LTO, RAK_3x72_repeater and
  # Tiny_Relay_repeater without it, wio-e5-mini_repeater and
  # wio-e5-repeater_bridge_rs232 by 7.8/8.0 KB with it. Excluded from the
  # release build; the envs remain in the tree for upstream parity.
  bash build.sh list | grep -i repeater \
    | grep -vE '^(wio-e5_repeater|wio-e5-repeater_bridge_rs232|wio-e5-mini_repeater|RAK_3x72_repeater|Tiny_Relay_repeater)$'
  exit 0
fi

# "target platform" lines for the targets given as arguments (platform family
# detection identical to build.sh's get_platform_for_env)
if [[ ${1:-} == __platforms ]]; then
  shift
  cd "$WORKER_DIR"
  PIO_CONFIG_JSON=$(pio project config --json-output)
  for target in "$@"; do
    platform=$(printf '%s' "$PIO_CONFIG_JSON" | python3 -c "
import sys, json, re
data = json.load(sys.stdin)
for section, options in data:
    if section == 'env:$target':
        for key, value in options:
            if key == 'build_flags':
                for flag in value:
                    match = re.search(r'(ESP32_PLATFORM|NRF52_PLATFORM|STM32_PLATFORM|RP2040_PLATFORM)', flag)
                    if match:
                        print(match.group(1))
                        sys.exit(0)
")
    echo "$target ${platform:-none}"
  done
  exit 0
fi

# build one target: compile + collect artifacts, mirroring build.sh
# build_firmware() (build.sh cannot be called in parallel: its top level does
# rm -rf out on every invocation). Artifact paths are printed on stdout; all
# chatter goes to stderr so the orchestrator can capture the file list.
if [[ ${1:-} == __worker ]]; then
  target=$2
  cd "$WORKER_DIR"

  firmware_version_string="${FIRMWARE_VERSION}"
  firmware_build_date=$(LC_ALL=C date '+%d-%b-%Y')   # %b is locale-dependent; CI runs C.UTF-8

  # flags release firmware has always been built with: stack usage metadata
  # (codegen unchanged, consumed by the stack gate below) + version string
  export PLATFORMIO_BUILD_FLAGS="-fstack-usage -DFIRMWARE_BUILD_DATE='\"${firmware_build_date}\"' -DFIRMWARE_VERSION='\"${firmware_version_string}\"'"

  # Release assets are named <env>-v<version>.bin. The firmware version string
  # is the same sha-free v<version>, so the node can build the download URL
  # from its version token and its own environment.
  file_base="${target}-${FIRMWARE_VERSION}"
  mkdir -p out

  platform=${WORKER_PLATFORM:-}   # passed by the orchestrator's precomputed map

  pio run -e "$target" 1>&2

  # stack usage gate, moved here from filter-release.yml's per-target CI job:
  # one big stack scratch array in boot- or loop-path code brick-reboots every
  # repeater flashed with the release (2026-10: an 8.5 KB scratch in
  # FilterRules::load overflowed the 4 KB nRF52 / 8 KB ESP32 loop task stacks
  # at boot). A failing gate fails the target, exactly as CI did.
  python3 - "$target" <<'EOF' 1>&2
import os, sys

limit = 2048
su_dir = os.path.join('.pio', 'build', sys.argv[1])

# repo code only: src/ and examples/. Vendored crypto (lib/ed25519) and
# libdeps libraries carry frames above the limit that ship today and are
# not what this repo edits; gating them would train everyone to ignore
# the check. The frames this repo owns are the ones it can break.
su_files = []
for sub in ('src', 'examples'):
    base = os.path.join(su_dir, sub)
    if not os.path.isdir(base):
        continue
    for root, _dirs, files in os.walk(base):
        su_files += [os.path.join(root, f) for f in files if f.endswith('.su')]

if not su_files:
    sys.exit(f'ERROR: no .su files under {su_dir} — the build did not run with -fstack-usage, check is blind')

# .su lines are "file:line:col:function\tbytes\ttype"
offenders = []
for path in su_files:
    for line in open(path):
        if not line.strip():
            continue
        loc, size = line.split('\t')[:2]
        if int(size) >= limit:
            offenders.append(f'{size} B  {loc}')

if offenders:
    sys.exit(f'ERROR: stack frames >= {limit} B (loop task is 4 KB on nRF52, 8 KB on ESP32):\n' + '\n'.join(offenders))
print(f'OK: {len(su_files)} translation units, no stack frame >= {limit} B')
EOF

  # artifact collection per platform family, identical to build.sh
  # ("|| true" included: build.sh tolerates a missing merged/zip companion)
  case $platform in
    ESP32_PLATFORM)
      pio run -t mergebin -e "$target" 1>&2
      cp ".pio/build/$target/firmware.bin" "out/${file_base}.bin" 2>/dev/null || true
      cp ".pio/build/$target/firmware-merged.bin" "out/${file_base}-merged.bin" 2>/dev/null || true
      ;;
    NRF52_PLATFORM)
      # nRF52 OTA targets also ship a merged seed UF2 (Stage0 + seed app) so
      # the one-time seed is one drag, not a rebuild. SoftDevice version,
      # track and QSPI pins come from the target's own config.
      ota_ld=$(awk -v t="[env:$target]" '$0 == t { f=1; next } f && /board_build\.ldscript/ { print $3; exit }' ota_targets.ini)
      if [[ $ota_ld == boards/nrf52840_s140_v*_ota.ld || $ota_ld == boards/nrf52840_s140_v*_qspi.ld ]]; then
        case $ota_ld in
          *v6_ota.ld)   sd=v6; track=dual ;;
          *v7_ota.ld)   sd=v7; track=dual ;;
          *v6_qspi.ld)  sd=v6; track=qspi ;;
          *v7_qspi.ld)  sd=v7; track=qspi ;;
          *) die "cannot derive SoftDevice/track from $ota_ld for $target" ;;
        esac
        # per-worker private copy: all workers share this worktree, so the
        # Stage0 build dir must be unique per worker
        stage0dir="boards/.stage0-$$"
        rm -rf "$stage0dir"
        cp -r boards/nrf_ota_stage0 "$stage0dir"
        trap 'rm -rf "$stage0dir"' EXIT
        arm="$HOME/.platformio/packages/toolchain-gccarmnoneeabi/bin/arm-none-eabi"
        if [[ $track == qspi ]]; then
          varini=$(grep -l "^\[env:${target%_ota}\]" variants/*/platformio.ini 2>/dev/null | head -1) || true
          [[ -n $varini ]] || die "no variant platformio.ini for $target"
          vardir="${varini%/platformio.ini}"
          qspi_sck=$(grep -oE 'PIN_QSPI_SCK[[:space:]]+\(?[0-9]+' "$vardir/variant.h" 2>/dev/null | grep -oE '[0-9]+$' | head -1) || true
          qspi_cs=$(grep -oE 'PIN_QSPI_CS[[:space:]]+\(?[0-9]+' "$vardir/variant.h" 2>/dev/null | grep -oE '[0-9]+$' | head -1) || true
          qspi_io0=$(grep -oE 'PIN_QSPI_IO0[[:space:]]+\(?[0-9]+' "$vardir/variant.h" 2>/dev/null | grep -oE '[0-9]+$' | head -1) || true
          qspi_io1=$(grep -oE 'PIN_QSPI_IO1[[:space:]]+\(?[0-9]+' "$vardir/variant.h" 2>/dev/null | grep -oE '[0-9]+$' | head -1) || true
          qspi_io2=$(grep -oE 'PIN_QSPI_IO2[[:space:]]+\(?[0-9]+' "$vardir/variant.h" 2>/dev/null | grep -oE '[0-9]+$' | head -1) || true
          qspi_io3=$(grep -oE 'PIN_QSPI_IO3[[:space:]]+\(?[0-9]+' "$vardir/variant.h" 2>/dev/null | grep -oE '[0-9]+$' | head -1) || true
          [[ $qspi_sck =~ ^[0-9]+$ && $qspi_cs =~ ^[0-9]+$ && $qspi_io0 =~ ^[0-9]+$ && $qspi_io1 =~ ^[0-9]+$ ]] \
            || die "no QSPI pins in $vardir/variant.h for $target"
          extra=()
          [[ $qspi_io2 =~ ^[0-9]+$ ]] && extra+=("$qspi_io2")
          [[ $qspi_io3 =~ ^[0-9]+$ ]] && extra+=("$qspi_io3")
          # The app indexes the Arduino pin map; bare Stage0 needs physical GPIOs.
          elf=".pio/build/$target/firmware.elf"
          "$arm-nm" -S "$elf" > "$stage0dir/symbols"
          "$arm-objcopy" -O binary "$elf" "$stage0dir/app-flash.bin"
          gpio=$(python3 - "$stage0dir" "$qspi_sck" "$qspi_cs" "$qspi_io0" "$qspi_io1" "${extra[@]}" <<'PY'
import struct
import sys
from pathlib import Path

directory = Path(sys.argv[1])
symbols = {fields[-1]: fields for line in (directory / 'symbols').read_text().splitlines()
           if (fields := line.split())}
app_base = int(symbols['__app_base'][0], 16)
address, size = (int(field, 16) for field in symbols['g_ADigitalPinMap'][:2])
offset = address - app_base
flash = (directory / 'app-flash.bin').read_bytes()
pins = [int(arg) for arg in sys.argv[2:]]
if offset < 0 or offset + size > len(flash) or any(pin * 4 >= size for pin in pins):
    sys.exit('QSPI pin map does not fit in the app image')
physical_pins = [struct.unpack_from('<I', flash, offset + pin * 4)[0] for pin in pins]
if len(set(physical_pins)) != len(pins) or any(pin > 47 for pin in physical_pins):
    sys.exit('invalid physical QSPI GPIOs')
print(*physical_pins)
PY
          ) || die "could not resolve Stage0 QSPI GPIOs for $target"
          read -r qspi_sck qspi_cs qspi_io0 qspi_io1 qspi_io2 qspi_io3 <<< "$gpio"
          make -C "$stage0dir" SD=$sd TRACK=qspi QSPI_SCK=$qspi_sck QSPI_CS=$qspi_cs QSPI_IO0=$qspi_io0 QSPI_IO1=$qspi_io1 QSPI_IO2="$qspi_io2" QSPI_IO3="$qspi_io3"
        else
          make -C "$stage0dir" SD=$sd TRACK=dual
        fi
        (( $(wc -c <"$stage0dir/stage0_${sd}_${track}.bin") <= 4096 )) \
          || die "Stage0 for $target exceeds one 4 KB page"
        "$HOME/.platformio/packages/toolchain-gccarmnoneeabi/bin/arm-none-eabi-objcopy" -O ihex "$stage0dir/stage0.elf" "$stage0dir/stage0.hex"
        # Strip both hex EOF records and add one; the seed package reads the merged image.
        (grep -h -v ':00000001FF' "$stage0dir/stage0.hex" ".pio/build/$target/firmware.hex"; printf ':00000001FF\n') > "$stage0dir/merged.hex"
        # Remove older asset shapes for this version so a rerun cannot upload
        # an app-only zip or a UF2 seed by accident.
        rm -f "out/${file_base}.zip" "out/${file_base}.uf2" \
              "out/${file_base}-merged.zip" "out/${file_base}-merged.uf2"
        # Serial DFU seed package. The app-only firmware.zip is not a seed:
        # flashing it would write the app at the DFU bank start without Stage0.
        case $sd in
          v6) sd_req=0x00B6 ;;
          v7) sd_req=0x0123 ;;
          *) die "no DFU SoftDevice id for $sd" ;;
        esac
        nrfutil_py="$HOME/.platformio/packages/tool-adafruit-nrfutil/adafruit-nrfutil.py"
        [[ -f $nrfutil_py ]] || die "adafruit-nrfutil is missing for $target"
        "$arm-objcopy" -I ihex -O binary --gap-fill 0xFF "$stage0dir/merged.hex" "$stage0dir/merged.bin"
        python3 "$nrfutil_py" dfu genpkg --dev-type 0x0052 --sd-req "$sd_req" \
          --application "$stage0dir/merged.bin" "out/${file_base}-seed.zip"
        rm -rf "$stage0dir"
        trap - EXIT
        "$arm-objcopy" -O binary ".pio/build/$target/firmware.elf" "out/${file_base}.bin"
      else
        python3 bin/uf2conv/uf2conv.py ".pio/build/$target/firmware.hex" -c -o ".pio/build/$target/firmware.uf2" -f 0xADA52840 1>&2
        cp ".pio/build/$target/firmware.uf2" "out/${file_base}.uf2" 2>/dev/null || true
        cp ".pio/build/$target/firmware.zip" "out/${file_base}.zip" 2>/dev/null || true
      fi
      ;;
    STM32_PLATFORM)
      cp ".pio/build/$target/firmware.bin" "out/${file_base}.bin" 2>/dev/null || true
      cp ".pio/build/$target/firmware.hex" "out/${file_base}.hex" 2>/dev/null || true
      ;;
    RP2040_PLATFORM)
      cp ".pio/build/$target/firmware.bin" "out/${file_base}.bin" 2>/dev/null || true
      cp ".pio/build/$target/firmware.uf2" "out/${file_base}.uf2" 2>/dev/null || true
      ;;
  esac

  # a target that compiled but produced no artifact would otherwise upload
  # nothing and surface only as a confusing gh error later
  shopt -s nullglob
  artifacts=(out/${file_base}.* out/${file_base}-seed.*)
  shopt -u nullglob
  if ((${#artifacts[@]} == 0)); then
    echo "ERROR: no artifacts produced for $target" >&2
    exit 1
  fi
  # one-shot mode (hosted CI): nothing here has a rerun to be incremental for,
  # and the runner cannot hold a full release's build trees. The artifacts are
  # already in out/, so this env's build and library dirs are dead weight.
  if [[ ${WORKER_PRUNE:-0} == 1 ]]; then
    rm -rf ".pio/build/$target" ".pio/libdeps/$target"
  fi
  printf '%s\n' "${artifacts[@]}"
  exit 0
fi

# ------------------------------------------------------------- options ----
JOBS=4
UPLOAD=1
WARMUP=1
PRUNE=0
DRY_RUN=0
ALLOW_BUILD_FAILURES=0
RETRY_FAILED=0
BUILD_ATTEMPTS=3   # total tries for a target whose failure looks transient
TARGETS_INPUT=""
FILTER_ARG=""
BUILD_DIR_BASE="${MESH_RELEASE_BUILD_DIR:-$HOME/.cache/meshcore-release-build}"
RELEASE_ARG=""

while [[ $# -gt 0 ]]; do
  case $1 in
    -j|--jobs) JOBS=$2; shift 2;;
    --no-upload) UPLOAD=0; shift;;
    --no-warmup) WARMUP=0; shift;;
    --prune) PRUNE=1; shift;;
    --targets) TARGETS_INPUT=$2; shift 2;;
    --filter) FILTER_ARG=$2; shift 2;;
    --retry-failed) RETRY_FAILED=1; shift;;
    --build-dir) BUILD_DIR_BASE=$2; shift 2;;
    --allow-build-failures) ALLOW_BUILD_FAILURES=1; shift;;
    --dry-run) DRY_RUN=1; shift;;
    -h|--help) usage; exit 0;;
    -*) die "unknown option: $1 (see --help)";;
    *) RELEASE_ARG=$1; shift;;
  esac
done
[[ -n $RELEASE_ARG ]] || { usage; exit 1; }
if [[ $RETRY_FAILED == 1 && (-n $TARGETS_INPUT || -n $FILTER_ARG) ]]; then
  die "--retry-failed selects the previous run's failures; do not combine it with --targets/--filter"
fi
command -v gh >/dev/null || die "gh is required"
command -v git >/dev/null || die "git is required"
((BASH_VERSINFO[0] > 4 || (BASH_VERSINFO[0] == 4 && BASH_VERSINFO[1] >= 4))) \
  || die "bash 4.4+ is required (macOS ships 3.2; try 'brew install bash')"

SCRIPT_PATH=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/$(basename "${BASH_SOURCE[0]}")
REPO_ROOT=$(git -C "$(dirname "$SCRIPT_PATH")" rev-parse --show-toplevel)

# ------------------------------------------------------- release info ----
# accept a release URL or a bare tag; the release lives on the fork
if [[ $RELEASE_ARG == *"/releases/tag/"* ]]; then
  tag=${RELEASE_ARG##*/releases/tag/}
  tag=${tag%%/*}
  release_repo=$(sed -n 's#https://github.com/\([^/]\{1,\}\)/\([^/]\{1,\}\)/.*#\1/\2#p' <<<"$RELEASE_ARG")
else
  tag=$RELEASE_ARG
  release_repo=$(git -C "$REPO_ROOT" remote get-url fork 2>/dev/null | sed -n 's#.*github.com[/:]##p' | sed 's#\.git$##')
fi
[[ -n ${release_repo:-} ]] || die "cannot determine the release's repo — pass the release URL"

tag=$(gh release view "$tag" --repo "$release_repo" --json tagName --jq .tagName) \
  || die "cannot resolve release '$RELEASE_ARG' on $release_repo"
info "release tag: $tag"

# the commit the release names — firmware file names embed its short sha, so
# the local build must check out exactly that revision
release_sha=$(gh release view "$tag" --repo "$release_repo" --json targetCommitish --jq .targetCommitish)
if [[ -z $release_sha || ! $release_sha =~ ^[0-9a-f]{40}$ ]]; then
  release_sha=$(git -C "$REPO_ROOT" rev-parse "${tag}^{commit}")
fi

# fetch the tag from the release's repo, leaving the current checkout untouched
remote=origin
for r in $(git -C "$REPO_ROOT" remote); do
  if git -C "$REPO_ROOT" remote get-url "$r" 2>/dev/null | grep -q "github.com[/:]${release_repo%%/*}/"; then
    remote=$r; break
  fi
done
git -C "$REPO_ROOT" fetch --quiet "$remote" "refs/tags/$tag:refs/tags/$tag" --no-tags --force \
  || die "cannot fetch tag $tag from remote '$remote'"
git -C "$REPO_ROOT" cat-file -e "$release_sha^{commit}" \
  || die "commit $release_sha not present after fetching tag $tag"

# workflow's version job: displayVersion = tag minus the "v" prefix,
# firmwareVersion = the tag itself (no commit sha). The firmware builds the
# online-OTA asset name as <env>-v<version>.bin, so the script must pass the
# tag through unchanged or every dev-release asset is 404 to the node.
[[ $tag == v* ]] || die "tag '$tag' does not start with 'v', so it is not a release tag?"
firmware_version="$tag"
info "source: $release_sha"
info "FIRMWARE_VERSION: $firmware_version"

# --------------------------------------------------------- work tree ----
build_dir="$BUILD_DIR_BASE/$tag"

# persistent worktree at the release commit: reused when unchanged so
# .pio/build carries over (reruns of the same tag are incremental)
if [[ -e "$build_dir/.git" ]]; then
  current_sha=$(git -C "$build_dir" rev-parse HEAD 2>/dev/null || echo "")
  if [[ $current_sha != "$release_sha" ]]; then
    info "work dir holds $current_sha, wanted $release_sha — recreating"
    git -C "$REPO_ROOT" worktree remove --force "$build_dir"
  fi
fi
if [[ -e "$build_dir" && ! -e "$build_dir/.git" ]]; then
  # stale leftovers (e.g. an interrupted first run): a worktree cannot be
  # added into a non-empty directory
  git -C "$REPO_ROOT" worktree prune
  rm -rf "$build_dir"
fi
if [[ ! -e "$build_dir/.git" ]]; then
  git -C "$REPO_ROOT" worktree add --quiet --detach "$build_dir" "$release_sha"
fi

state_dir="$build_dir/.state"
# --retry-failed rebuilds the previous pass's failures, so read that list before
# the run state is reset below (the first pass has already written it)
retry_targets=()
if [[ $RETRY_FAILED == 1 ]]; then
  [[ -d $state_dir/failed ]] \
    || die "--retry-failed: no previous run state under $build_dir"
  mapfile -t retry_targets < <(cd "$state_dir/failed" && ls -1 | LC_ALL=C sort)
  ((${#retry_targets[@]} > 0)) \
    || die "--retry-failed: the previous run had no failed targets"
fi
# fresh run state every time (builds/upload markers must not leak between runs);
# the worktree itself is kept — that is where the .pio build cache lives. A
# dry run reads the previous state and must leave it intact for the real pass.
if [[ $DRY_RUN != 1 ]]; then
  rm -rf "$state_dir"
fi
mkdir -p "$state_dir"/{logs,files,done,uploaded,upfail,uploading,failed}
# out/ is never wiped between runs: uploads are driven by the explicit
# per-target file list, and keeping old artifacts means a failed rerun does
# not destroy the previous run's successful builds
mkdir -p "$build_dir/out"
resource_report

# -------------------------------------------------------- build tool ----
# dedicated venv: PlatformIO is isolated from system packages; the toolchains
# themselves always come from the PlatformIO home (~/.platformio), which is
# also what the CI cache restores
venv_dir="$BUILD_DIR_BASE/venv"
if [[ ! -x "$venv_dir/bin/pio" ]]; then
  info "creating venv with PlatformIO at $venv_dir"
  python3 -m venv "$venv_dir"
  "$venv_dir/bin/pip" install --quiet --upgrade pip
  "$venv_dir/bin/pip" install --quiet platformio
fi
run_tool() {
  (
    cd "$build_dir"
    export FIRMWARE_VERSION="$firmware_version" RELEASE_SHA="$release_sha" WORKER_DIR="$build_dir"
    export WORKER_PRUNE="$PRUNE"
    PATH="$venv_dir/bin:$PATH" bash "$SCRIPT_PATH" "$@"
  )
}
command -v python3 >/dev/null || die "python3 is required"

# ---------------------------------------------------------- targets ----
if ((${#retry_targets[@]} > 0)); then
  info "retrying ${#retry_targets[@]} target(s) that failed in the previous run"
  targets=("${retry_targets[@]}")
elif [[ -n $TARGETS_INPUT ]]; then
  mapfile -t targets < <(tr ' ,\n' '\n' <<<"$TARGETS_INPUT" | sed '/^$/d')
else
  info "listing repeater targets (observers included) in the release tree"
  mapfile -t targets < <(run_tool __list)
fi
if [[ -n $FILTER_ARG ]]; then
  mapfile -t targets < <(printf '%s\n' "${targets[@]}" | grep -E "$FILTER_ARG" || true)
fi
[[ ${#targets[@]} -gt 0 ]] || die "no targets selected"

if [[ $DRY_RUN == 1 ]]; then
  info "${#targets[@]} targets:"
  printf '%s\n' "${targets[@]}"
  exit 0
fi

# ------------------------------------------------------- build pool ----
# map targets to platform families, then warm each platform with one serial
# build: first-time toolchain downloads into the shared PlatformIO home are the
# one place concurrent workers can race. Warm-up builds are real builds — their
# artifacts upload like any other.
info "resolving platforms"
mapfile -t platform_lines < <(run_tool __platforms "${targets[@]}")
# The resolution must cover every target. A failed or partial resolution would
# otherwise build nothing (or a subset) and still report success — the exit
# status is the only thing a caller can trust, so it must not say "built"
# when a target was never built.
if [[ ${#platform_lines[@]} -ne ${#targets[@]} ]]; then
  die "platform resolution returned ${#platform_lines[@]} of ${#targets[@]} targets"
fi
declare -A target_platform=()
declare -A platform_seen=()
warmup=()
rest=()
for line in "${platform_lines[@]}"; do
  t=${line% *}; p=${line#* }
  target_platform[$t]=$p
  if [[ $WARMUP == 1 && -z ${platform_seen[$p]:-} ]]; then
    platform_seen[$p]=1
    warmup+=("$t")
  else
    rest+=("$t")
  fi
done

# only retry failures that can clear on their own: registry/network problems
# and host-resource exhaustion (four builds share the runner). A genuine compile
# or linker error will not match, and keeps failing on the first attempt.
transient_build_error() {  # transient_build_error <log>
  grep -qE \
    -e 'HTTPClientError' \
    -e 'GitClientError' \
    -e 'Could not (install|download|resolve host)' \
    -e '(Error|Failed) (downloading|to (install|download))' \
    -e 'Connection (reset|timed out)' \
    -e 'Read timed out' \
    -e 'SSL certificate problem' \
    -e 'unable to access' \
    -e 'The remote end hung up' \
    -e 'No space left on device' \
    -e 'out of memory' \
    -e 'virtual memory exhausted' \
    -e 'Cannot allocate memory' \
    -e 'internal compiler error' \
    -e 'ld terminated with signal' \
    -e 'Killed signal' \
    -e 'collect2: fatal error' \
    "$1"
}

run_one() {  # run_one <target> <platform> — build, record artifacts, queue upload
  local t=$1
  local log="$state_dir/logs/$t.log"
  local attempt=1
  # WORKER_PLATFORM: the caller passes the platform from the map computed once
  # up front; re-deriving it per worker would mean 155 extra pio config runs
  # write to a temp file and rename: the done marker must never be visible
  # while the file list is still empty
  while :; do
    if WORKER_PLATFORM=$2 run_tool __worker "$t" >"$state_dir/files/$t.tmp" 2>"$log"; then
      mv "$state_dir/files/$t.tmp" "$state_dir/files/$t"
      : >"$state_dir/done/$t"
      return
    fi
    if ((attempt >= BUILD_ATTEMPTS)) || ! transient_build_error "$log"; then
      : >"$state_dir/failed/$t"
      info "FAILED: $t (log: $log)"
      # the runner (and its per-target log) is gone with the job; keep the
      # reason in the job log for whoever triages the failure
      info "last 20 log lines from $t:"
      tail -n 20 "$log" 2>/dev/null | sed 's/^/  | /'
      # a failed target's tree is the bulk of a run's disk use; with --prune
      # only the in-flight targets' trees are kept
      if [[ $PRUNE == 1 ]]; then
        rm -rf "$build_dir/.pio/build/$t" "$build_dir/.pio/libdeps/$t"
      fi
      return
    fi
    attempt=$((attempt + 1))
    info "transient build error, retrying $t (attempt $attempt/$BUILD_ATTEMPTS)"
    # jitter: workers that hit the same registry limit must not retry in lockstep
    sleep $((attempt * 15 + RANDOM % 15))
  done
}

upload_one() {  # upload_one <target> — runs in the release's build dir
  local t=$1
  local log="$state_dir/logs/upload-$t.log"
  cd "$build_dir"
  # the file list is one path per line: read it into an array so a path with
  # spaces cannot split into two arguments
  local -a files=()
  mapfile -t files <"$state_dir/files/$t"
  for attempt in 1 2; do
    if gh release upload "$tag" --repo "$release_repo" --clobber ${files[@]+"${files[@]}"} >>"$log" 2>&1; then
      : >"$state_dir/uploaded/$t"
      return 0
    fi
    sleep 5
  done
  : >"$state_dir/upfail/$t"
  info "UPLOAD FAILED: $t (log: $log)"
}

UPLOAD_JOBS=3
# the uploader is itself a background job of this shell: without compensating,
# its slot would silently reduce build parallelism by one
slot_cap=$JOBS
[[ $UPLOAD == 1 ]] && slot_cap=$((JOBS + 1))
builds_done_file="$state_dir/builds_done"

uploader() {  # poll done markers, keep UPLOAD_JOBS uploads in flight
  while :; do
    for f in "$state_dir/done"/*; do
      [[ -f $f ]] || continue
      t=$(basename "$f")
      [[ -e "$state_dir/uploaded/$t" || -e "$state_dir/upfail/$t" || -e "$state_dir/uploading/$t" ]] && continue
      while [[ $(jobs -rp | wc -l) -ge $UPLOAD_JOBS ]]; do wait -n || true; done
      # in-flight marker: the next poll must not spawn a second upload of
      # the same target while this one is still running
      : >"$state_dir/uploading/$t"
      upload_one "$t" &
    done
    if [[ -f $builds_done_file ]]; then
      n_done=$(ls "$state_dir/done" 2>/dev/null | wc -l)
      n_fin=$(( $(ls "$state_dir/uploaded" 2>/dev/null | wc -l) + $(ls "$state_dir/upfail" 2>/dev/null | wc -l) ))
      if [[ $n_done -eq $n_fin && $(jobs -rp | wc -l) -eq 0 ]]; then return; fi
    fi
    sleep 2
  done
}

if [[ $UPLOAD == 1 ]]; then
  info "uploading to release $tag as targets complete"
  uploader &
  uploader_pid=$!
else
  uploader_pid=""
fi

total=${#targets[@]}
queue=("${warmup[@]}" "${rest[@]}")
n_warmup=${#warmup[@]}
build_pids=()
start=$SECONDS
for idx in "${!queue[@]}"; do
  t=${queue[$idx]}
  if [[ $WARMUP == 1 && $idx -lt $n_warmup ]]; then
    info "[$((idx + 1))/$total] warm-up (serial): $t (${target_platform[$t]})"
    run_one "$t" "${target_platform[$t]}"
  else
    while [[ $(jobs -rp | wc -l) -ge $slot_cap ]]; do wait -n || true; done
    run_one "$t" "${target_platform[$t]}" &
    build_pids+=("$!")
    info "[$((idx + 1))/$total] started: $t (${target_platform[$t]})"
  fi
done
# wait for the build jobs only — never bare `wait`, which would also wait for
# the uploader, whose exit condition (builds_done_file) is written just below
((${#build_pids[@]})) && wait "${build_pids[@]}" || true
: >"$builds_done_file"
[[ -n $uploader_pid ]] && wait "$uploader_pid" || true

# ---------------------------------------------------------- summary ----
n_ok=$(ls "$state_dir/done" | wc -l)
n_up=$(ls "$state_dir/uploaded" 2>/dev/null | wc -l)
n_upfail=$(ls "$state_dir/upfail" 2>/dev/null | wc -l)
n_fail=$(ls "$state_dir/failed" 2>/dev/null | wc -l)
mins=$(( (SECONDS - start) / 60 ))
info "built $n_ok/$total in ${mins}m; artifacts: $build_dir/out"
resource_report
if [[ $UPLOAD == 1 ]]; then
  # One shared installer for every nRF52 OTA target, uploaded once.
  gh release upload "$tag" --repo "$release_repo" --clobber \
    "$build_dir/scripts/nrf52_seed_install.py" \
    >>"$state_dir/logs/installer-upload.log" 2>&1 \
    || info "installer upload failed (see $state_dir/logs/installer-upload.log)"
  info "uploaded $n_up to $tag ($n_upfail upload failures)"
  n_assets=$(gh release view "$tag" --repo "$release_repo" --json assets --jq '.assets | length')
  info "release now has $n_assets assets"
fi
if [[ $n_fail -gt 0 ]]; then
  info "build failures:"
  ls "$state_dir/failed" | sed 's/^/  /'
fi
if [[ $((n_ok + n_fail)) -ne $total ]]; then
  # a target that is neither done nor failed never completed: the run must not
  # report success over it
  info "built $n_ok of $total targets — the rest never completed"
  exit 1
fi
if [[ $UPLOAD == 1 && $n_upfail -gt 0 ]]; then
  info "upload failures:"
  ls "$state_dir/upfail" | sed 's/^/  /'
  exit 1
fi
if [[ $n_fail -gt 0 ]]; then
  # the failures are listed above; the caller decides whether they are fatal.
  # The release workflow tolerates them: a release ships the targets that
  # built, and a rerun with --filter rebuilds the rest.
  [[ $ALLOW_BUILD_FAILURES == 1 ]] || exit 1
else
  info "all targets built"
fi
