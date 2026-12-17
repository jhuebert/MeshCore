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
  without it. nRF52 boards must install the one-time USB seed below before
  the app can update them. The per-board `*_repeater_ota` build, its
  `-seed.zip` seed, and the `.bin` OTA image ship with releases. Other boards
  report the feature as unsupported.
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

On ESP32 fork builds, `start ota` also starts a WiFi ops server on port 8080
alongside the ElegantOTA page on port 80. The app prefers that server when
the firmware advertises `OTA_FEAT_WIFI_OTA`: it mirrors `ota stage` and
`ota apply` as HTTP endpoints and feeds the same op frames in windows, so a
nearby phone runs the verified pipeline without LoRa airtime. The stock page
stays as a fallback, and a node without the feature bit behaves as before.
Newer firmware also answers raw read-only queries on `POST /ota/query`
(`OTA_FEAT_OPS_QUERY`): the app reads the running image's block hashes and
sends only changed blocks plus compressed literals, still through the same
verified staging session. Older firmware ignores the new endpoint and keeps
the full-image window stream.

On nRF52 `*_repeater_ota` builds, `start ota` starts a BLE GATT service that
serves the same op stream over BLE instead of the old DFU service (which cannot
update a seed-installed Stage0 image). ESP32 repeater and observer builds use
the same GATT service with `start ota ble`; that command leaves WiFi, MQTT and
the update page untouched, so observers keep reporting while BLE and WiFi
share the radio. The app sees `OTA_FEAT_BLE_OTA` and can run the verified
staging, apply and rollback pipeline from a nearby phone. Plain non-OTA nRF52
repeaters keep DFU. See [BLE_OTA.md](./BLE_OTA.md) for the GATT service and
query framing.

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

nRF52 repeaters split by storage. Boards with external QSPI flash (the QSPI
targets in `ota_targets.ini`, including the SenseCAP P1) keep the full feature
set with a single internal app slot: the app stages the new image in QSPI and
Stage0 copies it inward at the next boot. Boards without QSPI flash use a
stripped dual slot: `-Oz`, no display, no GPS and no BSEC IAQ, so the image
fits the 96 page cap. GPS clock
setting is replaced by mesh clock sync, and raw BME680 telemetry stays
available without BSEC. The phone side and the `ota` CLI are identical on
both tracks, and the wire format does not change. Both tracks inflate
raw DEFLATE (4 KiB window on nRF52) and accept 124-byte LZ chunks; the
app negotiates each capability from the `OP_INFO` report.

### Installing the seed (USB, one time)

nRF52 OTA needs a one-time seed per board. The seed contains Stage0 at the
SoftDevice end plus the firmware. It is a different file from the LoRa OTA
image:

| File | Role |
|---|---|
| `<Board>_repeater_ota-v<version>-seed.zip` | One-time USB seed. Give this to the installer. |
| `nrf52_seed_install.py` | Installer. Run this on your computer. |
| `<Board>_repeater_ota-v<version>.bin` | LoRa OTA image. Leave it alone here; the app downloads it later. |

You need:

- the `-seed.zip` and `nrf52_seed_install.py` from the release page, in the
  same folder;
- a USB data cable, not a charge-only cable;
- Python 3 on the computer;
- internet access on the first run, so the installer can set up its DFU tools.

The commands below use the T1000-E file name as an example. Use your board's
`-seed.zip` name instead.

#### Windows

1. Download the `-seed.zip` and the installer into `Downloads`.
2. Open PowerShell in `Downloads` (Shift + right-click the folder, then
   "Open PowerShell window here").
3. Connect the repeater by USB.
4. Run:

```powershell
py -3 .\nrf52_seed_install.py .\t1000e_repeater_ota-v1.19.0-seed.zip
```

If `py` is not found, use `python` in place of `py -3`.

#### macOS and Linux

1. Download the `-seed.zip` and the installer into `Downloads`.
2. Open a terminal and change to that folder.
3. Connect the repeater by USB.
4. Run:

```sh
cd ~/Downloads
python3 nrf52_seed_install.py t1000e_repeater_ota-v1.19.0-seed.zip
```

On Linux, your user must be allowed to open the serial port. The group that
owns the port differs by distribution: `dialout` on Debian, Ubuntu and Fedora,
`uucp` on Arch. Check it with `ls -l /dev/ttyACM0`, then run
`sudo usermod -aG <group> $USER` and log out and back in. Debian and Ubuntu
also need `sudo apt install python3-venv`.

#### What success looks like

The installer prints its progress, then:

```text
Node is running:
ver
  -> v1.19.0 (Build: ...)
```

The node is now seeded. Unplug USB. Use MeshCoreRepeaterManager over LoRa for
all later updates; do not repeat this step.

#### If it does not work

- **No USB port found.** Use a data cable. If the board is in BOOT mode, the
  port should still appear. If several ports exist, pass `--port` with the
  repeater's port.
- **Cannot enter DFU.** Put the board in BOOT mode (hold the button while
  plugging in, or use the board's documented BOOT sequence), then run the same
  command again.
- **Python is missing or too old.** Install Python 3.8 or newer.
- **Never drag the seed zip onto the drive.** It is not a UF2. A UF2 drag does
  not update the bootloader settings page, so it can return to DFU instead of
  starting the seed.
- **Never flash the `.bin` by hand.** It is the LoRa OTA image, not the USB
  seed.

The installer uses serial DFU, which updates the bootloader settings page. A
UF2 drag is not the supported first-install path.

If the board already runs an experimental single-page-journal build, clear
the journal pages listed in `examples/simple_repeater/NrfOtaLayout.h` with a
debug probe and install the matching Stage0 and app together. A normal seed
file does not clear the journal. The two-page journal uses an extra 4 KB of
internal flash on QSPI boards. Do not use a LoRa update to switch journal
layouts on a board with the earlier Stage0.

## For implementers

The node-side contract is in
[`examples/simple_repeater/OtaUpdate.h`](./examples/simple_repeater/OtaUpdate.h).
It is documented for maintaining clients, not as a procedure to follow by
hand.
