import { useEffect, useMemo, useRef, useState } from "react";
import { Editor } from "./Editor";
import { formatValue, unitFor } from "./format";
import { Plot, type PlotAxis, type PlotMarker, type PlotSeries } from "./Plot";
import {
  DEFAULT_PLOTTED,
  MAX_AXES,
  MAX_PLOTS,
  PROJECTION_SERIES,
  PROJECTION_STROKE,
  ROR_SERIES,
  TARGET_SERIES,
  TARGET_STROKE,
  activePhaseLabel,
  latestRoastWindow,
  phaseBands,
  phaseDurations,
  plotSamples as cleanPlotSamples,
  profileTargetPoints,
  roastIsActive,
  roastMarkers,
  roastProjection,
  type PhaseDurations,
  type TargetPoint,
} from "./roastPlot";
import type { Channel, ChannelValues, RoastMetrics, Sample } from "./types";

const AUTO_STOP_OPTIONS = [
  { value: 0, label: "Off" },
  { value: 6, label: "410 °F" },
  { value: 7, label: "420 °F" },
  { value: 8, label: "430 °F" },
  { value: 9, label: "440 °F" },
  { value: 16, label: "450 °F" },
  { value: 17, label: "470 °F" },
];

const HIDDEN_COMMANDS = new Set(["settings.cmd", "settings_seq.cmd", "flags.cmd"]);
const SETUP_COMMANDS = new Set([
  "mode.cmd",
  "heat.cmd",
  "fan.cmd",
  "roast_min.cmd",
  "cool_min.cmd",
  "auto_stop_code.cmd",
  "cool_fan.cmd",
]);
const MCU_STALE_MS = 2000;

const HIDDEN_TELEMETRY = new Set([
  "base_temp_f",
  "last_reply",
  "fw_major",
  "fw_minor",
  "fw_patch",
  "ble_chip",
  "thermistor_flag",
  "phone_connected",
]);

const EMPTY_METRICS: RoastMetrics = {
  ror_f_per_min: null,
  dtr_pct: null,
  phase: "idle",
  fc_t: null,
  sc_t: null,
  fc_roast_s: null,
  sc_roast_s: null,
  roast_started_t: null,
  notes: "",
  drying_f: 322,
  ror_window_s: 30,
  events: [],
};

