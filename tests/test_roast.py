"""Host roast metrics, crack markers, and export."""

from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from host.roast import RoastSession


def channels(**overrides: int | None) -> dict[str, int | None]:
    values: dict[str, int | None] = {
        "roaster_state": 1,
        "status_seq": 1,
        "active_f": 280,
        "bt_f": 278,
        "et_f": 300,
        "roast_time_s": 60,
    }
    values.update(overrides)
    return values


class RoastSessionTests(unittest.TestCase):
    def test_phase_drying_then_maillard_then_development(self) -> None:
        roast = RoastSession()
        roast.update(1.0, channels(active_f=250, status_seq=1))
        self.assertEqual(roast.metrics(channels(active_f=250))["phase"], "drying")
        roast.update(2.0, channels(active_f=310, status_seq=2, roast_time_s=90))
        self.assertEqual(roast.metrics(channels(active_f=310, roast_time_s=90))["phase"], "drying")
        roast.update(3.0, channels(active_f=330, status_seq=3, roast_time_s=120))
        self.assertEqual(roast.metrics(channels(active_f=330, roast_time_s=120))["phase"], "maillard")
        roast.update(4.0, channels(active_f=390, status_seq=4, roast_time_s=180))
        self.assertEqual(roast.metrics(channels(active_f=390, roast_time_s=180))["phase"], "maillard")
        roast.update(5.0, channels(active_f=400, status_seq=5, roast_time_s=200))
        self.assertEqual(roast.metrics(channels(active_f=400, roast_time_s=200))["phase"], "development")
        self.assertEqual(roast.metrics()["roast_started_t"], 1.0)

    def test_ror_uses_active_temp_over_the_window(self) -> None:
        roast = RoastSession(ror_window_s=30)
        roast.update(0.0, channels(roaster_state=1, status_seq=1, active_f=300, roast_time_s=0))
        roast.update(30.0, channels(roaster_state=1, status_seq=2, active_f=330, roast_time_s=30))
        ror = roast.metrics()["ror_f_per_min"]
        self.assertIsNotNone(ror)
        self.assertAlmostEqual(ror or 0.0, 60.0, places=5)

    def test_dtr_after_first_crack(self) -> None:
        roast = RoastSession()
        roast.update(1.0, channels(status_seq=1, roast_time_s=100))
        roast.mark("fc", 2.0, channels(roast_time_s=100))
        dtr = roast.metrics(channels(roast_time_s=200))["dtr_pct"]
        self.assertAlmostEqual(dtr or 0.0, 50.0, places=5)

    def test_export_includes_notes_events_and_csv(self) -> None:
        roast = RoastSession()
        roast.update(1.0, channels(status_seq=1))
        roast.mark("fc", 2.0, channels(roast_time_s=120))
        roast.set_notes("washed Ethiopia")
        payload = roast.export(channels(roast_time_s=180))
        self.assertEqual(payload["summary"]["notes"], "washed Ethiopia")
        self.assertEqual(payload["summary"]["events"][0]["event"], "fc")
        self.assertIn("active_f", payload["csv"])
        self.assertIn("event:fc", payload["csv"])

    def test_event_rows_are_written_beside_the_channel_log(self) -> None:
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "roast.csv.events.csv"
            roast = RoastSession(events_path=path)
            roast.mark("sc", 5.0, channels(roast_time_s=240, active_f=430))
            lines = path.read_text(encoding="utf-8").splitlines()
            self.assertEqual(lines[0], "t_ms,event,roast_time_s,active_f,bt_f,et_f")
            self.assertIn("sc", lines[1])

    def test_remarking_replaces_the_previous_crack(self) -> None:
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "roast.csv.events.csv"
            roast = RoastSession(events_path=path)
            roast.mark("fc", 2.0, channels(roast_time_s=120, active_f=390))
            roast.mark("sc", 3.0, channels(roast_time_s=180, active_f=420))
            roast.mark("fc", 4.0, channels(roast_time_s=200, active_f=400))
            metrics = roast.metrics(channels(roast_time_s=220))
            self.assertEqual(metrics["fc_roast_s"], 200)
            self.assertEqual(metrics["sc_roast_s"], 180)
            self.assertEqual([event["event"] for event in metrics["events"]], ["fc", "sc"])
            self.assertEqual(metrics["events"][0]["t"], 4.0)
            self.assertAlmostEqual(metrics["dtr_pct"] or 0.0, (220 - 200) / 220 * 100.0, places=5)
            lines = path.read_text(encoding="utf-8").splitlines()
            self.assertEqual(len(lines), 3)
            self.assertIn("fc", lines[1])
            self.assertIn("200", lines[1])
            self.assertIn("sc", lines[2])


if __name__ == "__main__":
    unittest.main()
