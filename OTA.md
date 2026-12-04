# LoRa OTA: User Guide

Over-the-air updates are driven by the
**[MeshCoreRepeaterManager](https://github.com/jhuebert/MeshCoreRepeaterManager)** app. The firmware
side only receives, verifies and applies an update. There is no need to
assemble OTA operations by hand. The app's own
[user guide](https://github.com/jhuebert/MeshCoreRepeaterManager#readme) covers the steps
in detail; this page is a short overview for repeater operators.

---

## Action required: ESP32 repeater partition change

The first release with the larger OTA staging headroom moves the 28 ESP32
repeater targets still using the 4 MB `default.csv` partition table. App slots
grow from 1280 KiB in both cases:

| Board group | Table | App slots | SPIFFS |
|---|---|---|---|
| 4 MB boards (20 targets) | `min_spiffs.csv` | 1920 KiB | 128 KiB at `0x3D0000` |
| 16 MB boards (8 targets) | `default_16MB.csv` | 6400 KiB | 3456 KiB at `0xC90000` |

Both move SPIFFS away from `0x290000`, so this change **cannot be delivered over
OTA**: upgrading needs a **full erase and a flash of the merged image**, and
existing identity and settings are lost unless you back them up first. Normal
repeater config uses only around 10 KiB, so day-to-day behaviour is unchanged;
the `/packet_log` regression from the smaller filesystem applies only to debug
builds with `MESH_PACKET_LOGGING` enabled on the 4 MB boards.

### Affected targets

4 MB boards (`min_spiffs.csv`):

```text
Generic_E22_sx1262_repeater
Generic_E22_sx1262_repeater_bridge_espnow
Generic_E22_sx1268_repeater
Generic_E22_sx1268_repeater_bridge_espnow

LilyGo_T3S3_sx1262_repeater
LilyGo_T3S3_sx1262_repeater_bridge_espnow
LilyGo_T3S3_sx1276_repeater
LilyGo_T3S3_sx1276_repeater_bridge_espnow

Tenstar_C3_sx1262_repeater
Tenstar_C3_sx1268_repeater

ThinkNode_M2_Repeater
ThinkNode_M2_Repeater_bridge_espnow
ThinkNode_M5_Repeater
ThinkNode_M5_Repeater_bridge_espnow

Ebyte_EoRa-S3_Repeater
Xiao_C3_repeater

nibble_zero_connect_repeater_
nibble_zero_connect_repeater_bridge_espnow_
nibble_screen_connect_repeater_
nibble_screen_connect_repeater_bridge_espnow_
```

16 MB boards (`default_16MB.csv`):

```text
LilyGo_TBeam_1W_repeater
LilyGo_TBeam_1W_repeater_bridge_espnow

Station_G2_repeater
Station_G2_repeater_bridge_espnow
Station_G2_logging_repeater
Station_G2_logging_repeater_bridge_espnow

Station_G3_ESP32_repeater
Station_G3_ESP32_logging_repeater
```

The other roles for these boards (companion radio, room server, KISS modem,
terminal chat) share the base layout and need the same reflash. Observer builds
have their own partition settings (the T-Beam 1W observer moved with its board
so repeater and observer stay aligned), and all other boards are unaffected.

### Upgrading an affected board

1. Back up the private key with `get prv.key` over the serial CLI, and record
   your settings, channels, filter rules and fleet tags (there is no config
   export yet).
2. Fully erase the board and flash the **merged** image for this release, not
   an app-only update.
3. Restore the key with `set prv.key <hex>` and re-enter the prefs, channels,
   rules and tags.
4. Confirm the node keeps its identity and reconnects to the mesh, then check
   `ota status` and run one stage → apply cycle.

If the node comes back with a different identity, the key was not restored:
reflash with the backed-up `prv.key` before letting it rejoin the mesh.

## What you need

- A repeater running an OTA-enabled build of this fork. ESP32 boards use a
  dual app partition. nRF52 boards use one of two backends: external QSPI
  staging on boards with external flash, or a stripped dual slot on boards
  without it. The per-board `*_repeater_ota` build and its `-merged.uf2`
  seed file ship with releases. Other boards report the feature as
  unsupported.
- A stock MeshCore companion the app can reach: Bluetooth on Android, macOS
  or Linux, or over the network (TCP) on any platform. The companion does not
  need custom firmware.
- Admin access to the repeater. A blank password is enough when the companion
  is already approved as an administrator.
- The app: **[MeshCoreRepeaterManager releases](https://github.com/jhuebert/MeshCoreRepeaterManager/releases)**.

## Updating a repeater

1. Connect the app to the companion, pick the repeater and sign in.
2. Choose a firmware version. The app picks the image for the repeater's board
   and downloads it; you can also import your own `.bin`.
3. Choose where the transfer runs: the live mesh, a temporary private preset,
   or the repeater's second preset. The app restores the radios afterwards.
4. Review the plan, start the transfer, then confirm the update once the node
   reports that the image is staged and verified.

The app sends only what changed when it can match the running image, and it
confirms success by reading back the new image's hash after the reboot. A lost
reply is treated as unknown, not as success.

## If something goes wrong

Nothing boots until you confirm. If the new image cannot start its radio on
first boot, the repeater flips back to the previous firmware by itself. These
CLI commands are available for diagnostics and recovery:

```text
ota status      # session state and progress
ota abort       # discard a staged session
ota rollback    # flip back manually
```

The app remains the normal way to run an update.

## nRF52 repeaters

nRF52 repeaters split by storage. Boards with external QSPI flash (25 of 40
variants, including the SenseCAP P1) keep the full feature set with a single
internal app slot: the app stages the new image in QSPI and Stage0 copies it
inward at the next boot. Boards without QSPI flash (13 variants plus two SPI
flash boards that use the dual track) use a stripped dual slot: `-Oz`, no
display, no GPS and no BSEC IAQ, so the image fits the 96 page cap. GPS clock
setting is replaced by mesh clock sync, and raw BME680 telemetry stays
available without BSEC. The phone side and the `ota` CLI are identical on
both tracks, and the wire format does not change.

nRF52 OTA needs a one time seed per board: download the board's
`<Board>_repeater_ota-v<version>-merged.uf2` from the release and drag it
onto the bootloader drive once. That file contains Stage0 at the
SoftDevice end plus the seed firmware, so no build is needed. After the
seed, update by LoRa and never touch Stage0 again.

If the board already runs an experimental single-page-journal build, clear
the journal pages listed in `examples/simple_repeater/NrfOtaLayout.h` with a
debug probe and install the matching Stage0 and app together. A normal seed
file does not clear the journal. The two-page journal uses an extra 4 KB of
internal flash on QSPI boards. Do not use a LoRa update to switch journal
layouts on a board with the earlier Stage0.

The one-drag seed requires a bootloader that accepts the new UF2 image. Some
Adafruit bootloader builds retain an application CRC across UF2 writes. If that
CRC still describes the old image, the bootloader can return to DFU before
Stage0 runs. Repeating the drag cannot clear that condition. A serial DFU seed
package for the same board, containing both Stage0 and the app, uses the
bootloader's application update path to refresh its settings.

## For implementers

The node-side contract is in
[`examples/simple_repeater/OtaUpdate.h`](./examples/simple_repeater/OtaUpdate.h).
It is documented for maintaining clients, not as a procedure to follow by
hand.
