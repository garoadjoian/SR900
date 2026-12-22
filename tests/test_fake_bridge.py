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
        sim.command(1, 8, 3)
        run_for(sim, 25)
        self.assertGreater(sim.et, 140)
        self.assertGreater(sim.bt, 100)
        self.assertEqual(sim.state, 1)
        self.assertEqual(sim.heat, 8)
        self.assertEqual(sim.fan, 3)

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
        sim.command(2, 7, 6)
        run_for(sim, 20)
        self.assertEqual(sim.heat, 0)
        self.assertEqual(sim.fan, 3)
        self.assertEqual(sim.state, 2)
        self.assertLess(sim.bt, hot_bt)

    def test_roast_and_cool_timers_end_the_cycle(self) -> None:
        sim = RoasterSim()
        sim.command(1, 7, 4, roast_min=1, cool_min=1)
        run_for(sim, 59)
        self.assertEqual(sim.state, 1)
        run_for(sim, 2)
        self.assertEqual(sim.state, 2)
        run_for(sim, 20)
        self.assertEqual(sim.state, 2)
        self.assertEqual(sim.fan, 3)
        run_for(sim, 41)
        self.assertNotEqual(sim.state, 2)


if __name__ == "__main__":
    unittest.main()
