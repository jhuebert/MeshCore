- **Battery gate trims radio power while suspended.** When the battery gate
  suspends forwarding, radio2 is held off without changing its saved preset,
  policy or enabled flag, and `radio2 status` reports `off; battery`. If
  `radio.rxps` is off, the repeater temporarily applies the balanced RXPS
  preset (level 6, 16-symbol profile) once radio2 is back on primary; the
  stored setting stays off. On resume the stored RXPS config is restored before
  radio2 is released, and an explicit `set radio.rxps …` command while
  suspended takes over the stored setting. A failed RXPS restore is retried
  before release. See [BATTERY.md](./BATTERY.md#radio-power-while-suspended).
- **The filter switch now gates manual rules only, plus `filter enable all`.**
  `filter off` skips every rule at once while each rule keeps its own enabled
  flag, so `filter on` restores the previous mix. The spam scorer, dead-pair
  backoff and advert limiter no longer follow the switch; each keeps its own
  setting (`filter spam`, `filter deadpair`, `filter ratelimit advert`). A
  node saved with rules off and any of those configured on will have them
  active after this change. `filter enable all` turns every rule on and the
  rules switch on. See [FILTER.md](./FILTER.md).
- **FEM LNA bypass while RXPS sleeps.** On Heltec V4/V4.3, V4 R8 and Tracker
  V2 boards, the repeater gates the FEM LNA through the ESP32-S3 ULP
  co-processor during light sleep so the amplifier stops drawing current while
  the radio's RXPS window sleeps (default on; `set radio.fem.rxps off`
  disables it). It activates only when `powersaving on` and `radio.rxps` is
  armed with a controllable, enabled LNA; `get radio.fem.rxps` reports the
  state and gated-sleep count. Adapted from EasySkyMesh (D.Roberts, PR #38);
  the Heltec T096 is not wired. See [POWER.md](./POWER.md).
- **Behaviour-based group-text spam scorer (`filter spam`).** A compact
  SpamGuard-lite scorer watches decrypted Public and #hashtag traffic for
  rotating sender names, repeated lines and campaigns, fast resends, hub
  new-name surges and sender rate floods. It can count flags in `shadow` mode
  or drop in `drop` mode, is off by default, runs after manual rules while
  they are on so an explicit `action=forward` wins over it, and keeps learned
  state in a 4,048 B lazily allocated heap object (mode and threshold persist
  in `/fork_cfg`).
  A 6-hour or 128-name warm-up starts at boot (or when enabled) and never
  drops while warming. Inspired by Dale Ruane's repeater SpamScorer work
  (PR #41 and PR #54) and Flackrat's openHop SpamGuard, reimplemented
  clean-room. See [SPAM.md](./SPAM.md).
- **Filter rules can be inserted at a position and overwritten in place.**
  `filter insert <idx> <cond>=<val> ...` adds a rule at index `<idx>`, shifting
  later rules up with their counters and rate state. `filter replace <idx>
  <cond>=<val> ...` overwrites an existing rule at the same index with a fresh
  enabled rule and works even when the store is full. A refused insert or
  replace leaves the rule list and channel store untouched. See
  [FILTER.md](./FILTER.md).
- **Filter rules can match source hash and received signal level.** `src=`
  matches up to 4 source-hash bytes (2 hex digits each) on `req`, `response`,
  `msg` and `path` packets; other packet types (including `anonreq`, whose
  second payload byte is an ephemeral key) do not match it. `rssi=` is a plain
  signed whole-dBm interval (`rssi=-80`, `rssi=[*,-100]`) using the same
  bracket syntax as `snr=` without the quarter-dB steps. The radio reading is
  rounded to whole dBm and captured per packet at receive time, so delayed
  flood processing still sees the signal level of the packet that arrived.
  Both fields persist in `/fork_cfg` with the rest of the rule. See
  [FILTER.md](./FILTER.md).
- **Dead-pair backoff for flood requests (`filter deadpair`).** A pair of
  requester and target whose flood `REQ` or `ANON_REQ` requests never get a
  reply is marked dead after 8 unanswered requests spanning at least 2 hours;
  the repeater then forwards only one probe per 60 minutes until a reply
  revives the pair. Off by default; `filter deadpair on|off`, `status` and
  `clear`. The learned table and counters are RAM-only and rebuilt after a
  reboot, and only the on/off flag is saved in the filter config. Refusals
  contribute to the filter's airtime-saved counters. Adapted
  from ZephCore's dead-pair filter (liquidraver/ZephCore, ADR 0018,
  `zephcore/helpers/FwdFilter.*`, MIT). See [DEADPAIR.md](./DEADPAIR.md).
- **Mesh clock sync gains trusted-key mode.** Pin up to 3 GPS or NTP-backed
  nodes by public key (`clock mesh trusted add`, `clock mesh mode
  trusted|auto`) and take time from their adverts as truth, like selecting an
  NTP server. `auto` uses trusted time while heard and falls back to the mesh
  median after a timeout in hours (default 72, `clock mesh timeout`), with
  `clock mesh stats` showing the last mesh batch. The status `slots=` field
  now reads quorum over capacity (`22/33`), a deliberate breaking change for
  anyone parsing the old order. See [MESHCLOCK.md](./MESHCLOCK.md).
- **One unified fork config file.** Filter rules and channels, battery thresholds, fleet channel/tags, bot config, mesh clock knobs, radio2 settings, ham settings and MQTT observer settings now persist together in `/fork_cfg` as individually identified fields, instead of eight per-feature files. Existing per-feature files are migrated automatically on first boot and then removed. Adding a field later needs no file migration: unknown fields are skipped by length, so newer files still load on older unified firmware. Power settings (`cpu.freq`, `radio.rxps`) remain in `/prefs.json` for now.
- **BLE OTA ops for nRF52 repeater_ota builds.** `start ota` serves the LoRa
  OTA op stream over a BLE GATT service instead of the seed-incompatible DFU
  service, so the app can run the same verified staging, apply and rollback
  pipeline without LoRa airtime. Plain non-OTA repeaters keep DFU. Stops on
  abort, apply or a 120 s idle timeout; armed only by the admin `start ota`
  command. See [BLE_OTA.md](./BLE_OTA.md).
- **ESP32 BLE OTA ops and read-only ops queries.** ESP32 repeater and observer
  builds serve the BLE GATT ops service with NimBLE-Arduino after
  `start ota ble`, leaving WiFi, MQTT and the update page untouched; TLora V2.1
  opts out with `DISABLE_BLE_OTA_OPS=1` to fit `min_spiffs`, and the Tbeam
  SX1262 and SX1276 observer builds opt out because NimBLE plus the MQTT
  observer stack overflows classic ESP32 static DRAM (they keep WiFi OTA and
  observer downloads). BLE command 3 and
  WiFi `POST /ota/query` add read-only `OP_INFO`, `OP_STATUS`, `OP_PING`,
  `OP_BLOCK_HASH`, `OP_BLOCK_FIND` and `OP_STAGED_HASH` queries under the new
  `OTA_FEAT_OPS_QUERY` (`0x800`) bit so the app can read block hashes before
  planning a delta. See [BLE_OTA.md](./BLE_OTA.md) and [OTA.md](./OTA.md).
- **WiFi OTA ops for ESP32 fork builds.** `start ota` keeps serving the
  ElegantOTA update page and also starts a small HTTP server on port 8080
  that feeds LoRa OTA ops to the same engine. The app prefers that verified
  pipeline over WiFi when the firmware advertises `OTA_FEAT_WIFI_OTA`, with
  windowed resume and the usual Commit step, and falls back to the update
  page otherwise. See [OTA.md](./OTA.md).
- **Fleet replies follow the scope the request arrived on.** An `!ack` reply,
  including one from an `!at` job, now floods on the same region scope as the
  message that asked for it instead of always using the default region. An
  unscoped request is mirrored unscoped (unless the node refuses unscoped flood
  on its wildcard Region); a direct or unresolved request still falls back to
  the default scope. The byte-identical retry reuses the captured scope. Battery
  alerts and adverts are unchanged. See [FLEET.md](./FLEET.md).
- **nRF52 OTA has a one-command seed installer.** Releases ship a
  `-seed.zip` serial DFU seed. `scripts/nrf52_seed_install.py` enters serial
  DFU with the 1200-baud touch, writes Stage0 plus the app, and needs no BOOT
  button. Later updates are LoRa only. See [OTA.md](./OTA.md).
- **DEFLATE on QSPI nRF52 OTA.** QSPI repeater builds now inflate DEFLATE
  like the dual-slot builds (4 KiB window, negotiated by the `0x04` codec
  bit), and also advertise 124-byte LZ chunks and delta streaming. Older
  apps keep sending raw literals. No wire-format change.
- **Radio2 shares time symmetrically and learns its retune time.** The active/idle visit modes are gone: both presets now get equal clamped visits at the shortest safe length, so modeled packet loss is even on both and the scan cycle stays short instead of the secondary starving whenever the primary was busy. Each node measures its actual retunes and adapts its switch estimate in RAM (3 ms cold start, relearned every boot); if a radio is slower than the configured pair wants, `radio2 timing` reports `lossy` and visits stay at the pair ceiling instead of the secondary stopping. The `mode=` field is removed from `radio2 status` and `radio2 timing`. Existing `/radio2_cfg` files load unchanged, and radio2 off is untouched. See [RADIO2.md](./RADIO2.md).
- **Radio2 deferred apply is bounded.** `radio2 off` used to wait for the outbound queue to drain before retuning to the primary preset. A reply the companion never acknowledged could keep that queue busy forever, leaving the node stuck on the secondary preset and unresponsive until a power cycle. The change now applies about ten seconds after the command even if a packet is still queued. See [RADIO2.md](./RADIO2.md).
- **Radio2 status line is shorter.** The scanning status reply no longer carries `lossy`, `split`, `nf`, `sw`, `bdrop`, `drop` or `abrt`. Counters grow digits with uptime, and on a long-uptime node the line could reach the reply cap and lose the `preset=` field at the end, which MeshCoreRepeaterManager parses from status. `split` remains in `radio2 timing` and the noise floor in the stats summary. See [RADIO2.md](./RADIO2.md).
- **Online OTA follows redirects and tolerates long headers.** GitHub release downloads redirect to `objects.githubusercontent.com` and send a large `Content-Security-Policy` header. The fetch now follows the redirect and no longer overflows its line buffer on a long header.
- **Release artifacts keep the `v` prefix.** The local release build and `build.sh` now produce `<env>-v<version>.<ext>` names that match the firmware's download URL. Existing dev.12 and dev.13 assets were renamed in place so published URLs work again.
- **RXPS catch-up from EasySkyMesh.** The noise-floor estimate now skips the
  first 20 ms after every continuous-RX start, so an unsettled RSSI reading
  cannot drag it to the clamp. On SX1262, a preamble with no packet behind it
  now ends the receive window quickly instead of holding full receive current
  until the post-preamble timer expires, and levels 1-9 round the RX window
  down instead of up. Level 10 and raw periods are unchanged, and the off path
  is untouched.
- **Online OTA for repeater observer builds.** `ota fetch ver <version>`,
  `ota fetch sha <digest>` and `ota fetch start` download a release over HTTPS,
  stage it with the existing SHA-256 gate, and `ota apply` reboots into it with
  the usual boot health check and rollback. No manifest, GitHub API call or
  companion app change is needed. See [ONLINE_OTA.md](./ONLINE_OTA.md).
- The observer only brings up WiFi at `ota fetch start`. Setting the version or
  digest touches no network, the observer's clock and heap gate are reused, the
  station is released when the job ends, and a suspended battery gate refuses or
  aborts a download. A 15-second no-progress timeout stops a stalled server from
  holding the node awake.
- `ota abort` now cancels an in-flight online fetch as well as the LoRa session,
  clears the stored version and digest, and releases the station. A failed fetch
  is terminal for powersaving and reports a real error code, not `err=0`.
- **Release naming changed.** Tags are now `v<version>` instead of
  `filter-v<version>`, release titles say `Firmware <version>`, release app
  assets are `<env>-v<version>.bin`, and the firmware version string is the
  same sha-free `v<version>`. Existing tags, titles and assets were renamed in
  place, so older asset URLs no longer work. Old tag refs remain as aliases and
  branch names are unchanged.
- `OP_INFO` reports one appended feature bit (`0x40`) for online fetch. No OTA
  op codes, report layouts or frozen CLI replies changed.
- The release build and local `build.sh` now produce matching sha-free version
  strings and asset names. `scripts/rename-ota-tags.py`,
  `scripts/rename-ota-assets.py` and `scripts/rename-ota-release-titles.py`
  performed the one-time migration with dry-run reports.
- **Advert rate limiter rebuilt as a time-bucketed Bloom filter.** It keeps the
  same ~4 KiB of RAM, remembers admitted origins without early eviction, and
  hashes the full 32-byte public key. With origins spread across the window,
  the estimated false-positive rate is roughly 1 in 500 at 1,600 origins.
  Windows are never shorter than configured (48 h means 48 h 04 m to
  54 h 56 m). `cache N` reports live admissions even after an idle period and
  is no longer capped at 512, so the `cache` field in the status and
  `filter ratelimit` replies drops the old `/512` suffix. Changing the
  rate-limit window clears the advert history.
- **Docs:** new `ONLINE_OTA.md`, a README paragraph that describes the fork as
  more than a packet filter, fleet recipes and updated user guides.
- **Battery gate:** suspending and resuming now each require three consecutive
  qualifying readings, about 60 seconds from the first qualifying reading to
  confirmation. Suspend latency rises from about 30 seconds to 60 seconds;
  resume goes from one reading to three.
- **RXPS no longer probes a sleeping radio to estimate airtime.** A failed
  RadioLib modem query could leave the duty-cycled receiver silent and stall
  queued transmissions. SX1262 and LR1110 now calculate airtime from the
  configured LoRa settings while RXPS is armed.
