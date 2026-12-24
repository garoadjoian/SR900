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

from host.channels import DEFAULT_COOL_FAN, DEFAULT_SETTINGS, settings_mask_valid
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
COOL_FAN = DEFAULT_COOL_FAN
STOP_BEAN_F = 140.0
DEFAULT_ROAST_MIN = 15
DEFAULT_COOL_MIN = 4
MAX_TIMER_MIN = 15
AUTO_STOP_F = {
    0: None,
    6: 410,
    7: 420,
    8: 430,
    9: 440,
    16: 450,
    17: 470,
}
FAULT_CMD_RANGE = 1 << 6
FAULT_SETTINGS_TIMEOUT = 1 << 7
FAULT_NO_ZERO_CROSSING = 1 << 8
EVENT_START_REFUSED = 1 << 0
EVENT_STOP_REFUSED = 1 << 1
EVENT_NO_ZERO_CROSSING = 1 << 2
SETTINGS_ACK_DELAY_S = 0.2
SETTINGS_TIMEOUT_S = 4.0


def timer_minutes(value: int, fallback: int) -> int:
    if value <= 0:
        return fallback
    return min(MAX_TIMER_MIN, value)


def auto_stop_allowed(code: int) -> bool:
    return code in AUTO_STOP_F


class RoasterSim:
    """Small fluid-bed model: heat raises the chamber, fan pulls heat back out."""

    def __init__(
        self,
        refuse_start: bool = False,
        refuse_stop: bool = False,
        zero_crossing: bool = False,
        settings_timeout: bool = False,
        start_base_f: int = 186,
    ) -> None:
        self.bt = AMBIENT_F
        self.et = AMBIENT_F
        self.active = AMBIENT_F
        self.heat = 0
        self.fan = 0
        self.state = STATE_IDLE
        self.roast_time_s = 0
        self.mode = MODE_IDLE
        self.cmd_heat = 0
        self.cmd_fan = 0
        self.roast_min = DEFAULT_ROAST_MIN
        self.cool_min = DEFAULT_COOL_MIN
        self.auto_stop_code = 0
        self.cool_fan = COOL_FAN
        self.settings = DEFAULT_SETTINGS
        self.settings_seq = 0
        self.refuse_start = refuse_start
        self.refuse_stop = refuse_stop
        self.zero_crossing = zero_crossing
        self.settings_timeout = settings_timeout
        self.start_base_f = start_base_f
        self.event_bits = EVENT_NO_ZERO_CROSSING if zero_crossing else 0
        self.last_reply = (28 << 8) | 2 if zero_crossing else 0
        self.base_temp_f = -1
        self.fault_bits = FAULT_NO_ZERO_CROSSING if zero_crossing else 0
        self.fw_major = 2
        self.fw_minor = 6
        self.fw_patch = 6
        self.ble_chip = 32
        self.thermistor_flag = 1
        self._target_heat = 0
        self._target_fan = 0
        self._roast_elapsed = 0.0
        self._cool_elapsed = 0.0
        self._auto_cool = False
        self._actuator_elapsed = 0.0
        self._noise_t = 0.0
        self._seen_settings_seq: int | None = None
        self._settings_pending_s: float | None = None
        self._last_valid_settings = DEFAULT_SETTINGS
        self._last_valid_auto_stop = 0
        self._status_cooling = False
        self._start_pending = False

    def command(
        self,
        mode: int,
        heat: int,
        fan: int,
        roast_min: int = 0,
        cool_min: int = 0,
        auto_stop_code: int = 0,
        cool_fan: int = COOL_FAN,
        settings: int = DEFAULT_SETTINGS,
        settings_seq: int = 0,
    ) -> None:
        range_fault = False
        if not auto_stop_allowed(auto_stop_code):
            range_fault = True
            auto_stop_code = self._last_valid_auto_stop
        else:
            self._last_valid_auto_stop = auto_stop_code
        cool_fan = max(0, min(9, cool_fan))
        if not settings_mask_valid(settings):
            range_fault = True
            settings = self._last_valid_settings
        else:
            self._last_valid_settings = settings

        prev_mode = self.mode
        self.mode = mode
        self.cmd_heat = max(0, min(9, heat))
        self.cmd_fan = max(0, min(9, fan))
        self.roast_min = timer_minutes(roast_min, DEFAULT_ROAST_MIN)
        self.cool_min = timer_minutes(cool_min, DEFAULT_COOL_MIN)
        self.auto_stop_code = auto_stop_code
        self.cool_fan = cool_fan
        self.settings = settings

        if self._seen_settings_seq is None:
            self._seen_settings_seq = settings_seq
            if self.state == STATE_IDLE:
                self._begin_settings_apply()
        elif settings_seq != self._seen_settings_seq:
            self._seen_settings_seq = settings_seq
            if self.state == STATE_IDLE:
                self._begin_settings_apply()

        if range_fault:
            self.fault_bits |= FAULT_CMD_RANGE
        else:
            self.fault_bits &= ~FAULT_CMD_RANGE

        if mode != MODE_ROAST:
            self._start_pending = False
        if mode == MODE_ROAST and (prev_mode != MODE_ROAST or self.state == STATE_COOLING):
            self._try_start()
        elif mode == MODE_STOP and prev_mode != MODE_STOP:
            self._try_stop()

    def step(self, dt: float) -> None:
        self._apply_mode()
        self._slew_actuators(dt)
        self._step_temperatures(dt)
        self._step_settings(dt)
        ceiling = AUTO_STOP_F.get(self.auto_stop_code)
        if self.state == STATE_ROASTING:
            self._roast_elapsed += dt
            self.roast_time_s = min(65535, int(self._roast_elapsed))
            hit_timer = self._roast_elapsed >= self.roast_min * 60
            hit_ceiling = ceiling is not None and self.active >= ceiling
            if hit_timer or hit_ceiling:
                self.state = STATE_COOLING
                self._cool_elapsed = 0.0
                self._auto_cool = True
                self._status_cooling = True
        elif self.state == STATE_COOLING and self._auto_cool:
            self._cool_elapsed += dt
            self._status_cooling = True
            if self._cool_elapsed >= self.cool_min * 60:
                self._finish()
        elif self.state == STATE_COOLING:
            self._status_cooling = True
        else:
            self._status_cooling = False
        if self.mode == MODE_ROAST and self._start_pending:
            if self.state == STATE_IDLE or self._cool_ready_to_stop():
                self._try_start()
        self._noise_t += dt

    def sample(self) -> tuple[int, int, int]:
        wobble = 0.6 * math.sin(self._noise_t * 1.7)
        bt = int(round(self.bt + wobble))
        et = int(round(self.et + wobble * 0.6))
        active = int(round(self.active + wobble * 0.8))
        return bt, et, active

    def reported_heat_fan(self) -> tuple[int, int]:
        if self._status_cooling or self.state == STATE_COOLING:
            return 0, 0
        return self.heat, self.fan

    def telemetry_fields(self, loopback: int, status_seq: int, status_age_ms: int, rx_crc_errors: int) -> dict[str, int]:
        bt_f, et_f, active_f = self.sample()
        heat, fan = self.reported_heat_fan()
        return {
            "control_loopback_fb": loopback,
            "status_seq": status_seq,
            "ble_state": 3,
            "roaster_state": self.state,
            "bt_f": bt_f,
            "et_f": et_f,
            "heat": heat,
            "fan": fan,
            "roast_time_s": self.roast_time_s,
            "status_age_ms": status_age_ms,
            "fault_bits": self.fault_bits,
            "rx_crc_errors": rx_crc_errors,
            "active_f": active_f,
            "event_bits": self.event_bits,
            "last_reply": self.last_reply,
            "base_temp_f": self.base_temp_f,
            "fw_major": self.fw_major,
            "fw_minor": self.fw_minor,
            "fw_patch": self.fw_patch,
            "ble_chip": self.ble_chip,
            "thermistor_flag": self.thermistor_flag,
        }

    def _cool_ready_to_stop(self) -> bool:
        return (
            self.state == STATE_COOLING
            and self.bt <= STOP_BEAN_F
            and self.et <= STOP_BEAN_F + 20
        )

    def _try_start(self) -> None:
        if self.state == STATE_COOLING:
            # Firmware keeps START pending until cooling ends. Manual Cool
            # never returns to idle on its own, so finish once the beans are
            # cool enough to stop, then start the new roast.
            if not self._cool_ready_to_stop():
                self._start_pending = True
                return
            self._finish()
        if self.refuse_start:
            self._start_pending = False
            self.event_bits |= EVENT_START_REFUSED
            self.base_temp_f = self.start_base_f if self.refuse_start else int(round(self.bt))
            self.last_reply = (40 << 8) | 1
            self.state = STATE_IDLE
            return
        self.state = STATE_ROASTING
        self._start_pending = False
        self._roast_elapsed = 0.0
        self.roast_time_s = 0
        self._auto_cool = False
        self._status_cooling = False
        self.event_bits &= ~EVENT_START_REFUSED
        self.base_temp_f = -1
        self.last_reply = (34 << 8)

    def _try_stop(self) -> None:
        if self.refuse_stop or self.bt > STOP_BEAN_F:
            self.event_bits |= EVENT_STOP_REFUSED
            self.last_reply = (40 << 8) | 0
            self.state = STATE_COOLING
            self._auto_cool = False
            self._status_cooling = True
            return
        self._finish()

    def _finish(self) -> None:
        self.state = STATE_IDLE
        self._auto_cool = False
        self._status_cooling = False
        self._roast_elapsed = 0.0
        self.roast_time_s = 0
        self.event_bits &= ~EVENT_STOP_REFUSED
        self.last_reply = (36 << 8)

    def _begin_settings_apply(self) -> None:
        self._settings_pending_s = 0.0
        self.fault_bits &= ~FAULT_SETTINGS_TIMEOUT

    def _step_settings(self, dt: float) -> None:
        if self._settings_pending_s is None:
            return
        self._settings_pending_s += dt
        if self.settings_timeout:
            if self._settings_pending_s >= SETTINGS_TIMEOUT_S:
                self.fault_bits |= FAULT_SETTINGS_TIMEOUT
                self._settings_pending_s = None
            return
        if self._settings_pending_s >= SETTINGS_ACK_DELAY_S:
            self.last_reply = (28 << 8) | 6
            self._settings_pending_s = None

    def _apply_mode(self) -> None:
        if self.mode == MODE_ROAST:
            if self.state == STATE_COOLING and self._auto_cool:
                self._target_heat = 0
                self._target_fan = self.cool_fan
                return
            if self.state != STATE_ROASTING:
                return
            self._target_heat = self.cmd_heat
            self._target_fan = self.cmd_fan
            return
        if self.mode == MODE_COOL:
            self.state = STATE_COOLING
            self._auto_cool = False
            self._status_cooling = True
            self._target_heat = 0
            self._target_fan = self.cool_fan
            return
        if self.mode == MODE_STOP:
            if self.bt <= STOP_BEAN_F and self.et <= STOP_BEAN_F + 20:
                self._finish()
                self._target_heat = 0
                self._target_fan = 0
            else:
                self.state = STATE_COOLING
                self._status_cooling = True
                self._target_heat = 0
                self._target_fan = max(self.fan, self.cool_fan)
            return
        if self.state == STATE_IDLE:
            self._target_heat = 0
            self._target_fan = 0
        elif self.state == STATE_COOLING:
            self._target_heat = 0
            self._target_fan = max(self.fan, self.cool_fan)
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
            heater_rise = self.heat * 44.0
            # Fan cools the chamber, but a running heater still lifts ET above ambient.
            fan_pull = self.fan * 8.0
            min_rise = self.heat * 20.0
            et_eq = AMBIENT_F + max(min_rise, heater_rise - fan_pull)
            bean_eq = et_eq - 12.0 - self.fan * 6.0

        et_rate = 0.10 + 0.035 * self.fan
        bean_rate = 0.045 + 0.012 * self.fan
        self.et += (et_eq - self.et) * et_rate * dt
        self.bt += (bean_eq - self.bt) * bean_rate * dt
        self.et = max(AMBIENT_F - 2.0, self.et)
        self.bt = max(AMBIENT_F - 2.0, self.bt)
        self.active = self.bt + 2.0


