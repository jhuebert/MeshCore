# nRF52 OTA Stage0

Stage0 is the 4 KB loader at the SoftDevice end. The Adafruit bootloader jumps
to it on every reset, and it jumps to the app entry after handling any swap or
copy job from the status journal in `NrfOtaLayout.h`.

* Dual slot builds swap Slot A and Slot B using one RAM buffer and one spare
  flash page, recording all three durable steps of each page swap.
* QSPI builds back up the running internal image to the QSPI backup area at
  1 MB, copy the staged QSPI image inward, and jump to the app. QSPI access
  is minimal SPI mode bit bang, slow but small, with no nrfx dependency.
* A fresh image gets 3 trial boots without a confirm record before Stage0
  restores the backup or swaps back.
* A 60 s hardware watchdog guards a copy job and the trial boots that follow
  it: it starts before the copy, is fed through the page loop, and stays
  running across the jump, so a hung copy or a hung new image resets the node
  and the trial counter advances. A boot with no OTA job or trial has none.
* Both tracks alternate between two journal pages. Rollover writes a complete
  next record to the other page while retaining the latest valid record.
  QSPI builds reserve `0xEB000` for the second page, reducing capacity by 4 KB.
  Install the matching Stage0 and app together when switching from an older
  experimental single-page build.

Build the seed by hand (releases ship the merged file, so this is for
development): one build per SoftDevice version, and for QSPI builds pass
the physical QSPI GPIO numbers. Resolve the board's `PIN_QSPI_*` indices in
`variant.h` through `g_ADigitalPinMap` before passing them to Stage0:

```
make -C boards/nrf_ota_stage0 SD=v6 TRACK=dual
make -C boards/nrf_ota_stage0 SD=v7 TRACK=qspi QSPI_SCK=21 QSPI_CS=22 QSPI_IO0=23 QSPI_IO1=24
```

Releases ship a `<Board>_repeater_ota-v<version>-seed.zip` serial DFU seed and
the `.bin` OTA image. The seed contains Stage0
at the SoftDevice end plus the app at `0x29000` (dual) or one page after
Stage0 (QSPI). Install it once over USB serial DFU with
`scripts/nrf52_seed_install.py`. Later LoRa OTA needs no further Stage0
install. The app never writes Stage0.

If a UF2 drag returns to DFU before Stage0 runs, the bootloader settings page
still describes the previous image. A UF2 write does not refresh that page.
Flash the same seed over serial DFU instead, which does.

## Bench recovery

The app supports a 1200-baud USB touch, so serial DFU needs no BOOT button.
Open the app CDC port at 1200 baud, toggle DTR, and close it. The node
re-enumerates in serial-only DFU. Then flash a seed:

```sh
adafruit-nrfutil dfu serial -p /dev/ttyACM0 -b 115200 --singlebank -pkg <Board>_repeater_ota-v<version>-seed.zip
```

Bench status: the dual-slot path is validated on the T1000-E for a full LoRa
image apply and rollback. The QSPI path is not hardware-tested. Power-loss
injection is covered by native tests only.
