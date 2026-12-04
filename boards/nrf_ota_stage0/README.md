# nRF52 OTA Stage0

Stage0 is the 4 KB loader at the SoftDevice end. The Adafruit bootloader jumps
to it on every reset, and it jumps to the app entry after handling any swap or
copy job from the status journal in `NrfOtaLayout.h`.

* Dual slot builds (boards without QSPI flash) swap Slot A and Slot B page by
  page with two RAM buffers and journal every 8 pages.
* QSPI builds back up the running internal image to the QSPI backup area at
  1 MB, copy the staged QSPI image inward, and jump to the app. QSPI access
  is minimal SPI mode bit bang, slow but small, with no nrfx dependency.
* A fresh image gets 3 trial boots without a confirm record before Stage0
  restores the backup or swaps back.

Build the seed by hand (releases ship the merged file, so this is for
development): one build per SoftDevice version, and for QSPI builds pass
the board QSPI pins from `variants/<board>/variant.h`:

```
make -C boards/nrf_ota_stage0 SD=v6 TRACK=dual
make -C boards/nrf_ota_stage0 SD=v7 TRACK=qspi QSPI_SCK=21 QSPI_CS=22 QSPI_IO0=23 QSPI_IO1=24
```

Releases ship one `<Board>_repeater_ota-v<version>-merged.uf2` per board:
Stage0 at the SoftDevice end plus the seed app at `0x29000` (dual) or
one page after Stage0 (QSPI). Install it once over USB (UF2 drag and
drop) or BLE DFU. Later LoRa OTA needs no further Stage0 install. The
app never writes Stage0.

This code has not been bench validated on hardware yet. The swap and copy
paths need power loss injection before remote deployment.
