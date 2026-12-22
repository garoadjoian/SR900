# SR900 bridge UDP protocol

This document is the shared contract between the ATOMS3 Lite firmware and the PC
link service. Both sides encode and decode the same little-endian packets.

The editable source of truth is `protocol/schema.yaml`. Running
`python tools/gen_protocol.py` writes:

- `protocol/command` and `protocol/telemetry`: human-readable field listings
- `protocol/CRC.command` and `protocol/CRC.telemetry`: CRC32 of those listing files
- `firmware/include/protocol_generated.h`: packed `Command` / `Telemetry` structs
  and encode/decode helpers

Python loads the listings through `protocol/layout.py`. The firmware build also
runs the generator as a PlatformIO pre-script.

The firmware listens on UDP port **9050**. The host sends command packets to
`sr900-bridge.local:9050` (or the bridge IP). The firmware sends telemetry to
the source address and port of the last accepted command.

A packet CRC32 detects corruption. It does not authenticate the sender. Optional
later hardening is a configured host IP allow-list or an HMAC field.

## Rates

One constant, `TELEMETRY_HZ`, sets both rates:

| Stream | Rate | Default |
| --- | --- | --- |
| Telemetry (firmware → host) | `TELEMETRY_HZ` | 100 Hz |
| Commands (host → firmware) | `TELEMETRY_HZ / 2` | 50 Hz |

`TELEMETRY_HZ` of 200 (commands at 100 Hz) is also valid. The two rates are
independent. Telemetry runs twice as fast as commands, but neither timer waits
on the other.

The host sends commands on its own timer from the moment it starts. The
firmware sends telemetry on its own timer, and only after it has accepted a
first command, because that command is how it learns the return address and
port. After that first command, a gap in telemetry does not slow or stop
commands, and a gap in commands does not slow or stop telemetry.

The roaster itself reports status about once a second. Most telemetry packets
therefore repeat the last reading. `status_seq` and `status_age_ms` tell a fresh
packet from a fresh measurement.

## Common header

Every packet starts with the same 12-byte header and ends with a 4-byte packet
CRC32.

| Offset | Size | Field | Notes |
| --- | --- | --- | --- |
| 0 | 2 | `magic` | ASCII `'S'`, `'R'` (`0x53`, `0x52`). As a little-endian `u16` this is `0x5253`. |
| 2 | 1 | `version` | `2` |
| 3 | 1 | `type` | `1` = command, `2` = telemetry |
| 4 | 4 | `seq` | `u32`, little-endian. Increments by one on each packet of that type. A command is accepted only when `seq` is strictly greater than the last accepted command `seq`, using unsigned wrap: `(int32_t)(seq - last_seq) > 0`. Gaps are allowed. A stale or duplicate `seq` is dropped and does not refresh the link timer, loopback, or desired state. The firmware starts a new sequence when the sender address or port changes, or when no command has been accepted for `SEQ_RESET_MS` (1000 ms). |
| 8 | 4 | `layout_crc` | CRC32 of the matching listing file (`protocol/command` or `protocol/telemetry`). This fingerprints the layout. It is not the packet checksum. |

Drop the packet when any of these fail:

- length is not exactly the size for that `type`
- `magic` is not `'S'`, `'R'`
- `version` is not `2`
- `type` is not the type expected on that path
- packet CRC32 does not match
- `layout_crc` does not match the local listing CRC
- command `seq` is not newer than the last accepted command `seq`, unless a new sequence has started

## Two CRCs

**Layout CRC.** CRC32 of the generated listing file, stored in `CRC.command` or
`CRC.telemetry`. Firmware and host put this value in `layout_crc`. It answers
whether both sides are using the same field list. Editing `schema.yaml` and
regenerating changes the listing, which changes this fingerprint.

**Packet CRC.** IEEE CRC32 of that datagram, covering every byte before the
trailing `crc32` field. It changes whenever any field in that packet changes.
It answers whether this packet arrived intact.

- Cover every byte before the CRC field.
- Initial value `0`.
- Store the 32-bit result little-endian in the last four bytes.
- Firmware: `esp_crc32_le(0, packet, length_without_crc)`.
- Host: `zlib.crc32(packet_without_crc) & 0xFFFFFFFF`.

A mismatched packet CRC, layout CRC, length, magic, version, or type increments
the firmware `rx_crc_errors` counter. A stale command `seq` is dropped without
incrementing that counter.

## Command packet (host → firmware)

Fixed size: **26 bytes**. See `protocol/command` for the current listing.

