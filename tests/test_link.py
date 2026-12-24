"""Link service tests against a local fake bridge. No hardware."""

from __future__ import annotations

import asyncio
import socket
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from host.channels import catalog, telemetry_field_names, writable_field_names  # noqa: E402
from host.link import Link  # noqa: E402
from protocol.layout import load_command, load_telemetry, pack, unpack  # noqa: E402

TELEMETRY_DEFAULTS = {
    "control_loopback_fb": 0,
    "status_seq": 4,
    "ble_state": 3,
    "roaster_state": 1,
    "bt_f": 350,
    "et_f": 410,
    "heat": 5,
    "fan": 4,
    "roast_time_s": 90,
    "status_age_ms": 120,
    "fault_bits": 0,
    "rx_crc_errors": 0,
    "active_f": 348,
    "event_bits": 0,
    "last_reply": 0,
    "base_temp_f": -1,
    "fw_major": 2,
    "fw_minor": 6,
    "fw_patch": 6,
    "ble_chip": 32,
    "thermistor_flag": 1,
}


class FakeBridge:
    def __init__(self, echo: bool = True) -> None:
        self.echo = echo
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.setblocking(False)
        self.addr = self.sock.getsockname()
        self.packets: list[dict[str, int]] = []
        self._telem_seq = 0
        self._command = load_command()
        self._telemetry = load_telemetry()

    def close(self) -> None:
        self.sock.close()

    def drain(self) -> None:
        while True:
            try:
                data, addr = self.sock.recvfrom(2048)
            except BlockingIOError:
                return
            fields = unpack(self._command, data)
            self.packets.append(fields)
            if self.echo:
                self.reply(addr, fields["control_loopback_cmd"])

    def reply(self, addr: tuple[str, int], loopback: int) -> None:
        self._telem_seq = (self._telem_seq + 1) & 0xFFFFFFFF
        values = dict(TELEMETRY_DEFAULTS)
        values["control_loopback_fb"] = loopback
        packet = pack(self._telemetry, values, seq=self._telem_seq)
        self.sock.sendto(packet, addr)


class LinkTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self) -> None:
        self.bridge = FakeBridge()
        self.link = Link("127.0.0.1", self.bridge.addr[1], command_hz=50)

    async def asyncTearDown(self) -> None:
        await self.link.stop()
        self.bridge.close()

    def test_catalog_matches_listings(self) -> None:
        names = [item["name"] for item in catalog()]
        self.assertEqual(
            writable_field_names(),
            [
                "mode",
                "heat",
                "fan",
                "roast_min",
                "cool_min",
                "flags",
                "auto_stop_code",
                "cool_fan",
                "settings",
                "settings_seq",
            ],
        )
        self.assertIn("et_f", names)
        self.assertIn("active_f", names)
        self.assertNotIn("chaff_f", names)
        self.assertNotIn("flags.cmd", names)
        for field in writable_field_names():
            if field == "flags":
                continue
            self.assertIn(f"{field}.cmd", names)
        for field in telemetry_field_names():
            self.assertIn(field, names)
        self.assertIn("control_loopback_latency_cycles", names)

    async def test_commands_keep_going_without_telemetry(self) -> None:
        self.bridge.echo = False
        await self.link.start()
        await asyncio.sleep(0.35)
        self.bridge.drain()
        self.assertGreaterEqual(len(self.bridge.packets), 3)
        seqs = [packet["seq"] for packet in self.bridge.packets]
        self.assertEqual(seqs, sorted(seqs))
        self.assertEqual(len(seqs), len(set(seqs)))

    async def test_telemetry_updates_channels_and_latency(self) -> None:
        self.link.send_once()
        await asyncio.sleep(0.05)
        self.bridge.drain()
        packet = None
        for _ in range(20):
            try:
                packet, _addr = self.link._sock.recvfrom(2048)
                break
            except BlockingIOError:
                await asyncio.sleep(0.01)
        self.assertIsNotNone(packet)
        self.assertTrue(self.link.ingest(packet))
        snap = self.link.snapshot()
        self.assertEqual(snap["bt_f"], 350)
        self.assertEqual(snap["active_f"], 348)
        self.assertEqual(snap["et_f"], 410)
        self.assertEqual(snap["heat"], 5)
        self.assertEqual(snap["heat.cmd"], 0)
        self.assertEqual(snap["settings.cmd"], 68)
        self.assertEqual(snap["cool_fan.cmd"], 3)
        self.assertEqual(snap["control_loopback_fb"], 1)
        self.assertEqual(snap["control_loopback_latency_cycles"], 0)

    async def test_latency_grows_when_feedback_is_stale(self) -> None:
        self.link.send_once()
        self.link.send_once()
        self.assertTrue(
            self.link.ingest(
                pack(
                    load_telemetry(),
                    {**TELEMETRY_DEFAULTS, "control_loopback_fb": 1},
                    seq=1,
                )
            )
        )
        self.assertEqual(self.link.snapshot()["control_loopback_latency_cycles"], 1)

    def test_latency_wraps(self) -> None:
        self.link._cycle = 1
        self.link.ingest(
            pack(load_telemetry(), {**TELEMETRY_DEFAULTS, "control_loopback_fb": 0xFFFFFFFF}, seq=1)
        )
        self.assertEqual(self.link.snapshot()["control_loopback_latency_cycles"], 2)

    def test_rejects_readonly_and_out_of_range(self) -> None:
        with self.assertRaises(ValueError):
            self.link.set_writable("heat", 5)
        with self.assertRaises(ValueError):
            self.link.set_writable("heat.cmd", 12)
        self.link.set_writable("heat.cmd", 6)
        self.assertEqual(self.link.snapshot()["heat.cmd"], 6)
        with self.assertRaises(ValueError):
            self.link.set_writable("auto_stop_code.cmd", 5)
        with self.assertRaises(ValueError):
            self.link.set_writable("settings.cmd", 64)
        self.link.set_writable("settings.cmd", 68)
        self.assertEqual(self.link.snapshot()["settings.cmd"], 68)

    def test_bad_telemetry_is_ignored(self) -> None:
        self.assertFalse(self.link.ingest(b"nope"))
        self.assertIsNone(self.link.snapshot()["bt_f"])
        self.assertIsNone(self.link.telemetry_age_ms())

    def test_telemetry_age_tracks_fresh_packets(self) -> None:
        self.assertIsNone(self.link.telemetry_age_ms())
        self.assertTrue(
            self.link.ingest(pack(load_telemetry(), TELEMETRY_DEFAULTS, seq=1))
        )
        age = self.link.telemetry_age_ms()
        self.assertIsNotNone(age)
        self.assertLess(age or 0, 200)
        time.sleep(0.05)
        later = self.link.telemetry_age_ms()
        self.assertIsNotNone(later)
        self.assertGreaterEqual(later or 0, 40)

    async def test_csv_row_per_command(self) -> None:
        await self.link.stop()
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "roast.csv"
            link = Link("127.0.0.1", self.bridge.addr[1], log_path=path)
            link.send_once()
            link.send_once()
            await link.stop()
            lines = path.read_text(encoding="utf-8").splitlines()
            self.assertEqual(len(lines), 3)
            self.assertIn("control_loopback_latency_cycles", lines[0])
            self.assertIn("status_seq", lines[0])
            self.assertIn("active_f", lines[0])
            self.assertIn("et_f", lines[0])
            self.assertNotIn("chaff_f", lines[0])

    async def test_set_command_is_in_the_next_packet(self) -> None:
        self.link.set_writable("heat.cmd", 7)
        self.link.set_writable("mode.cmd", 1)
        self.link.send_once()
        await asyncio.sleep(0.05)
        self.bridge.drain()
        self.assertEqual(self.bridge.packets[-1]["heat"], 7)
        self.assertEqual(self.bridge.packets[-1]["mode"], 1)

    async def test_slow_resolve_does_not_block_the_loop(self) -> None:
        def slow_fail(*_args: object, **_kwargs: object) -> list[object]:
            time.sleep(1.0)
            raise socket.gaierror("unresolved")

        link = Link("sr900-bridge.invalid", self.bridge.addr[1], command_hz=50)
        try:
            with patch("socket.getaddrinfo", side_effect=slow_fail):
                await link.start()
                started = time.perf_counter()
                await asyncio.sleep(0.2)
                elapsed = time.perf_counter() - started
            self.assertLess(elapsed, 0.6)
        finally:
            await link.stop()

    async def test_failed_resolve_is_not_retried_every_command(self) -> None:
        calls = {"count": 0}

        def counting_fail(*_args: object, **_kwargs: object) -> list[object]:
            calls["count"] += 1
            raise socket.gaierror("unresolved")

        link = Link("sr900-bridge.invalid", self.bridge.addr[1], command_hz=50)
        try:
            with patch("socket.getaddrinfo", side_effect=counting_fail):
                await link.start()
                await asyncio.sleep(0.3)
            self.assertEqual(calls["count"], 1)
        finally:
            await link.stop()


class DashboardTests(unittest.IsolatedAsyncioTestCase):
    async def test_page_and_websocket_set(self) -> None:
        try:
            from aiohttp.test_utils import TestClient, TestServer
        except ImportError:
            self.skipTest("aiohttp is not installed")

        from host.server import DIST, build_app

        bridge = FakeBridge()
        link = Link("127.0.0.1", bridge.addr[1])
        client = TestClient(TestServer(build_app(link)))
        await client.start_server()
        try:
            page = await client.get("/")
            body = await page.text()
            if (DIST / "index.html").is_file():
                self.assertEqual(page.status, 200)
                self.assertIn('id="root"', body)
                self.assertIn("/assets/", body)
            else:
                self.assertEqual(page.status, 503)
                self.assertIn("npm run build", body)

            socket = await client.ws_connect("/ws")
            catalog_message = await socket.receive_json()
            self.assertEqual(catalog_message["type"], "catalog")
            history_message = await socket.receive_json()
            self.assertEqual(history_message["type"], "history")
            self.assertIsInstance(history_message["origin"], float)
            self.assertIsInstance(history_message["samples"], list)
            await socket.send_json({"type": "set", "channel": "fan.cmd", "value": 3})
            ack = await socket.receive_json(timeout=1)
            while ack.get("type") != "ok":
                ack = await socket.receive_json(timeout=1)
            self.assertEqual(ack["channel"], "fan.cmd")
            self.assertEqual(ack["value"], 3)
            await asyncio.sleep(0.05)
            link.send_once()
            await asyncio.sleep(0.05)
            bridge.drain()
            self.assertEqual(bridge.packets[-1]["fan"], 3)

            await socket.send_json({"type": "set", "channel": "bt_f", "value": 1})
            error = await socket.receive_json(timeout=1)
            while error.get("type") != "error":
                error = await socket.receive_json(timeout=1)
            self.assertIn("not a writable channel", error["message"])
            await socket.close()
        finally:
            await client.close()
            await link.stop()
            bridge.close()


if __name__ == "__main__":
    unittest.main()
