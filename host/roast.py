"""Host-side roast session metrics, crack markers, notes, and batch export."""

from __future__ import annotations

import csv
import io
import time
from typing import Any

DRYING_F_DEFAULT = 322
DEVELOPMENT_F_DEFAULT = 400
ROR_WINDOW_S_DEFAULT = 30.0
STATE_IDLE = 0
STATE_ROASTING = 1
STATE_COOLING = 2


class RoastSession:
    """Tracks one live roast from telemetry snapshots."""

    def __init__(
        self,
        drying_f: int = DRYING_F_DEFAULT,
        development_f: int = DEVELOPMENT_F_DEFAULT,
        ror_window_s: float = ROR_WINDOW_S_DEFAULT,
        events_path: Any = None,
    ) -> None:
        self.drying_f = drying_f
        self.development_f = development_f
        self.ror_window_s = ror_window_s
        self.notes = ""
        self.events_path = events_path
        self.fc_t: float | None = None
        self.sc_t: float | None = None
        self.fc_roast_s: int | None = None
        self.sc_roast_s: int | None = None
        self.roast_started_t: float | None = None
        self._samples: list[tuple[float, int, int]] = []
        self._slice: list[dict[str, Any]] = []
        self._events: list[dict[str, Any]] = []
        self._last_status_seq: int | None = None
        self._last_state: int | None = None
        self._ror: float | None = None
        if events_path is not None:
            with events_path.open("w", newline="", encoding="utf-8") as handle:
                writer = csv.writer(handle)
                writer.writerow(["t_ms", "event", "roast_time_s", "active_f", "bt_f", "et_f"])

    def update(self, now: float, channels: dict[str, int | None]) -> None:
        state = channels.get("roaster_state")
        status_seq = channels.get("status_seq")
        if state == STATE_ROASTING and self._last_state != STATE_ROASTING:
            self._begin_roast(now)
        self._last_state = state if isinstance(state, int) else self._last_state

        if isinstance(status_seq, int) and status_seq != self._last_status_seq:
            self._last_status_seq = status_seq
            active = channels.get("active_f")
            roast_s = channels.get("roast_time_s")
            if isinstance(active, int) and active >= 0:
                roast_time = roast_s if isinstance(roast_s, int) else 0
                self._samples.append((now, active, roast_time))
                self._trim_samples(now)
                self._ror = self._compute_ror()
            self._slice.append({"t": now, "channels": dict(channels)})

    def mark(self, kind: str, now: float, channels: dict[str, int | None]) -> dict[str, Any]:
        if kind not in {"fc", "sc"}:
            raise ValueError("event must be fc or sc")
        roast_s = channels.get("roast_time_s")
        roast_time = roast_s if isinstance(roast_s, int) else 0
        if kind == "fc":
            self.fc_t = now
            self.fc_roast_s = roast_time
        else:
            self.sc_t = now
            self.sc_roast_s = roast_time
        event = {
            "t": now,
            "event": kind,
            "roast_time_s": roast_time,
            "active_f": channels.get("active_f"),
            "bt_f": channels.get("bt_f"),
            "et_f": channels.get("et_f"),
        }
        for index, existing in enumerate(self._events):
            if existing.get("event") == kind:
                self._events[index] = event
                break
        else:
            self._events.append(event)
        self._write_events()
        return event

    def set_notes(self, text: str) -> None:
        self.notes = text

    def metrics(self, channels: dict[str, int | None] | None = None) -> dict[str, Any]:
        channels = channels or {}
        roast_s = channels.get("roast_time_s")
        roast_time = roast_s if isinstance(roast_s, int) else 0
        return {
            "ror_f_per_min": self._ror,
            "dtr_pct": self._dtr(roast_time),
            "phase": self._phase(channels),
            "fc_t": self.fc_t,
            "sc_t": self.sc_t,
            "fc_roast_s": self.fc_roast_s,
            "sc_roast_s": self.sc_roast_s,
            "roast_started_t": self.roast_started_t,
            "notes": self.notes,
            "drying_f": self.drying_f,
            "development_f": self.development_f,
            "ror_window_s": self.ror_window_s,
            "events": list(self._events),
        }

    def export(self, channels: dict[str, int | None] | None = None) -> dict[str, Any]:
        summary = self.metrics(channels)
        summary["exported_at"] = time.time()
        return {"summary": summary, "csv": self._csv_slice()}

    def _begin_roast(self, now: float) -> None:
        self.roast_started_t = now
        self.fc_t = None
        self.sc_t = None
        self.fc_roast_s = None
        self.sc_roast_s = None
        self._samples = []
        self._slice = []
        self._events = []
        self._ror = None

    def _trim_samples(self, now: float) -> None:
        cutoff = now - max(self.ror_window_s * 2.0, self.ror_window_s + 5.0)
        self._samples = [sample for sample in self._samples if sample[0] >= cutoff]

    def _compute_ror(self) -> float | None:
        if len(self._samples) < 2:
            return None
        latest_t, latest_f, _ = self._samples[-1]
        target = latest_t - self.ror_window_s
        earlier = None
        for sample in self._samples:
            if sample[0] <= target:
                earlier = sample
            else:
                break
        if earlier is None:
            earlier = self._samples[0]
        dt = latest_t - earlier[0]
        if dt < 1.0:
            return None
        return (latest_f - earlier[1]) / dt * 60.0

    def _dtr(self, roast_time: int) -> float | None:
        if self.fc_roast_s is None or roast_time <= 0:
            return None
        development = max(0, roast_time - self.fc_roast_s)
        return development / roast_time * 100.0

    def _phase(self, channels: dict[str, int | None]) -> str:
        state = channels.get("roaster_state")
        if state == STATE_COOLING:
            return "cooling"
        if state != STATE_ROASTING:
            return "idle"
        active = channels.get("active_f")
        if isinstance(active, int) and active >= self.development_f:
            return "development"
        if isinstance(active, int) and active >= self.drying_f:
            return "maillard"
        return "drying"

    def _write_events(self) -> None:
        if self.events_path is None:
            return
        with self.events_path.open("w", newline="", encoding="utf-8") as handle:
            writer = csv.writer(handle)
            writer.writerow(["t_ms", "event", "roast_time_s", "active_f", "bt_f", "et_f"])
            for event in self._events:
                writer.writerow(
                    [
                        int(float(event["t"]) * 1000),
                        event["event"],
                        event["roast_time_s"],
                        "" if event["active_f"] is None else event["active_f"],
                        "" if event["bt_f"] is None else event["bt_f"],
                        "" if event["et_f"] is None else event["et_f"],
                    ]
                )

    def _csv_slice(self) -> str:
        if not self._slice:
            return ""
        names = list(self._slice[0]["channels"].keys())
        buf = io.StringIO()
        writer = csv.writer(buf)
        writer.writerow(["t", *names])
        for row in self._slice:
            channels = row["channels"]
            writer.writerow([row["t"], *["" if channels.get(name) is None else channels.get(name) for name in names]])
        for event in self._events:
            writer.writerow(
                [
                    event["t"],
                    f"event:{event['event']}",
                    event["roast_time_s"],
                    event.get("active_f", ""),
                    event.get("bt_f", ""),
                    event.get("et_f", ""),
                ]
            )
        return buf.getvalue()