| Offset | Size | Field | Notes |
| --- | --- | --- | --- |
| 0 | 12 | header | `type = 1` |
| 12 | 4 | `control_loopback_cmd` | `u32`. Host writes its control-cycle counter. |
| 16 | 1 | `mode` | `0` idle, `1` roast, `2` cool, `3` stop |
| 17 | 1 | `heat` | `0`–`9` |
| 18 | 1 | `fan` | `0`–`9` |
| 19 | 1 | `roast_min` | Roast timer in minutes, `1`–`15`. `0` means use `15`. |
| 20 | 1 | `cool_min` | Cool timer in minutes, `1`–`15`. `0` means use `4`. |
| 21 | 1 | `flags` | Reserved. Send `0`. |
| 22 | 4 | `crc32` | Packet CRC of bytes `0`–`21` |

Each command carries the full desired state. A lost packet does not leave the
firmware with a partial update; the next accepted command replaces the whole
desired state.

The firmware writes the roaster only when an accepted command changes a
relevant field: `mode`, `heat`, `fan`, `roast_min`, or `cool_min`.
`control_loopback_cmd` is ignored for that check. A newer `seq` with the same
relevant fields is a keepalive.

Out-of-range `heat`, `fan`, or `mode` is clamped or ignored and sets fault bit
`CMD_RANGE` until a later in-range command arrives.

### Mode semantics

| `mode` | Firmware action once the BLE link is ready |
| --- | --- |
| `0` idle | No BLE writes. The roaster is left in its current state. |
| `1` roast | On a transition into roast, send START once if the roaster is idle, with `roast_min`, `cool_min`, and heat/fan of at least `1`. If the roaster is still cooling, keep START pending and send it once status returns to idle. If the accepted heat or fan is `0`, write that level after the roaster reports roasting. If it is already roasting, write HEAT and FAN for the changed levels. Unfinished HEAT and FAN writes stay queued if a later command changes the other level. |
| `2` cool | Send COOL_DN, then heat `0` and fan `3`, unless those levels are already reported. |
| `3` stop | Send STOP. The roaster refuses STOP while it is still hot, so the firmware retries every `cool_min * 60 + 30` seconds, up to 10 attempts. |

The firmware issues a BLE write only for a new accepted intent, a retry of a
failed write, or a reconnect restore, and at most about 5 writes per second.
Status is used to observe the roast and to finish a cool sequence. It is not
used to re-issue START, HEAT, or FAN just because the last report still
disagrees.

## Telemetry packet (firmware → host)

Fixed size: **41 bytes**. See `protocol/telemetry` for the current listing.

| Offset | Size | Field | Notes |
| --- | --- | --- | --- |
| 0 | 12 | header | `type = 2` |
| 12 | 4 | `control_loopback_fb` | `u32`. Copy of `control_loopback_cmd` from the most recent valid command. `0` until the first valid command. |
| 16 | 4 | `status_seq` | `u32`. Increments by one for each status frame (type 33) from the roaster. |
| 20 | 1 | `ble_state` | `0` scanning, `1` connecting, `2` handshake, `3` ready |
| 21 | 1 | `roaster_state` | `0` idle, `1` roasting, `2` cooling, `255` unknown |
| 22 | 2 | `bt_f` | `i16` bean temperature, °F. `-1` if unknown. |
| 24 | 2 | `et_f` | `i16` inlet / element temperature, °F. `-1` if unknown. |
| 26 | 1 | `heat` | Reported heater level `0`–`9` |
| 27 | 1 | `fan` | Reported fan level `0`–`9` |
| 28 | 2 | `roast_time_s` | `u16` roast time in seconds |
| 30 | 2 | `status_age_ms` | `u16` milliseconds since the last status frame. Saturates at `65535`. |
| 32 | 1 | `phone_connected` | `1` when the phone proxy has a client. `0` until that phase exists. |
| 33 | 2 | `fault_bits` | `u16` bit field, see below |
| 35 | 2 | `rx_crc_errors` | `u16` dropped command packets. Wraps. |
| 37 | 4 | `crc32` | Packet CRC of bytes `0`–`36` |

Telemetry is sent only after at least one valid command has been received, and
only to that sender.

### `ble_state`

| Value | Name | Meaning |
| --- | --- | --- |
| 0 | scanning | Looking for a device whose name starts with `SR900` |
| 1 | connecting | Connecting and discovering the `df00` service |
| 2 | handshake | AUTH1/AUTH2, encrypted MAC request, token, RTA1, DF 32, waiting for the first status frame |
| 3 | ready | Handshake complete; commands may be written |

### `fault_bits`