export default function App() {
  const [catalog, setCatalog] = useState<Channel[]>([]);
  const [values, setValues] = useState<ChannelValues>({});
  const [query, setQuery] = useState("");
  const [pinned, setPinned] = useState<string[]>(["active_f", "bt_f", "et_f", "heat", "fan"]);
  const [plotted, setPlotted] = useState<PlotSeries[]>(DEFAULT_PLOTTED);
  const [roastOriginMs, setRoastOriginMs] = useState<number | null>(null);
  const [roastSamples, setRoastSamples] = useState<Sample[]>([]);
  const [plotFrozen, setPlotFrozen] = useState(false);
  const [sessionActive, setSessionActive] = useState(false);
  const [frozenPhaseTimes, setFrozenPhaseTimes] = useState<PhaseDurations | null>(null);
  const [frozenCrackNowMs, setFrozenCrackNowMs] = useState<number | null>(null);
  const [mcuStatus, setMcuStatus] = useState("waiting");
  const [telemetryAgeMs, setTelemetryAgeMs] = useState<number | null>(null);
  const [lastSnapshotMs, setLastSnapshotMs] = useState<number | null>(null);
  const [editing, setEditing] = useState<Channel | null>(null);
  const [editError, setEditError] = useState("");
  const [metrics, setMetrics] = useState<RoastMetrics>(EMPTY_METRICS);
  const [roastMin, setRoastMin] = useState(15);
  const [coolMin, setCoolMin] = useState(4);
  const [heat, setHeat] = useState(5);
  const [fan, setFan] = useState(4);
  const [autoStop, setAutoStop] = useState(0);
  const [coolFan, setCoolFan] = useState(3);
  const [profileStatus, setProfileStatus] = useState("Loading default profile…");
  const [profileDrag, setProfileDrag] = useState(false);
  const [activeProfileName, setActiveProfileName] = useState<string | null>(null);
  const [activeProfilePoints, setActiveProfilePoints] = useState<TargetPoint[]>([]);
  const [nowMs, setNowMs] = useState(() => Date.now());
  const socketRef = useRef<WebSocket | null>(null);
  const sessionActiveRef = useRef(false);
  const plotFrozenRef = useRef(false);
  const lastRoasterState = useRef<number | null>(null);
  const setupSeededRef = useRef(false);
  const uploadedProfileRef = useRef(false);
  sessionActiveRef.current = sessionActive;
  plotFrozenRef.current = plotFrozen;

  useEffect(() => {
    const timer = window.setInterval(() => setNowMs(Date.now()), 250);
    return () => window.clearInterval(timer);
  }, []);

  useEffect(() => {
    let cancelled = false;
    fetch("/profiles/default")
      .then(async (response) => {
        const payload = (await response.json()) as {
          error?: string;
          name?: string;
          placeholder_points?: boolean;
          points?: unknown;
        };
        if (cancelled || uploadedProfileRef.current) return;
        if (!response.ok) {
          setProfileStatus(payload.error ?? "default profile is missing");
          return;
        }
        setActiveProfileName(payload.name ?? "SR900 default");
        setActiveProfilePoints(profileTargetPoints(payload));
        setProfileStatus(
          payload.placeholder_points
            ? `Using ${payload.name ?? "SR900 default"}. Target-line points are placeholders. Upload a JSON profile to override.`
            : `Using ${payload.name ?? "SR900 default"}. Upload a JSON profile to override.`,
        );
      })
      .catch(() => {
        if (!cancelled) setProfileStatus("default profile could not be loaded");
      });
    return () => {
      cancelled = true;
    };
  }, []);

  useEffect(() => {
    if (telemetryAgeMs == null || lastSnapshotMs == null) {
      setMcuStatus("waiting");
      return;
    }
    const age = telemetryAgeMs + Math.max(0, nowMs - lastSnapshotMs);
    setMcuStatus(age <= MCU_STALE_MS ? "live" : "offline");
  }, [nowMs, telemetryAgeMs, lastSnapshotMs]);

  const byName = useMemo(
    () => Object.fromEntries(catalog.map((channel) => [channel.name, channel])),
    [catalog],
  );

  useEffect(() => {
    let closed = false;
    let retry: number | undefined;

    const connect = () => {
      const protocol = location.protocol === "https:" ? "wss" : "ws";
      const socket = new WebSocket(`${protocol}://${location.host}/ws`);
      socketRef.current = socket;
      setMcuStatus("waiting");
      socket.addEventListener("message", (event) => {
        const message = JSON.parse(event.data) as {
          type: string;
          channels?: Channel[] | ChannelValues;
          samples?: { t?: number; channels?: ChannelValues }[];
          origin?: number;
          t?: number;
          message?: string;
          channel?: string;
          metrics?: RoastMetrics;
          summary?: RoastMetrics;
          csv?: string;
          telemetry_age_ms?: number | null;
        };
        if (message.type === "catalog" && Array.isArray(message.channels)) {
          setCatalog(message.channels);
        } else if (message.type === "ok") {
          setEditError("");
          setEditing((current) => (current && current.name === message.channel ? null : current));
        } else if (message.type === "history") {
          const samples = (message.samples ?? [])
            .filter((sample) => sample.channels && typeof sample.t === "number")
            .map((sample) => ({ t: (sample.t as number) * 1000, channels: sample.channels as ChannelValues }));
          const window = latestRoastWindow(samples, null);
          if (window) {
            sessionActiveRef.current = !window.frozen;
            plotFrozenRef.current = window.frozen;
            setRoastOriginMs(window.originMs);
            setRoastSamples(window.samples);
            setPlotFrozen(window.frozen);
            setSessionActive(!window.frozen);
            setFrozenCrackNowMs(window.frozen ? Date.now() : null);
          }
        } else if (message.type === "snapshot" && message.channels && !Array.isArray(message.channels)) {
          const channels = message.channels;
          const t = (message.t ?? Date.now() / 1000) * 1000;
          setValues(channels);
          if (!setupSeededRef.current) {
            setupSeededRef.current = true;
            const cmdHeat = channels["heat.cmd"];
            const cmdFan = channels["fan.cmd"];
            if (typeof cmdHeat === "number" && typeof cmdFan === "number" && (cmdHeat !== 0 || cmdFan !== 0)) {
              setHeat(cmdHeat);
              setFan(cmdFan);
            }
          }
          if (message.metrics) {
            setMetrics(message.metrics);
          }
          const state = channels.roaster_state;
          const sample = { t, channels };
          if (roastIsActive(state) && !sessionActiveRef.current && !plotFrozenRef.current) {
            sessionActiveRef.current = true;
            plotFrozenRef.current = false;
            setRoastOriginMs(t);
            setRoastSamples([sample]);
            setPlotFrozen(false);
            setSessionActive(true);
            setFrozenPhaseTimes(null);
            setFrozenCrackNowMs(null);
          } else if (sessionActiveRef.current && !plotFrozenRef.current) {
            setRoastSamples((current) => {
              if (current.length > 0 && t <= current[current.length - 1].t) return current;
              return [...current, sample];
            });
            if (state === 0 && roastIsActive(lastRoasterState.current)) {
              setPlotFrozen(true);
              setSessionActive(false);
              setFrozenCrackNowMs((current) => current ?? Date.now());
            }
            if (state === 2) {
              setFrozenCrackNowMs((current) => current ?? Date.now());
            }
          }
          if (typeof state === "number") lastRoasterState.current = state;
          const receivedAt = Date.now();
          setLastSnapshotMs(receivedAt);
          setTelemetryAgeMs(typeof message.telemetry_age_ms === "number" ? message.telemetry_age_ms : null);
        } else if (message.type === "export" && message.summary) {
          downloadExport(message.summary, message.csv ?? "");
        } else if (message.type === "error") {
          setEditError(message.message ?? "command rejected");
        }
      });
      socket.addEventListener("close", () => {
        if (closed) return;
        setMcuStatus("offline");
        retry = window.setTimeout(connect, 1000);
      });
    };

    connect();
    return () => {
      closed = true;
      if (retry) window.clearTimeout(retry);
      socketRef.current?.close();
    };
  }, []);

  const filtered = catalog.filter((channel) =>
    channel.name.toLowerCase().includes(query.trim().toLowerCase()),
  );
  const extraCommands = catalog.filter(
    (channel) => channel.writable && !HIDDEN_COMMANDS.has(channel.name) && !SETUP_COMMANDS.has(channel.name),
  );
  const telemetry = filtered.filter((channel) => !channel.writable && !HIDDEN_TELEMETRY.has(channel.name));

  function toggle(list: string[], name: string): string[] {
    return list.includes(name) ? list.filter((item) => item !== name) : [...list, name];
  }

  function togglePlot(name: string) {
    setPlotted((current) => {
      if (current.some((item) => item.name === name)) {
        return current.filter((item) => item.name !== name);
      }
      return [...current, { name, axis: 0, plot: 0 }];
    });
  }

  function cyclePlot(name: string) {
    setPlotted((current) =>
      current.map((item) =>
        item.name === name ? { ...item, plot: (item.plot + 1) % MAX_PLOTS } : item,
      ),
    );
  }

  function cycleAxis(name: string) {
    setPlotted((current) =>
      current.map((item) =>
        item.name === name ? { ...item, axis: ((item.axis + 1) % MAX_AXES) as PlotAxis } : item,
      ),
    );
  }

  const plottedOf = (name: string) => plotted.find((item) => item.name === name) ?? null;

  async function uploadProfile(file: File | undefined) {
    if (!file) return;
    try {
      const payload = JSON.parse(await file.text()) as unknown;
      const response = await fetch("/profiles", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify(payload),
      });
      const result = (await response.json()) as { error?: string; name?: string; file?: string };
      if (!response.ok) {
        setProfileStatus(result.error ?? "profile upload failed");
        return;
      }
      uploadedProfileRef.current = true;
      setActiveProfileName(result.name ?? file.name);
      setActiveProfilePoints(profileTargetPoints(payload));
      setProfileStatus(`Using uploaded profile ${result.name ?? file.name}.`);
    } catch {
      setProfileStatus("profile must be JSON");
    }
  }

  function send(payload: object) {
    if (socketRef.current?.readyState !== WebSocket.OPEN) {
      setEditError("dashboard is offline");
      return;
    }
    socketRef.current.send(JSON.stringify(payload));
  }

  function setChannel(channel: string, value: number) {
    send({ type: "set", channel, value });
  }

  function applyEdit(value: number) {
    if (!editing) return;
    const problem = editProblem(editing, value);
    if (problem) {
      setEditError(problem);
      return;
    }
    if (socketRef.current?.readyState !== WebSocket.OPEN) {
      setEditError("dashboard is offline");
      return;
    }
    setEditError("");
    socketRef.current.send(JSON.stringify({ type: "set", channel: editing.name, value }));
  }

  function applySetup() {
    setChannel("roast_min.cmd", roastMin);
    setChannel("cool_min.cmd", coolMin);
    setChannel("heat.cmd", heat);
    setChannel("fan.cmd", fan);
    setChannel("auto_stop_code.cmd", autoStop);
    setChannel("cool_fan.cmd", coolFan);
  }

  function nudgeLevel(channel: "heat.cmd" | "fan.cmd", delta: number, setLocal: (value: number) => void) {
    const current = typeof values[channel] === "number" ? (values[channel] as number) : channel === "heat.cmd" ? heat : fan;
    const next = Math.min(9, Math.max(0, current + delta));
    setLocal(next);
    setChannel(channel, next);
  }

  function beginPlotSession() {
    const now = Date.now();
    sessionActiveRef.current = true;
    plotFrozenRef.current = false;
    setRoastOriginMs(now);
    setRoastSamples(values.active_f == null ? [] : [{ t: now, channels: values }]);
    setPlotFrozen(false);
    setSessionActive(true);
    setFrozenPhaseTimes(null);
    setFrozenCrackNowMs(null);
  }

  function freezePhaseCounters() {
    setFrozenPhaseTimes((current) => current ?? phaseDurations(plotSamples, Date.now(), true));
  }

  function freezeCrackClocks() {
    setFrozenCrackNowMs((current) => current ?? Date.now());
  }

  function markCrack(event: "fc" | "sc") {
    if (values.roaster_state !== 1) return;
    send({ type: "mark", event });
  }

  function startRoast() {
    applySetup();
    beginPlotSession();
    const retry = (values["mode.cmd"] ?? 0) === 1 && ((values.event_bits ?? 0) & 1) !== 0;
    if (retry) {
      setChannel("mode.cmd", 0);
      window.setTimeout(() => setChannel("mode.cmd", 1), 80);
      return;
    }
    setChannel("mode.cmd", 1);
  }

  function coolRoast() {
    freezePhaseCounters();
    freezeCrackClocks();
    setChannel("mode.cmd", 2);
  }

  function stopRoast() {
    freezePhaseCounters();
    freezeCrackClocks();
    setChannel("mode.cmd", 3);
    sessionActiveRef.current = false;
    plotFrozenRef.current = true;
    setPlotFrozen(true);
    setSessionActive(false);
  }

  const latency = values.control_loopback_latency_cycles;
  const mode = formatValue(byName["mode.cmd"], values["mode.cmd"]);
  const warnings = warningLines(values);
  const roastSamplesRef = useRef(roastSamples);
  roastSamplesRef.current = roastSamples;
  const [plotRoastSamples, setPlotRoastSamples] = useState<Sample[]>([]);
  useEffect(() => {
    setPlotRoastSamples(roastSamplesRef.current);
    const timer = window.setInterval(() => {
      setPlotRoastSamples(roastSamplesRef.current);
    }, 200);
    return () => window.clearInterval(timer);
  }, [roastOriginMs, plotFrozen, sessionActive]);
  const plotSamples = useMemo(
    () => (roastOriginMs == null ? [] : cleanPlotSamples(plotRoastSamples, metrics.ror_window_s || 30)),
    [plotRoastSamples, roastOriginMs, metrics.ror_window_s],
  );
  const markers: PlotMarker[] = useMemo(
    () => (roastOriginMs == null ? [] : roastMarkers(roastOriginMs, roastSamples, metrics.events)),
    [roastOriginMs, roastSamples, metrics.events],
  );
  const latestBeanF = useMemo(() => {
    for (let index = plotSamples.length - 1; index >= 0; index -= 1) {
      const active = plotSamples[index].channels.active_f;
      if (typeof active === "number" && active >= 0) return active;
      const bean = plotSamples[index].channels.bt_f;
      if (typeof bean === "number") return bean;
    }
    return null;
  }, [plotSamples]);
  const mainPhaseBands = useMemo(() => phaseBands(activePhaseLabel(latestBeanF)), [latestBeanF]);
  const livePhaseTimes = useMemo(
    () => phaseDurations(plotSamples, nowMs, sessionActive && !plotFrozen),
    [plotSamples, nowMs, sessionActive, plotFrozen],
  );
  const phaseTimes = frozenPhaseTimes ?? livePhaseTimes;

  useEffect(() => {
    if (frozenPhaseTimes != null || roastOriginMs == null) return;
    if (values.roaster_state === 2 || plotFrozen) {
      setFrozenPhaseTimes(phaseDurations(plotSamples, Date.now(), sessionActive && !plotFrozen));
    }
  }, [frozenPhaseTimes, roastOriginMs, values.roaster_state, plotFrozen, plotSamples]);
  useEffect(() => {
    if (values.roaster_state === 1) {
      setFrozenCrackNowMs(null);
      return;
    }
    if (metrics.fc_t != null || metrics.sc_t != null || values.roaster_state === 2 || plotFrozen) {
      setFrozenCrackNowMs((current) => current ?? Date.now());
    }
  }, [metrics.fc_t, metrics.sc_t, values.roaster_state, plotFrozen]);
  const roastRunning = values.roaster_state === 1;
  const crackNowMs = roastRunning ? nowMs : (frozenCrackNowMs ?? nowMs);
  const plotCaption = plotFrozen ? "Frozen roast snapshot" : sessionActive ? "Roast from start" : "Waiting for Start";
  const assignedPlots = useMemo(
    () =>
      Array.from({ length: MAX_PLOTS }, (_, plot) =>
        plotted.filter((item) => item.plot === plot),
      ),
    [plotted],
  );
  const beanAxis = (assignedPlots[0].find((item) => item.name === "active_f")?.axis ?? 0) as PlotAxis;
  const projectionPoints = useMemo(
    () => roastProjection(plotSamples, roastOriginMs, sessionActive && !plotFrozen),
    [plotSamples, roastOriginMs, sessionActive, plotFrozen],
  );
  const visiblePlots = useMemo(
    () =>
      assignedPlots
        .map((series, plot) =>
          plot === 0
            ? [
                { name: ROR_SERIES, axis: 0 as PlotAxis, plot: 0, dash: true },
                ...(activeProfilePoints.length > 0
                  ? [{ name: TARGET_SERIES, axis: beanAxis, plot: 0, dash: true }]
                  : []),
                ...(projectionPoints.length > 0
                  ? [{ name: PROJECTION_SERIES, axis: beanAxis, plot: 0, dash: true }]
                  : []),
                ...series,
              ]
            : series,
        )
        .filter((series, plot) => plot === 0 || series.length > 0),
    [assignedPlots, activeProfilePoints.length, beanAxis, projectionPoints.length],
  );

  return (
    <div className="shell">
      <div className="aurora" aria-hidden="true" />
      <header className="topbar">
        <div className="brand">
          <span className="logo">SR</span>
          <div>
            <strong>SR900</strong>
            <span>Roast console</span>
          </div>
        </div>
        <div className="top-metrics">
          <Metric label="SR900 mode" value={mode} unit="" />
          <Metric label="Latency" value={latency == null ? "—" : String(latency)} unit="cyc" />
          <span className={`pill ${mcuStatus}`}>
            <i />
            {mcuStatus}
          </span>
        </div>
      </header>

      <div id="warnings" className={warnings.length ? "warnings" : "warnings"} hidden={warnings.length === 0}>
        {warnings.map((line) => (
          <p key={line.text} className={line.severe ? "warning-severe" : undefined}>
            {line.text}
          </p>
        ))}
      </div>

      <section className="control-grid">
        <article className="panel">
          <h2>Roast setup</h2>
          <div className="setup-grid">
            <NumberField
              label="Max roast min"
              value={roastMin}
              min={0}
              max={15}
              onChange={setRoastMin}
            />
            <NumberField
              label="Cool min"
              value={coolMin}
              min={0}
              max={15}
              onChange={setCoolMin}
            />
            <NumberField
              label="Heat"
              value={heat}
              min={0}
              max={9}
              onChange={setHeat}
            />
            <NumberField
              label="Fan"
              value={fan}
              min={0}
              max={9}
              onChange={setFan}
            />
            <NumberField
              label="Cool fan"
              value={coolFan}
              min={0}
              max={9}
              onChange={setCoolFan}
            />
            <label>
              Auto-Stop ceiling
              <select value={autoStop} onChange={(event) => setAutoStop(Number(event.target.value))}>
                {AUTO_STOP_OPTIONS.map((option) => (
                  <option key={option.value} value={option.value}>
                    {option.label}
                  </option>
                ))}
              </select>
            </label>
          </div>
          <p className="hint">Set enough roast time to reach the target. Auto-Stop is the hardware failsafe ceiling.</p>
          <div className="panel-actions">
            <button type="button" className="ghost" onClick={applySetup}>
              Apply setup
            </button>
          </div>
          {extraCommands.length > 0 ? (
            <details className="more-commands">
              <summary>More commands</summary>
              <ChannelGroup
                title=""
                channels={extraCommands}
                values={values}
                pinned={pinned}
                plottedOf={plottedOf}
                onOpen={(channel) => {
                  setEditError("");
                  setEditing(channel);
                }}
                onPin={(name) => setPinned((current) => toggle(current, name))}
                onPlot={togglePlot}
                onCyclePlot={cyclePlot}
                onCycleAxis={cycleAxis}
              />
            </details>
          ) : null}
        </article>

        <article className="panel metrics-panel">
          <h2>Roast metrics</h2>
          <div className="metric-row">
            <Metric label="RoR" value={metrics.ror_f_per_min == null ? "—" : metrics.ror_f_per_min.toFixed(1)} unit="°F/min" />
            <Metric label="DTR" value={metrics.dtr_pct == null ? "—" : metrics.dtr_pct.toFixed(1)} unit="%" />
            <Metric label="FC" value={metrics.fc_roast_s == null ? "—" : String(metrics.fc_roast_s)} unit="s" />
            <Metric label="SC" value={metrics.sc_roast_s == null ? "—" : String(metrics.sc_roast_s)} unit="s" />
          </div>
          <div className="crack-clocks">
            <CrackClock label="★ First crack" startedAt={metrics.fc_t} nowMs={crackNowMs} />
            <CrackClock label="★ Second crack" startedAt={metrics.sc_t} nowMs={crackNowMs} />
          </div>
          <div className="phase-clocks">
            <PhaseClock label="Drying" seconds={phaseTimes.drying} active={phaseTimes.active === "DRYING"} />
            <PhaseClock label="Maillard" seconds={phaseTimes.maillard} active={phaseTimes.active === "MAILLARD"} />
            <PhaseClock label="Development" seconds={phaseTimes.development} active={phaseTimes.active === "DEVELOPMENT"} />
          </div>
          <div className="panel-actions">
            <button type="button" className="ghost" disabled={!roastRunning} onClick={() => markCrack("fc")}>
              {metrics.fc_t == null ? "First crack" : "Reset first crack"}
            </button>
            <button type="button" className="ghost" disabled={!roastRunning} onClick={() => markCrack("sc")}>
              {metrics.sc_t == null ? "Second crack" : "Reset second crack"}
            </button>
            <button type="button" className="primary" onClick={() => send({ type: "export" })}>
              Export
            </button>
          </div>
        </article>
      </section>

      <section className="live-adjust" aria-label="Live heat and fan">
        <div className="panel-actions roast-controls">
          <button type="button" className="primary" onClick={startRoast}>
            Start
          </button>
          <button type="button" className="ghost" onClick={coolRoast}>
            Cool
          </button>
          <button type="button" className="ghost" onClick={stopRoast}>
            Stop
          </button>
        </div>
        <div className="live-steppers">
          <LiveStepper
            kind="heat"
            label="Heat"
            value={typeof values["heat.cmd"] === "number" ? values["heat.cmd"] : heat}
            onNudge={(delta) => nudgeLevel("heat.cmd", delta, setHeat)}
          />
          <LiveStepper
            kind="fan"
            label="Fan"
            value={typeof values["fan.cmd"] === "number" ? values["fan.cmd"] : fan}
            onNudge={(delta) => nudgeLevel("fan.cmd", delta, setFan)}
          />
        </div>
      </section>

      <div className="workspace">
        <aside className="rail">
          <label className="search">
            <span>Channels</span>
            <input
              id="search"
              value={query}
              onChange={(event) => setQuery(event.target.value)}
              placeholder="Search channels"
              autoComplete="off"
            />
          </label>
          <ChannelGroup
            title="Telemetry"
            channels={telemetry}
            values={values}
            pinned={pinned}
            plottedOf={plottedOf}
            onOpen={(channel) => setPinned((current) => toggle(current, channel.name))}
            onPin={(name) => setPinned((current) => toggle(current, name))}
            onPlot={togglePlot}
            onCyclePlot={cyclePlot}
            onCycleAxis={cycleAxis}
          />
        </aside>

        <main className="stage">
          <section className="tiles">
            {pinned.map((name) => {
              const channel = byName[name];
              return (
                <article key={name} className="tile">
                  <p>{name.replaceAll("_", "_\u200b")}</p>
                  <strong>
                    {formatValue(channel, values[name])}
                    {unitFor(name) ? <small>{unitFor(name)}</small> : null}
                  </strong>
                </article>
              );
            })}
          </section>
          <section
            className={profileDrag ? "profile-drop on" : "profile-drop"}
            onDragOver={(event) => {
              event.preventDefault();
              setProfileDrag(true);
            }}
            onDragLeave={() => setProfileDrag(false)}
            onDrop={(event) => {
              event.preventDefault();
              setProfileDrag(false);
              void uploadProfile(event.dataTransfer.files[0]);
            }}
          >
            <div>
              <h2>{activeProfileName ? `Target profile · ${activeProfileName}` : "Target profile"}</h2>
              <p>{profileStatus}</p>
            </div>
            <label className="profile-pick">
              Upload profile
              <input
                type="file"
                accept="application/json,.json"
                onChange={(event) => {
                  void uploadProfile(event.target.files?.[0]);
                  event.target.value = "";
                }}
              />
            </label>
          </section>
          {visiblePlots.map((series, index) => {
            const plotIndex = series.find((item) => item.name !== ROR_SERIES)?.plot ?? 0;
            return (
              <section className="plot-card" key={plotIndex}>
                <div className="plot-head">
                  <div>
                    <h2>{plotIndex === 0 ? "Plot" : `Plot ${plotIndex + 1}`}</h2>
                    <p>{plotCaption}</p>
                  </div>
                  <div className="legend">
                    {series.map((item) => (
                      <span key={item.name}>
                        <i
                          className={
                            item.name === TARGET_SERIES
                              ? "dash target"
                              : item.name === PROJECTION_SERIES
                                ? "dash projection"
                                : item.dash
                                  ? "dash"
                                  : undefined
                          }
                          style={
                            item.name === TARGET_SERIES
                              ? { color: TARGET_STROKE }
                              : item.name === PROJECTION_SERIES
                                ? { color: PROJECTION_STROKE }
                                : item.dash
                                  ? { color: "rgba(240, 178, 122, 0.85)" }
                                  : { background: PLOT_COLORS[series.filter((entry) => !entry.dash).findIndex((entry) => entry.name === item.name) % PLOT_COLORS.length] }
                          }
                        />
                        {item.name}
                        {item.name === ROR_SERIES ? null : <b>{AXIS_GLYPHS[item.axis]}</b>}
                      </span>
                    ))}
                  </div>
                </div>
                <Plot
                  series={series}
                  history={plotSamples}
                  originMs={roastOriginMs}
                  height={index === 0 ? 360 : 260}
                  markers={markers}
                  bands={plotIndex === 0 ? mainPhaseBands : []}
                  targetPoints={plotIndex === 0 ? activeProfilePoints : []}
                  projectionPoints={plotIndex === 0 ? projectionPoints : []}
                  emptyLabel="Turn on a channel plot to draw it here."
                />
              </section>
            );
          })}
        </main>
      </div>

      {editing ? (
        <Editor
          channel={editing}
          value={values[editing.name] ?? null}
          error={editError}
          onCancel={() => setEditing(null)}
          onApply={applyEdit}
        />
      ) : null}
    </div>
  );
}

