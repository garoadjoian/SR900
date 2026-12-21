# SR900

ATOMS3 Lite firmware that connects to a FreshRoast SR900 over BLE and exposes a
CRC-protected UDP command/telemetry link, plus a later PC dashboard.

- Protocol: `docs/protocol.md`
- Schema: `protocol/schema.yaml`
- Firmware: `firmware/`

Run the protocol tests with:

```
python -m unittest tests.test_protocol
```
