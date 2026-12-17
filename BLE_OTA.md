# BLE OTA ops (nRF52 repeater_ota builds)

BLE OTA ops serves the same LoRa OTA op stream directly over a BLE GATT
connection on nRF52 `*_repeater_ota` builds. The phone connects to the
repeater, sends the same stage and op frames it would send over LoRa, and the
repeater runs the usual SHA-256 gate, slot staging, apply and boot-health
rollback. Image bytes never touch the LoRa radio.

It replaces the old `BLEDfu` service on these builds: a seed-installed nRF52
OTA image uses the Stage0 slot layout, which the Adafruit DFU service cannot
update. Plain non-OTA nRF52 repeaters keep DFU. Both OTA storage tracks (the
dual slot and the QSPI single slot) support BLE OTA ops.

## Using it

1. Flash an nRF52 `*_repeater_ota` build and its one-time USB seed. See
   [OTA.md](./OTA.md#nrf52-repeaters).
2. Arm the node with the admin command:

   ```text
   start ota
   ```

   The reply is the same as before:

   ```text
   OK - mac: A1:B2:C3:D4:E5:F6
   ```

   This starts advertising the BLE OTA ops service. It does not touch the
   LoRa session or the currently running image.
3. Connect to the repeater's BLE service from the app, discover the two
   characteristics below, and enable notifications on the response
   characteristic.
4. Send `stage`, `ops`, and `apply` requests. `ota status` and `ota abort` also
   work over the same service. The node advertises `OTA_FEAT_BLE_OTA` (`0x400`)
   in `OP_INFO_REPORT` and `OP_STATUS_REPORT` so the app knows it can use this
   transport.

The node stays owned by its normal LoRa firmware while BLE OTA ops is active;
the mesh radio keeps running. BLE notification/request processing is bounded
and happens in the main loop, so flash writes and hashing do not run in the
Bluetooth callback.

## Lifecycle and security

`start ota` is the only way to start the service. It requires serial or an
authenticated remote admin, exactly like the WiFi OTA ops server and the old
DFU mode. The GATT service is open once armed (no extra pairing or PIN),
matching the existing update trust model.

The service stops advertising and drops the link on:

- `ota abort` (the staged session is discarded; the LoRa CLI `ota abort` also
  stops it),
- `ota apply` (the node reboots when the apply succeeds; the connection
  dropping is the expected result, verify after reboot as usual),
- 120 seconds with no BLE connection or no request activity.

Stopping advertising does not discard a staged image. Running `start ota`
again brings the service back so the app can resume or apply a staged image.
The node does not advertise or enable BLE at boot, and powersaving sleep is
inhibited while a BLE OTA session is active.

## GATT service

Service UUID:

```text
4f544f00-424c-454f-5441-000000000001
```

Characteristics:

| UUID | Properties | Use |
|---|---|---|
| `4f544f00-424c-454f-5441-000000000002` | Write, Write Without Response | Request chunks |
| `4f544f00-424c-454f-5441-000000000003` | Notify | Response chunks |

The node supports an ATT MTU up to 247 bytes. The protocol also works at the
default MTU of 23 by splitting messages across chunks. Enable notifications on
the response characteristic before the first request. Use one request-response
exchange at a time; wait for the matching `seq` response before sending the
next request. Write With Response is recommended for flow control.

### Transport framing

Every request ATT write carries:

```text
[cmd:u8][seq:u8][flags:u8][payload...]
```

Every response notification carries:

```text
[seq:u8][flags:u8][payload...]
```

`flags` bit 0 starts a message and bit 1 ends it (`0x01` and `0x02`). A message
that fits one ATT payload has both bits set (`0x03`). Middle chunks carry `0x00`.
`seq` is chosen by the client and echoed in every response chunk for that
request. Chunk payload capacity is `ATT MTU - 3 - header length`, which is 241
request and 242 response bytes at MTU 247, and 17 request and 18 response bytes
at MTU 23.

Commands:

| `cmd` | Name | Request body | Response body |
|---|---|---|---|
| `1` | CLI | An `ota` subcommand, for example `stage <size> <sha256> <ver>`, `status`, `apply`, `abort` | The exact CLI reply text |
| `2` | OPS | One batch of length-prefixed OTA frames, maximum 2048 bytes and 16 frames | `next=<n>\n<ota status line>` |

The OPS batch body is the same raw window format the WiFi ops server sends
after hex decoding: each OTA frame is preceded by its `uint16` little-endian
length. `next=-1` means the node had no live session to report. The CLI stage
reply carries the same `OK - staging armed ... token=<hex>` line as the LoRa
CLI.

Chunks with an invalid command or flag bits are ignored; a mismatched
continuation or a message over the 2048-byte cap resets the partial request,
so the client can retry. An accepted `apply` reboots the node and the BLE
connection drops without a reply; a refused `apply` returns the usual error
text. Responses larger than one notification are split with the same
start/end flags.

## Verification and rollback

Nothing changes in the OTA engine. `OP_START` still needs the token from
`ota stage` and the exact image size and SHA-256, the slot is verified before
it becomes ready, and apply uses the same `/ota_pend` marker and boot-health
probe as LoRa and WiFi updates. `ota rollback` works through the CLI command
request as well.