const PLOT_COLORS = ["#f0b27a", "#7ee0c8", "#f0a090", "#9ec0f0", "#e6d48a", "#d4b0ea"];
const AXIS_GLYPHS = [">", "<", "~>"] as const;
const PLOT_GLYPHS = ["↓", "↓1", "↓2"] as const;

function warningLines(values: ChannelValues): { text: string; severe: boolean }[] {
  const lines: { text: string; severe: boolean }[] = [];
  const events = values.event_bits ?? 0;
  const faults = values.fault_bits ?? 0;
  if ((events & 4) !== 0 || (faults & (1 << 8)) !== 0) {
    lines.push({ text: "No Zero Crossing Detected", severe: true });
  }
  if ((events & 1) !== 0) {
    const base = values.base_temp_f;
    const suffix = base == null || base < 0 ? "" : ` (${base} °F)`;
    lines.push({ text: `START refused, roaster base is too hot${suffix}`, severe: true });
  }
  if ((events & 2) !== 0) {
    lines.push({ text: "STOP refused, additional cooling time required", severe: false });
  }
  if ((faults & (1 << 7)) !== 0) {
    lines.push({ text: "Settings acknowledgement timed out", severe: false });
  }
  if ((faults & (1 << 6)) !== 0) {
    lines.push({ text: "Last command had an out-of-range field", severe: false });
  }
  return lines;
}

