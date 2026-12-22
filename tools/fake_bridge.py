"""UDP stand-in for the SR900 bridge, with heat and fan driving the temperatures."""

from __future__ import annotations

import argparse
import math
import socket
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from protocol.layout import load_command, load_telemetry, pack, unpack

AMBIENT_F = 72.0
STATUS_PERIOD_S = 1.0
TELEMETRY_PERIOD_S = 0.01
ACTUATOR_STEP_S = 0.35
MODE_IDLE = 0
MODE_ROAST = 1
MODE_COOL = 2
MODE_STOP = 3
STATE_IDLE = 0
STATE_ROASTING = 1
STATE_COOLING = 2
COOL_FAN = 3
STOP_BEAN_F = 140.0
DEFAULT_ROAST_MIN = 15
DEFAULT_COOL_MIN = 4
MAX_TIMER_MIN = 15


def timer_minutes(value: int, fallback: int) -> int:
    if value <= 0:
        return fallback
    return min(MAX_TIMER_MIN, value)


class RoasterSim:
    """Small fluid-bed model: heat raises the chamber, fan pulls heat back out."""

    def __init__(self) -> None:
        self.bt = AMBIENT_F
        self.et = AMBIENT_F
        self.heat = 0
        self.fan = 0
        self.state = STATE_IDLE
        self.roast_time_s = 0
        self.mode = MODE_IDLE
        self.cmd_heat = 0
        self.cmd_fan = 0
        self.roast_min = DEFAULT_ROAST_MIN
        self.cool_min = DEFAULT_COOL_MIN
        self._target_heat = 0
        self._target_fan = 0
        self._roast_elapsed = 0.0
        self._cool_elapsed = 0.0
        self._auto_cool = False
        self._actuator_elapsed = 0.0
        self._noise_t = 0.0

    def command(
        self,
        mode: int,
        heat: int,
        fan: int,
        roast_min: int = 0,
        cool_min: int = 0,
    ) -> None:
        self.mode = mode
        self.cmd_heat = max(0, min(9, heat))
        self.cmd_fan = max(0, min(9, fan))
        self.roast_min = timer_minutes(roast_min, DEFAULT_ROAST_MIN)
        self.cool_min = timer_minutes(cool_min, DEFAULT_COOL_MIN)

    def step(self, dt: float) -> None:
        self._apply_mode()
        self._slew_actuators(dt)
        self._step_temperatures(dt)
        if self.state == STATE_ROASTING:
            self._roast_elapsed += dt
            self.roast_time_s = min(65535, int(self._roast_elapsed))
            if self._roast_elapsed >= self.roast_min * 60:
                self.state = STATE_COOLING
                self._cool_elapsed = 0.0
                self._auto_cool = True
        elif self.state == STATE_COOLING and self._auto_cool:
            self._cool_elapsed += dt
            if self._cool_elapsed >= self.cool_min * 60:
                self.state = STATE_IDLE
                self._auto_cool = False
                self._roast_elapsed = 0.0
                self.roast_time_s = 0
        self._noise_t += dt

    def sample(self) -> tuple[int, int]:
        wobble = 0.6 * math.sin(self._noise_t * 1.7)
        return int(round(self.bt + wobble)), int(round(self.et + wobble * 0.6))

    def _apply_mode(self) -> None:
        if self.mode == MODE_ROAST:
            if self.state == STATE_COOLING and self._auto_cool:
                self._target_heat = 0
                self._target_fan = COOL_FAN
                return
            if self.state != STATE_ROASTING:
                self.state = STATE_ROASTING
                self._roast_elapsed = 0.0
                self.roast_time_s = 0
                self._auto_cool = False
            self._target_heat = self.cmd_heat
            self._target_fan = self.cmd_fan
            return
        if self.mode == MODE_COOL:
            self.state = STATE_COOLING
            self._auto_cool = False
            self._target_heat = 0
            self._target_fan = COOL_FAN
            return
        if self.mode == MODE_STOP:
            if self.bt <= STOP_BEAN_F and self.et <= STOP_BEAN_F + 20:
                self.state = STATE_IDLE
                self._target_heat = 0
                self._target_fan = 0
            else:
                self.state = STATE_COOLING
                self._target_heat = 0
                self._target_fan = max(self.fan, COOL_FAN)
            return
        # Idle leaves the current roast or cool running, matching the firmware.
        if self.state == STATE_IDLE:
            self._target_heat = 0
            self._target_fan = 0
        elif self.state == STATE_COOLING:
            self._target_heat = 0
            self._target_fan = max(self.fan, COOL_FAN)
        else:
            self._target_heat = self.heat
            self._target_fan = self.fan

    def _slew_actuators(self, dt: float) -> None:
        self._actuator_elapsed += dt
        if self._actuator_elapsed < ACTUATOR_STEP_S:
            return
        self._actuator_elapsed = 0.0
        if self.heat < self._target_heat:
            self.heat += 1
        elif self.heat > self._target_heat:
            self.heat -= 1
        if self.fan < self._target_fan:
            self.fan += 1
        elif self.fan > self._target_fan:
            self.fan -= 1

    def _step_temperatures(self, dt: float) -> None:
        if self.state == STATE_IDLE:
            et_eq = AMBIENT_F
            bean_eq = AMBIENT_F
        elif self.state == STATE_COOLING:
            et_eq = AMBIENT_F + 6.0
            bean_eq = AMBIENT_F + 4.0
        else:
            # Heat sets the chamber ceiling. Extra fan dumps that heat to the room.
            heat_ceiling = AMBIENT_F + self.heat * 44.0
            fan_pull = self.fan * 14.0
            et_eq = max(AMBIENT_F, heat_ceiling - fan_pull)
            bean_eq = et_eq - 8.0 - self.fan * 1.5

        et_rate = 0.10 + 0.035 * self.fan
        bean_rate = 0.028 + 0.010 * self.fan
        self.et += (et_eq - self.et) * et_rate * dt
        self.bt += (bean_eq - self.bt) * bean_rate * dt
        # Airflow also cools the beans directly, so raising fan drops bean temp.
        self.bt -= self.fan * 0.55 * max(0.0, self.bt - AMBIENT_F) / 9.0 * dt
        self.et = max(AMBIENT_F - 2.0, self.et)
        self.bt = max(AMBIENT_F - 2.0, self.bt)


