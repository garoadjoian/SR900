# SR900 bridge firmware (ATOMS3 Lite)

PlatformIO project for the M5Stack ATOMS3 Lite. The board ID is `m5stack-atoms3`.

## Setup

1. Copy `include/secrets.h.example` to `include/secrets.h`.
2. Set `WIFI_SSID` and `WIFI_PASSWORD`.
3. Build and upload:

```
cd firmware
pio run -t upload
pio device monitor
```

The bridge joins Wi-Fi, advertises `sr900-bridge.local`, scans for an `SR900`
roaster, and listens for UDP commands on port 9050. Packet layout comes from
`protocol/schema.yaml`; listings are in `protocol/command` and
`protocol/telemetry`. CRC32, command `seq`, and hold-last watchdog rules are in
`docs/protocol.md`.
The PlatformIO build regenerates the codec before compiling.

The RGB LED on GPIO35 shows link state. The button on GPIO41 is a local
emergency cool.