function downloadExport(summary: RoastMetrics, csv: string) {
  const blob = new Blob([JSON.stringify({ summary, csv }, null, 2)], { type: "application/json" });
  const url = URL.createObjectURL(blob);
  const link = document.createElement("a");
  link.href = url;
  link.download = "roast-export.json";
  link.click();
  URL.revokeObjectURL(url);
}

function editProblem(channel: Channel, value: number): string {
  if (!Number.isInteger(value)) return `${channel.name} needs an integer`;
  if (channel.min != null && value < channel.min) return `${channel.name} is below ${channel.min}`;
  if (channel.max != null && value > channel.max) return `${channel.name} is above ${channel.max}`;
  return "";
}

function Metric({ label, value, unit }: { label: string; value: string; unit: string }) {
  return (
    <div className="metric">
      <span>{label}</span>
      <strong>
        {value}
        {unit ? <small>{unit}</small> : null}
      </strong>
    </div>
  );
}

function CrackClock({
  label,
  startedAt,
  nowMs,
}: {
  label: string;
  startedAt: number | null;
  nowMs: number;
}) {
  return (
    <div className="crack-clock">
      <span>{label}</span>
      <strong>{startedAt == null ? "—" : formatElapsed(nowMs / 1000 - startedAt)}</strong>
    </div>
  );
}

