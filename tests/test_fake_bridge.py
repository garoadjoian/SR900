"""The fake bridge should heat when heat rises and cool when fan rises."""

from __future__ import annotations

import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from tools.fake_bridge import RoasterSim


def run_for(sim: RoasterSim, seconds: float) -> None:
    steps = int(seconds / 0.05)
    for _ in range(steps):
        sim.step(0.05)


class FakeBridgeTests(unittest.TestCase):
    def test_heat_raises_temperature(self) -> None:
        sim = RoasterSim()
        sim.command(1, 6, 4)
        run_for(sim, 25)
        heat, fan = sim.reported_heat_fan()
        self.assertGreater(sim.et, 200)
        self.assertGreater(sim.bt, 160)
        self.assertGreater(sim.active, sim.bt)
        self.assertEqual(sim.state, 1)
        self.assertEqual(sim.heat, 6)
        self.assertEqual(sim.fan, 4)
        self.assertEqual(heat, 6)
        self.assertEqual(fan, 4)

    def test_high_fan_does_not_cancel_heat(self) -> None:
        sim = RoasterSim()
        sim.command(1, 6, 9)
        run_for(sim, 25)
        self.assertGreater(sim.et, 140)
        self.assertGreater(sim.bt, 120)
        self.assertEqual(sim.heat, 6)
        self.assertEqual(sim.fan, 9)

    def test_raising_fan_cools(self) -> None:
        sim = RoasterSim()
        sim.command(1, 8, 3)
        run_for(sim, 30)
        hot_bt = sim.bt
        hot_et = sim.et
        sim.command(1, 8, 9)
        run_for(sim, 25)
        self.assertLess(sim.bt, hot_bt)
        self.assertLess(sim.et, hot_et)
        self.assertEqual(sim.fan, 9)

    def test_cool_mode_drops_heat_and_temperature(self) -> None:
        sim = RoasterSim()
        sim.command(1, 7, 4)
        run_for(sim, 25)
        hot_bt = sim.bt
        sim.command(2, 7, 6, cool_fan=5)
        run_for(sim, 20)
        heat, fan = sim.reported_heat_fan()
        self.assertEqual(heat, 0)
        self.assertEqual(fan, 0)
        self.assertEqual(sim.state, 2)
        self.assertLess(sim.bt, hot_bt)
        self.assertGreater(sim.roast_time_s, 0)

    def test_roast_and_cool_timers_end_the_cycle(self) -> None:
        sim = RoasterSim()
        sim.command(1, 7, 4, roast_min=1, cool_min=1)
        run_for(sim, 59)
        self.assertEqual(sim.state, 1)
        run_for(sim, 2)
        self.assertEqual(sim.state, 2)
        heat, fan = sim.reported_heat_fan()
        self.assertEqual(heat, 0)
        self.assertEqual(fan, 0)
        self.assertGreater(sim.roast_time_s, 0)
        run_for(sim, 20)
        self.assertEqual(sim.state, 2)
        run_for(sim, 41)
        self.assertNotEqual(sim.state, 2)

    def test_auto_stop_starts_cooling_at_the_ceiling(self) -> None:
        sim = RoasterSim()
        sim.command(1, 9, 1, roast_min=15, auto_stop_code=6)
        run_for(sim, 2)
        self.assertEqual(sim.state, 1)
        sim.bt = 420
        sim.active = 422
        sim.step(0.05)
        self.assertEqual(sim.state, 2)
        self.assertGreaterEqual(sim.active, 410)

    def test_settings_ack_only_while_idle(self) -> None:
        sim = RoasterSim()
        sim.command(0, 0, 0, settings=68, settings_seq=0)
        run_for(sim, 0.3)
        self.assertEqual(sim.last_reply, (28 << 8) | 6)
        sim.command(1, 6, 3, settings=68, settings_seq=0)
        run_for(sim, 1)
        sim.command(1, 6, 3, settings=66, settings_seq=1)
        run_for(sim, 0.3)
        self.assertEqual(sim.last_reply, 34 << 8)

    def test_settings_timeout(self) -> None:
        sim = RoasterSim(settings_timeout=True)
        sim.command(0, 0, 0, settings=68, settings_seq=1)
        run_for(sim, 4.2)
        self.assertTrue(sim.fault_bits & (1 << 7))

    def test_invalid_settings_mask_sets_cmd_range(self) -> None:
        sim = RoasterSim()
        sim.command(0, 0, 0, settings=64, settings_seq=0)
        self.assertTrue(sim.fault_bits & (1 << 6))
        self.assertEqual(sim.settings, 68)

    def test_start_refusal_clears_when_a_later_roast_starts(self) -> None:
        sim = RoasterSim(refuse_start=True, start_base_f=191)
        sim.command(1, 6, 3)
        self.assertEqual(sim.state, 0)
        self.assertTrue(sim.event_bits & 1)
        self.assertEqual(sim.base_temp_f, 191)
        sim.refuse_start = False
        sim.command(0, 6, 3)
        sim.command(1, 6, 3)
        self.assertEqual(sim.state, 1)
        self.assertFalse(sim.event_bits & 1)
        self.assertEqual(sim.base_temp_f, -1)

    def test_stop_refusal_clears_when_idle(self) -> None:
        sim = RoasterSim(refuse_stop=True)
        sim.command(1, 6, 3)
        run_for(sim, 2)
        sim.command(3, 0, 0)
        self.assertTrue(sim.event_bits & 2)
        sim.refuse_stop = False
        sim.bt = 100
        sim.et = 110
        sim.command(0, 0, 0)
        sim.command(3, 0, 0)
        run_for(sim, 0.1)
        self.assertEqual(sim.state, 0)
        self.assertFalse(sim.event_bits & 2)

    def test_start_waits_until_cooling_finishes(self) -> None:
        sim = RoasterSim()
        sim.command(1, 6, 4, roast_min=1, cool_min=1)
        run_for(sim, 61)
        self.assertEqual(sim.state, 2)
        heat, fan = sim.reported_heat_fan()
        self.assertEqual(heat, 0)
        self.assertEqual(fan, 0)
        sim.command(1, 6, 4, roast_min=15, cool_min=1)
        run_for(sim, 70)
        heat, fan = sim.reported_heat_fan()
        self.assertEqual(sim.state, 1)
        self.assertEqual(heat, 6)
        self.assertEqual(fan, 4)
        self.assertGreater(sim.et, 180)

    def test_start_after_manual_cool_applies_heat_and_fan(self) -> None:
        sim = RoasterSim()
        sim.command(1, 8, 7, roast_min=15, cool_min=4)
        run_for(sim, 8)
        sim.command(2, 8, 7, roast_min=15, cool_min=4, cool_fan=3)
        run_for(sim, 6)
        self.assertEqual(sim.state, 2)
        heat, fan = sim.reported_heat_fan()
        self.assertEqual(heat, 0)
        self.assertEqual(fan, 0)
        sim.command(1, 8, 7, roast_min=15, cool_min=4, cool_fan=3)
        run_for(sim, 2)
        self.assertEqual(sim.cmd_heat, 8)
        self.assertEqual(sim.cmd_fan, 7)
        run_for(sim, 90)
        heat, fan = sim.reported_heat_fan()
        self.assertEqual(sim.state, 1)
        self.assertEqual(heat, 8)
        self.assertEqual(fan, 7)
        self.assertGreater(sim.et, 140)
        self.assertGreater(sim.bt, 100)

    def test_zero_crossing_stays_latched(self) -> None:
        sim = RoasterSim(zero_crossing=True)
        self.assertTrue(sim.event_bits & 4)
        self.assertTrue(sim.fault_bits & (1 << 8))
        sim.command(1, 5, 3)
        run_for(sim, 2)
        sim.command(2, 0, 3)
        run_for(sim, 2)
        self.assertTrue(sim.event_bits & 4)
        self.assertTrue(sim.fault_bits & (1 << 8))


if __name__ == "__main__":
    unittest.main()
