# SR900

ATOMS3 Lite firmware that connects to a FreshRoast SR900 over BLE and exposes a
CRC-protected UDP command/telemetry link. A PC link service sends commands and
serves a dashboard for live channels, plots, and command edits.

- Protocol: `docs/protocol.md`
- Schema: `protocol/schema.yaml`
- Firmware: `firmware/`
- Link service and dashboard: `host/`

Run the tests with:

```
python -m unittest discover -s tests
```

Run the dashboard with:

```
python -m pip install -r host/requirements.txt
cd host/web
npm install
npm run build
cd ../..
python -m host
```

Then open `http://127.0.0.1:8080`. The service sends commands to
`sr900-bridge.local:9050`. Pass `--bridge HOST` to use a different address.
For UI work, run `npm run dev` in `host/web` while `python -m host` is already serving the WebSocket.

Without the roaster, run the fake bridge and point the dashboard at it:

```
python tools/fake_bridge.py --port 9050
python -m host --bridge 127.0.0.1 --port 9050
```

The fake bridge starts roasting when `mode.cmd` is roast. Raising `heat.cmd`
raises bean and environment temperature. Raising `fan.cmd` cools them. Cool
uses `cool_fan.cmd`, and `roast_min` / `cool_min` end the roast the same way the
roaster timers do. Stop behaves the same way as the firmware command.
Pass `--refuse-start`, `--refuse-stop`, `--zero-crossing`, or
`--settings-timeout` to exercise the dashboard warning banners.