function PhaseClock({
  label,
  seconds,
  active,
}: {
  label: string;
  seconds: number | null;
  active: boolean;
}) {
  return (
    <div className={active ? "phase-clock active" : "phase-clock"}>
      <span>{label}</span>
      <strong>{seconds == null ? "—" : formatElapsed(seconds)}</strong>
    </div>
  );
}

function formatElapsed(seconds: number): string {
  const total = Math.max(0, Math.floor(seconds));
  const minutes = Math.floor(total / 60);
  const remain = total % 60;
  return `${minutes}:${String(remain).padStart(2, "0")}`;
}

function clampInt(value: number, min: number, max: number): number {
  return Math.min(max, Math.max(min, Math.round(value)));
}

function NumberField({
  label,
  value,
  min,
  max,
  onChange,
}: {
  label: string;
  value: number;
  min: number;
  max: number;
  onChange: (value: number) => void;
}) {
  const [draft, setDraft] = useState(String(value));
  const focusedRef = useRef(false);

  useEffect(() => {
    if (!focusedRef.current) setDraft(String(value));
  }, [value]);

  function commit(raw: string): number | null {
    if (raw.trim() === "") {
      setDraft(String(value));
      return null;
    }
    const parsed = Number(raw);
    if (!Number.isFinite(parsed)) {
      setDraft(String(value));
      return null;
    }
    const next = clampInt(parsed, min, max);
    onChange(next);
    setDraft(String(next));
    return next;
  }

  function nudge(delta: number) {
    const next = clampInt(value + delta, min, max);
    onChange(next);
    setDraft(String(next));
  }

  return (
    <label>
      {label}
      <input
        type="text"
        inputMode="numeric"
        pattern="[0-9]*"
        autoComplete="off"
        spellCheck={false}
        aria-label={label}
        value={draft}
        onFocus={(event) => {
          focusedRef.current = true;
          event.currentTarget.select();
        }}
        onMouseUp={(event) => {
          event.preventDefault();
        }}
        onChange={(event) => {
          const incoming = event.target.value.replace(/[^\d]/g, "");
          const replacingZero = draft === "" || draft === "0";
          const raw = replacingZero && incoming !== "" ? incoming.replace(/^0+(?=\d)/, "") : incoming;
          setDraft(raw);
          if (raw === "") return;
          const parsed = Number(raw);
          if (!Number.isFinite(parsed)) return;
          if (parsed >= min && parsed <= max) onChange(parsed);
        }}
        onBlur={() => {
          focusedRef.current = false;
          commit(draft);
        }}
        onKeyDown={(event) => {
          if (event.key === "Enter") {
            event.preventDefault();
            commit(draft);
          } else if (event.key === "ArrowUp") {
            event.preventDefault();
            nudge(1);
          } else if (event.key === "ArrowDown") {
            event.preventDefault();
            nudge(-1);
          }
        }}
      />
    </label>
  );
}