def main() -> None:
    parser = argparse.ArgumentParser(description="Fake SR900 bridge for dashboard work")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=9050)
    parser.add_argument("--refuse-start", action="store_true")
    parser.add_argument("--refuse-stop", action="store_true")
    parser.add_argument("--zero-crossing", action="store_true")
    parser.add_argument("--settings-timeout", action="store_true")
    args = parser.parse_args()

    command = load_command()
    telemetry = load_telemetry()
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind((args.host, args.port))
    sock.setblocking(False)

    sim = RoasterSim(
        refuse_start=args.refuse_start,
        refuse_stop=args.refuse_stop,
        zero_crossing=args.zero_crossing,
        settings_timeout=args.settings_timeout,
    )
    peer: tuple[str, int] | None = None
    loopback = 0
    telem_seq = 0
    status_seq = 0
    last_status = time.perf_counter()
    next_telem = time.perf_counter()
    next_status = time.perf_counter()
    next_step = time.perf_counter()
    rx_crc_errors = 0

    print(f"fake bridge on {args.host}:{args.port}", flush=True)

    while True:
        try:
            data, addr = sock.recvfrom(2048)
        except (BlockingIOError, ConnectionResetError):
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
                    fields["auto_stop_code"],
                    fields["cool_fan"],
                    fields["settings"],
                    fields["settings_seq"],
                )

        now = time.perf_counter()
        while now >= next_step:
            sim.step(0.05)
            next_step += 0.05

        if now >= next_status:
            next_status += STATUS_PERIOD_S
            status_seq += 1
            last_status = now

        if peer is not None and now >= next_telem:
            next_telem += TELEMETRY_PERIOD_S
            telem_seq = (telem_seq + 1) & 0xFFFFFFFF
            packet = pack(
                telemetry,
                sim.telemetry_fields(
                    loopback,
                    status_seq,
                    min(65535, int((now - last_status) * 1000)),
                    rx_crc_errors,
                ),
                seq=telem_seq,
            )
            sock.sendto(packet, peer)

        time.sleep(0.001)


if __name__ == "__main__":
    main()
