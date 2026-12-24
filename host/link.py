"""UDP link to the SR900 bridge: independent command and telemetry loops."""

from __future__ import annotations

import asyncio
import csv
import socket
import sys
import time
from pathlib import Path

from host.channels import (
    AUTO_STOP_CODES,
    BY_NAME,
    CHANNELS,
    WRITABLE_DEFAULTS,
    WRITABLE_FIELDS,
    settings_mask_valid,
)
from protocol.layout import load_command, load_telemetry, pack, unpack

COMMAND_HZ = 50
RESOLVE_EVERY_S = 5.0
RESOLVE_RETRY_S = 1.0


def _timer_begin() -> None:
    if sys.platform == "win32":
        import ctypes

        ctypes.windll.winmm.timeBeginPeriod(1)


def _timer_end() -> None:
    if sys.platform == "win32":
        import ctypes

        ctypes.windll.winmm.timeEndPeriod(1)


class Link:
    """Sends commands on its own timer and receives telemetry as it arrives."""

    def __init__(
        self,
        host: str,
        port: int = 9050,
        command_hz: float = COMMAND_HZ,
        log_path: Path | None = None,
    ) -> None:
        self.host = host
        self.port = port
        self.period = 1.0 / command_hz
        self._command = load_command()
        self._telemetry = load_telemetry()
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self._sock.bind(("0.0.0.0", 0))
        self._sock.setblocking(False)
        self._desired = {field: WRITABLE_DEFAULTS.get(field, 0) for field in WRITABLE_FIELDS}
        self._values: dict[str, int | None] = {}
        for channel in CHANNELS:
            if channel.writable and channel.field is not None:
                self._values[channel.name] = self._desired[channel.field]
            else:
                self._values[channel.name] = None
        self._cycle = 0
        self._seq = 0
        self._last_telemetry_mono: float | None = None
        self._resolved: tuple[str, int] | None = None
        self._resolved_at = 0.0
        self._running = False
        self._tasks: list[asyncio.Task[None]] = []
        self._timer_on = False
        self._log_file = None
        self._log_writer = None
        if log_path is not None:
            self._log_file = log_path.open("w", newline="", encoding="utf-8")
            self._log_writer = csv.writer(self._log_file)
            self._log_writer.writerow(["t_ms", "cycle", "seq", *[c.name for c in CHANNELS]])

    @property
    def local_port(self) -> int:
        return int(self._sock.getsockname()[1])

    @property
    def cycle(self) -> int:
        return self._cycle

    def snapshot(self) -> dict[str, int | None]:
        return dict(self._values)

    def telemetry_age_ms(self) -> int | None:
        """Milliseconds since the last valid telemetry packet, or None if none arrived."""
        if self._last_telemetry_mono is None:
            return None
        return max(0, int((time.monotonic() - self._last_telemetry_mono) * 1000))

    def set_writable(self, name: str, value: int) -> None:
        channel = BY_NAME.get(name)
        if channel is None or not channel.writable or channel.field is None:
            raise ValueError(f"{name} is not a writable channel")
        if isinstance(value, bool) or not isinstance(value, int):
            raise ValueError(f"{name} needs an integer")
        if channel.minimum is not None and value < channel.minimum:
            raise ValueError(f"{name} is below {channel.minimum}")
        if channel.maximum is not None and value > channel.maximum:
            raise ValueError(f"{name} is above {channel.maximum}")
        if channel.field == "auto_stop_code" and value not in AUTO_STOP_CODES:
            raise ValueError(f"{name} is not a valid auto-stop code")
        if channel.field == "settings" and not settings_mask_valid(value):
            raise ValueError(f"{name} is not a valid settings mask")
        self._desired[channel.field] = value
        self._values[name] = value

    def send_once(self) -> None:
        destination = self._destination()
        self._cycle = (self._cycle + 1) & 0xFFFFFFFF
        self._seq = (self._seq + 1) & 0xFFFFFFFF
        values = dict(self._desired)
        values["control_loopback_cmd"] = self._cycle
        packet = pack(self._command, values, seq=self._seq)
        self._sock.sendto(packet, destination)
        self._write_log()

    def ingest(self, packet: bytes) -> bool:
        try:
            fields = unpack(self._telemetry, packet)
        except ValueError:
            return False
        self._values["telemetry_seq"] = fields["seq"]
        for field in self._telemetry.fields:
            if field.role == "readonly":
                self._values[field.name] = fields[field.name]
        fb = fields["control_loopback_fb"]
        self._values["control_loopback_latency_cycles"] = (self._cycle - fb) & 0xFFFFFFFF
        self._last_telemetry_mono = time.monotonic()
        return True

    async def start(self) -> None:
        if self._running:
            return
        self._running = True
        _timer_begin()
        self._timer_on = True
        self._tasks = [
            asyncio.create_task(self._resolve_loop()),
            asyncio.create_task(self._command_loop()),
            asyncio.create_task(self._recv_loop()),
        ]

    async def stop(self) -> None:
        self._running = False
        for task in self._tasks:
            task.cancel()
        for task in self._tasks:
            try:
                await task
            except asyncio.CancelledError:
                pass
        self._tasks = []
        if self._timer_on:
            _timer_end()
            self._timer_on = False
        self._sock.close()
        if self._log_file is not None:
            self._log_file.close()
            self._log_file = None

    def _lookup(self) -> tuple[str, int]:
        info = socket.getaddrinfo(self.host, self.port, socket.AF_INET, socket.SOCK_DGRAM)
        return (info[0][4][0], int(info[0][4][1]))

    def _store_resolution(self, destination: tuple[str, int]) -> None:
        self._resolved = destination
        self._resolved_at = time.monotonic()

    def _destination(self) -> tuple[str, int]:
        if self._resolved is None:
            # Tests call send_once() before the resolve loop is running.
            self._store_resolution(self._lookup())
        if self._resolved is None:
            raise OSError(f"{self.host} is not resolved")
        return self._resolved

    async def _resolve_loop(self) -> None:
        while self._running:
            try:
                destination = await asyncio.to_thread(self._lookup)
            except OSError:
                destination = None
            if destination is not None:
                self._store_resolution(destination)
            delay = RESOLVE_EVERY_S if self._resolved is not None else RESOLVE_RETRY_S
            await asyncio.sleep(delay)

    async def _command_loop(self) -> None:
        next_tick = time.perf_counter()
        while self._running:
            if self._resolved is not None:
                try:
                    self.send_once()
                except OSError:
                    pass
            next_tick += self.period
            delay = next_tick - time.perf_counter()
            if delay < 0:
                next_tick = time.perf_counter()
                delay = 0.0
            await asyncio.sleep(delay)

    async def _recv_loop(self) -> None:
        loop = asyncio.get_running_loop()
        while self._running:
            try:
                packet, _addr = await loop.sock_recvfrom(self._sock, 2048)
            except OSError:
                if not self._running:
                    return
                continue
            self.ingest(packet)

    def _write_log(self) -> None:
        if self._log_writer is None or self._log_file is None:
            return
        try:
            row = [int(time.time() * 1000), self._cycle, self._seq]
            row.extend("" if self._values[c.name] is None else self._values[c.name] for c in CHANNELS)
            self._log_writer.writerow(row)
            self._log_file.flush()
        except OSError:
            return