| Bit | Name | Meaning |
| --- | --- | --- |
| 0 | `WATCHDOG` | No accepted command for 500 ms during a roast; last heat and fan are held |
| 1 | `BLE_DOWN` | BLE link is not ready |
| 2 | `TOKEN` | Commanded heat/fan did not appear in status within about 6 s; reconnecting |
| 3 | `WIFI_DOWN` | Wi-Fi is not connected |
| 4 | `HANDSHAKE` | AUTH, MAC, or status-stream handshake failed; reconnecting |
| 5 | `LOCAL_COOL` | The ATOMS3 button requested emergency cool |
| 6 | `CMD_RANGE` | Last command had an out-of-range field |
| 7 | `SETTINGS_TIMEOUT` | Settings acknowledgement did not arrive; handshake continued anyway |

Bits stay set while the condition is true. `WATCHDOG` clears when accepted
commands resume. `LOCAL_COOL` clears when a later accepted command changes
`mode` away from the roast that was running when the button was pressed.
Keepalive repeats of that roast command do not cancel the cool. `CMD_RANGE`
clears on the next in-range command.

## Control loopback

This channel measures only the UDP hop between the PC and the ATOMS3. It is
independent of the roaster's `status_seq`.

1. On each command tick the host writes its cycle counter into
   `control_loopback_cmd`.
2. The firmware copies that value from the most recent valid command into
   `control_loopback_fb` on every telemetry packet.
3. The host computes
   `control_loopback_latency_cycles = host_cycle - control_loopback_fb`
   with unsigned 32-bit wrap.

On a healthy link the latency stays at 0 or 1. A value that keeps growing means
commands are being lost or delayed. `control_loopback_fb` is the command
acknowledgement; there is no separate `ack_seq`.

The link service records the latency on every telemetry packet. Turning a
sustained high latency into a dashboard warning is later alert-config work.

## Fresh packet vs fresh measurement

A PID (later) updates integral and derivative only when `status_seq` changes.
It uses `status_age_ms` as the actual time between readings. Telemetry arriving
at 100 Hz is not 100 Hz of new temperatures.

## Watchdog

The watchdog is armed while the last accepted command had `mode = roast`, or
while the roaster reports roasting.

If no accepted command arrives for **500 ms** (25 missed cycles at 50 Hz) while
armed:

1. The firmware holds the last heat and fan. It does not cool.
2. It sets `WATCHDOG` in `fault_bits`.
3. It keeps sending telemetry to the last accepted sender.

An accepted command resets the 500 ms timer. The watchdog does not fire in
idle, cool, or stop, and it does not fire before the first accepted command.

Cool is issued only when the host sends `mode = cool`, or when the ATOMS3
button is pressed. The button uses the cool sequence and sets `LOCAL_COOL`. It
does not wait for the 500 ms timeout.

## Failure handling

A failed BLE write, or a new intent that arrives while BLE is not ready, stays
pending and is retried at the 200 ms write spacing until the write succeeds or
a newer accepted intent replaces it. A pending START is dropped if a later cool
or stop arrives. If the roaster is still cooling, START stays pending until
status returns to idle.

If BLE disconnects, the roaster keeps its last state and `BLE_DOWN` is set. The
firmware keeps the cooling flag across the reconnect, because the roaster
reports roasting for the whole cool. On reconnect, after a status frame
arrives, the firmware restores heat and fan from the last accepted command if
the roaster is still roasting. It sends START only if the roaster is idle and
START for that roast intent was never successfully written. A reconnect is not
a reason to cool. A successful START or cool clears a pending STOP retry.

If a successful heat or fan write does not appear in status within about 6 s,
the firmware sets `TOKEN` and reconnects. Each later heat or fan write arms
that check again. If START is ignored and the roaster stays idle, the firmware
leaves it idle. The host sends a new roast command if it wants another START.
Handshake no longer pushes the legacy settings frame. After RTA1 it writes `DF 32` with a zero payload, then waits for the first type-33 status frame. Settings can still be written later if a caller asks for them.

## BLE write budget

After AUTH1/AUTH2, the roaster accepts one 60-byte encrypted write with response on characteristic `df02`. The inner command is still the legacy 34-byte frame.
Each write takes tens of milliseconds. The 50 Hz command stream is therefore
not forwarded one-for-one:

- Accept a command only when `seq` moves forward.
- Write only when a relevant command field changes, a write must be retried, or
  a reconnect restore is due.
- Space writes by at least 200 ms.

## Example pack/unpack (host)

```python
from protocol.layout import load_command, pack, unpack

layout = load_command()
packet = pack(layout, {
    "control_loopback_cmd": 3,
    "mode": 1,
    "heat": 5,
    "fan": 4,
    "roast_min": 15,
    "cool_min": 4,
    "flags": 0,
}, seq=7)
fields = unpack(layout, packet)
```