function LiveStepper({
  kind,
  label,
  value,
  onNudge,
}: {
  kind: "heat" | "fan";
  label: string;
  value: number;
  onNudge: (delta: number) => void;
}) {
  return (
    <div className={`live-stepper ${kind}`}>
      <span className="live-icon" title={label} aria-label={label}>
        {kind === "heat" ? <HeatIcon /> : <FanIcon />}
      </span>
      <button type="button" aria-label={`Decrease ${label}`} disabled={value <= 0} onClick={() => onNudge(-1)}>
        −
      </button>
      <strong>{value}</strong>
      <button type="button" aria-label={`Increase ${label}`} disabled={value >= 9} onClick={() => onNudge(1)}>
        +
      </button>
    </div>
  );
}

function HeatIcon() {
  return (
    <svg viewBox="0 0 24 24" aria-hidden="true">
      <path
        fill="currentColor"
        fillRule="evenodd"
        d="M12 2.3c.9 2.6.2 4.5-1.3 6.4-1.5 1.9-2.4 3.5-2.4 5.7 0 3.5 2.6 6.1 5.7 6.1s5.7-2.6 5.7-6.1c0-2.9-1.6-5-3.4-7C14.6 5.5 13.2 3.7 12 2.3Zm.5 9.3c.5 1.3 0 2.4-.8 3.4-.7.9-1 1.6-1 2.5 0 1.5 1.1 2.6 2.5 2.6s2.5-1.1 2.5-2.6c0-1.2-.6-2.1-1.4-3-.8-.9-1.4-1.8-1.8-2.9Z"
      />
    </svg>
  );
}