def main() -> None:
    parser = argparse.ArgumentParser(description="Fake SR900 bridge for dashboard work")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=9050)
    args = parser.parse_args()

    command = load_command()
    telemetry = load_telemetry()
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind((args.host, args.port))
    sock.setblocking(False)

    sim = RoasterSim()
    peer: tuple[str, int] | None = None
    loopback = 0
    telem_seq = 0
    status_seq = 0
    bt_f, et_f = sim.sample()
    last_status = time.perf_counter()
    next_telem = time.perf_counter()
    next_status = time.perf_counter()
    next_step = time.perf_counter()
    rx_crc_errors = 0

    print(f"fake bridge on {args.host}:{args.port}", flush=True)

    while True:
        try:
            data, addr = sock.recvfrom(2048)
        except BlockingIOError:
            data = None
            addr = None
        if data is not None and addr is not None:
            try:
                fields = unpack(command, data)
            except ValueError:
                rx_crc_errors = (rx_crc_errors + 1) & 0xFFFF
                fields = None
            if fields is not None:
                peer = addr
                loopback = fields["control_loopback_cmd"]
                sim.command(
                    fields["mode"],
                    fields["heat"],
                    fields["fan"],
                    fields["roast_min"],
                    fields["cool_min"],
                )

        now = time.perf_counter()
        while now >= next_step:
            sim.step(0.05)
            next_step += 0.05

        if now >= next_status:
            next_status += STATUS_PERIOD_S
            status_seq += 1
            bt_f, et_f = sim.sample()
            last_status = now

        if peer is not None and now >= next_telem:
            next_telem += TELEMETRY_PERIOD_S
            telem_seq = (telem_seq + 1) & 0xFFFFFFFF
            packet = pack(
                telemetry,
                {
                    "control_loopback_fb": loopback,
                    "status_seq": status_seq,
                    "ble_state": 3,
                    "roaster_state": sim.state,
                    "bt_f": bt_f,
                    "et_f": et_f,
                    "heat": sim.heat,
                    "fan": sim.fan,
                    "roast_time_s": sim.roast_time_s,
                    "status_age_ms": min(65535, int((now - last_status) * 1000)),
                    "phone_connected": 0,
                    "fault_bits": 0,
                    "rx_crc_errors": rx_crc_errors,
                },
                seq=telem_seq,
            )
            sock.sendto(packet, peer)

        time.sleep(0.001)


if __name__ == "__main__":
    main()