function FanIcon() {
  return (
    <svg viewBox="0 0 24 24" aria-hidden="true">
      <g fill="currentColor">
        <circle cx="12" cy="12" r="2.1" />
        <path d="M12.2 10.1c1.05-2.35 3.15-4.55 5.85-5.45.55 2.15-.15 4.7-1.85 6.35-.85.85-2.05.8-4-.9Z" />
        <path
          d="M12.2 10.1c1.05-2.35 3.15-4.55 5.85-5.45.55 2.15-.15 4.7-1.85 6.35-.85.85-2.05.8-4-.9Z"
          transform="rotate(120 12 12)"
        />
        <path
          d="M12.2 10.1c1.05-2.35 3.15-4.55 5.85-5.45.55 2.15-.15 4.7-1.85 6.35-.85.85-2.05.8-4-.9Z"
          transform="rotate(240 12 12)"
        />
      </g>
    </svg>
  );
}

interface GroupProps {
  title: string;
  channels: Channel[];
  values: ChannelValues;
  pinned: string[];
  plottedOf: (name: string) => PlotSeries | null;
  onOpen: (channel: Channel) => void;
  onPin: (name: string) => void;
  onPlot: (name: string) => void;
  onCyclePlot: (name: string) => void;
  onCycleAxis: (name: string) => void;
}

function ChannelGroup({
  title,
  channels,
  values,
  pinned,
  plottedOf,
  onOpen,
  onPin,
  onPlot,
  onCyclePlot,
  onCycleAxis,
}: GroupProps) {
  if (channels.length === 0) return null;
  return (
    <section className="group">
      {title ? <h3>{title}</h3> : null}
      {channels.map((channel) => {
        const assigned = plottedOf(channel.name);
        const onPlotNow = assigned != null;
        const axis = assigned?.axis ?? 0;
        const plot = assigned?.plot ?? 0;
        return (
          <div key={channel.name} className={channel.writable ? "row command" : "row"}>
            <button type="button" className="row-name" onClick={() => onOpen(channel)}>
              <span>
                {channel.name}
                {onPlotNow ? <small className="plot-slot">{plot + 1}</small> : null}
              </span>
              <em>{formatValue(channel, values[channel.name])}</em>
            </button>
            <div className="row-actions">
              <button
                type="button"
                className={pinned.includes(channel.name) ? "icon-btn on" : "icon-btn"}
                aria-label={`Pin ${channel.name}`}
                aria-pressed={pinned.includes(channel.name)}
                onClick={() => onPin(channel.name)}
              >
                <PinIcon />
              </button>
              <button
                type="button"
                className={onPlotNow ? "icon-btn on" : "icon-btn"}
                aria-label={`Plot ${channel.name}`}
                aria-pressed={onPlotNow}
                onClick={() => onPlot(channel.name)}
              >
                <PlotIcon />
              </button>
              <button
                type="button"
                className="icon-btn glyph"
                aria-label={`Move ${channel.name} to plot ${((plot + 1) % MAX_PLOTS) + 1}`}
                disabled={!onPlotNow}
                onClick={() => onCyclePlot(channel.name)}
              >
                {PLOT_GLYPHS[plot]}
              </button>
              <button
                type="button"
                className={`icon-btn glyph axis-btn axis-${axis}`}
                aria-label={`Move ${channel.name} to ${axis === 0 ? "left" : axis === 1 ? "third" : "right"} axis`}
                disabled={!onPlotNow}
                onClick={() => onCycleAxis(channel.name)}
              >
                {AXIS_GLYPHS[axis]}
              </button>
            </div>
          </div>
        );
      })}
    </section>
  );
}

function PinIcon() {
  return (
    <svg viewBox="0 0 16 16" aria-hidden="true">
      <path d="M8 1.6 9.7 5l3.7.4-2.8 2.5.8 3.6L8 9.8 4.6 11.5l.8-3.6L2.6 5.4 6.3 5 8 1.6Z" />
    </svg>
  );
}

function PlotIcon() {
  return (
    <svg viewBox="0 0 16 16" aria-hidden="true">
      <path d="M2 12.5 5.2 8l2.4 2.2L11 5.5 14 8" fill="none" stroke="currentColor" strokeWidth="1.6" strokeLinecap="round" strokeLinejoin="round" />
    </svg>
  );
}

