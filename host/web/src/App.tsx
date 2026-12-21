import { useEffect, useMemo, useRef, useState } from "react";
import { Editor } from "./Editor";
import { formatValue, unitFor } from "./format";
import { Plot, type PlotSeries, type PlotSide } from "./Plot";
import type { Channel, ChannelValues, Sample } from "./types";

const WINDOW_MS = 10 * 60 * 1000;

export default function App() {
  const [catalog, setCatalog] = useState<Channel[]>([]);
  const [values, setValues] = useState<ChannelValues>({});
  const [history, setHistory] = useState<Sample[]>([]);
  const [originMs, setOriginMs] = useState<number | null>(null);
  const [query, setQuery] = useState("");
  const [pinned, setPinned] = useState<string[]>(["bt_f", "et_f", "heat", "fan"]);
  const [plots, setPlots] = useState<PlotSeries[][]>([
    [
      { name: "bt_f", axis: "left" },
      { name: "et_f", axis: "left" },
    ],
  ]);
  const [status, setStatus] = useState("connecting");
  const [editing, setEditing] = useState<Channel | null>(null);
  const [editError, setEditError] = useState("");
  const socketRef = useRef<WebSocket | null>(null);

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
      setStatus("connecting");
      socket.addEventListener("message", (event) => {
        const message = JSON.parse(event.data) as {
          type: string;
          channels?: Channel[] | ChannelValues;
          samples?: { t?: number; channels?: ChannelValues }[];
          origin?: number;
          t?: number;
          message?: string;
          channel?: string;
        };
        if (message.type === "catalog" && Array.isArray(message.channels)) {
          setCatalog(message.channels);
        } else if (message.type === "ok") {
          setEditError("");
          setEditing((current) => (current && current.name === message.channel ? null : current));
        } else if (message.type === "history") {
          if (typeof message.origin === "number") setOriginMs(message.origin * 1000);
          const samples = (message.samples ?? [])
            .filter((sample) => sample.channels && typeof sample.t === "number")
            .map((sample) => ({ t: (sample.t as number) * 1000, channels: sample.channels as ChannelValues }));
          setHistory(samples);
        } else if (message.type === "snapshot" && message.channels && !Array.isArray(message.channels)) {
          const channels = message.channels;
          const t = (message.t ?? Date.now() / 1000) * 1000;
          setValues(channels);
          setHistory((current) => {
            if (current.length > 0 && t <= current[current.length - 1].t) return current;
            const next = [...current, { t, channels }];
            const cutoff = t - WINDOW_MS;
            return next.filter((sample) => sample.t >= cutoff);
          });
          setStatus(channels.control_loopback_latency_cycles == null ? "waiting" : "live");
        } else if (message.type === "error") {
          setEditError(message.message ?? "command rejected");
        }
      });
      socket.addEventListener("close", () => {
        if (closed) return;
        setStatus("offline");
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
  const commands = filtered.filter((channel) => channel.writable);
  const telemetry = filtered.filter((channel) => !channel.writable);

  function toggle(list: string[], name: string): string[] {
    return list.includes(name) ? list.filter((item) => item !== name) : [...list, name];
  }

  function togglePlot(name: string) {
    setPlots((current) => {
      const index = current.findIndex((group) => group.some((item) => item.name === name));
      if (index >= 0) {
        const next = current
          .map((group, groupIndex) =>
            groupIndex === index ? group.filter((item) => item.name !== name) : group,
          )
          .filter((group) => group.length > 0);
        return next.length > 0 ? next : [[]];
      }
      const added: PlotSeries = { name, axis: "left" };
      if (current.length === 0 || current.every((group) => group.length === 0)) return [[added]];
      return current.map((group, groupIndex) => (groupIndex === 0 ? [...group, added] : group));
    });
  }

  function cyclePlot(name: string) {
    setPlots((current) => {
      const from = current.findIndex((group) => group.some((item) => item.name === name));
      if (from < 0) return current;
      const moving = current[from].find((item) => item.name === name);
      if (!moving) return current;
      const aloneOnLast = from === current.length - 1 && current[from].length === 1;
      const next = current.map((group) => group.filter((item) => item.name !== name));
      if (aloneOnLast && current.length > 1) {
        next[0] = [...next[0], moving];
      } else if (from === current.length - 1) {
        next.push([moving]);
      } else {
        next[from + 1] = [...next[from + 1], moving];
      }
      return next.filter((group) => group.length > 0);
    });
  }

  function cycleAxis(name: string) {
    setPlots((current) =>
      current.map((group) =>
        group.map((item) =>
          item.name === name ? { ...item, axis: item.axis === "left" ? "right" : "left" } : item,
        ),
      ),
    );
  }

  const plotOf = (name: string) => plots.findIndex((group) => group.some((item) => item.name === name));
  const axisOf = (name: string): PlotSide | null => {
    for (const group of plots) {
      const match = group.find((item) => item.name === name);
      if (match) return match.axis;
    }
    return null;
  };
  const plotCount = plots.filter((group) => group.length > 0).length;
  const wrapsUp = (name: string) => {
    const index = plotOf(name);
    return index >= 0 && plotCount > 1 && index === plots.length - 1 && plots[index].length === 1;
  };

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

  const latency = values.control_loopback_latency_cycles;
  const bean = values.bt_f;
  const mode = formatValue(byName["mode.cmd"], values["mode.cmd"]);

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
          <Metric label="Bean" value={bean == null || bean < 0 ? "—" : String(bean)} unit="°F" />
          <Metric label="Mode" value={mode} unit="" />
          <Metric label="Latency" value={latency == null ? "—" : String(latency)} unit="cyc" />
          <span className={`pill ${status}`}>
            <i />
            {status}
          </span>
        </div>
      </header>

      <div id="warnings" className="warnings" hidden />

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
            title="Commands"
            channels={commands}
            values={values}
            pinned={pinned}
            plotOf={plotOf}
            axisOf={axisOf}
            wrapsUp={wrapsUp}
            onOpen={(channel) => {
              setEditError("");
              setEditing(channel);
            }}
            onPin={(name) => setPinned((current) => toggle(current, name))}
            onPlot={togglePlot}
            onCyclePlot={cyclePlot}
            onCycleAxis={cycleAxis}
          />
          <ChannelGroup
            title="Telemetry"
            channels={telemetry}
            values={values}
            pinned={pinned}
            plotOf={plotOf}
            axisOf={axisOf}
            wrapsUp={wrapsUp}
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
          {plots.map((series, index) => (
            <section key={index} className="plot-card">
              <div className="plot-head">
                <div>
                  <h2>{plots.length > 1 ? `Live plot ${index + 1}` : "Live plot"}</h2>
                  <p>Last 10 minutes</p>
                </div>
                <div className="legend">
                  {series.map((item, seriesIndex) => (
                    <span key={item.name}>
                      <i style={{ background: PLOT_COLORS[seriesIndex % PLOT_COLORS.length] }} />
                      {item.name}
                      {item.axis === "right" ? <b>R</b> : null}
                    </span>
                  ))}
                </div>
              </div>
              <Plot
                series={series}
                history={history}
                originMs={originMs}
                height={plots.length > 1 ? 300 : 420}
              />
            </section>
          ))}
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

interface GroupProps {
  title: string;
  channels: Channel[];
  values: ChannelValues;
  pinned: string[];
  plotOf: (name: string) => number;
  axisOf: (name: string) => PlotSide | null;
  wrapsUp: (name: string) => boolean;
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
  plotOf,
  axisOf,
  wrapsUp,
  onOpen,
  onPin,
  onPlot,
  onCyclePlot,
  onCycleAxis,
}: GroupProps) {
  if (channels.length === 0) return null;
  return (
    <section className="group">
      <h3>{title}</h3>
      {channels.map((channel) => {
        const plotIndex = plotOf(channel.name);
        const onPlotNow = plotIndex >= 0;
        const axis = axisOf(channel.name);
        const moveUp = wrapsUp(channel.name);
        return (
          <div key={channel.name} className={channel.writable ? "row command" : "row"}>
            <button type="button" className="row-name" onClick={() => onOpen(channel)}>
              <span>
                {channel.name}
                {onPlotNow ? <small className="plot-slot">{plotIndex + 1}</small> : null}
              </span>
              <em>{formatValue(channel, values[channel.name])}</em>
            </button>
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
              className="icon-btn"
              aria-label={
                moveUp
                  ? `Move ${channel.name} back to the first plot`
                  : `Move ${channel.name} down to the next plot`
              }
              disabled={!onPlotNow}
              onClick={() => onCyclePlot(channel.name)}
            >
              {moveUp ? <UpIcon /> : <DownIcon />}
            </button>
            <button
              type="button"
              className={axis === "right" ? "icon-btn axis-btn on-right" : "icon-btn axis-btn"}
              aria-label={
                axis === "right"
                  ? `Move ${channel.name} to the left axis`
                  : `Move ${channel.name} to the right axis`
              }
              disabled={!onPlotNow}
              onClick={() => onCycleAxis(channel.name)}
            >
              {axis === "right" ? <LeftIcon /> : <RightIcon />}
            </button>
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

function UpIcon() {
  return (
    <svg viewBox="0 0 16 16" aria-hidden="true">
      <path d="M4 10 8 6l4 4" fill="none" stroke="currentColor" strokeWidth="1.6" strokeLinecap="round" strokeLinejoin="round" />
    </svg>
  );
}

function DownIcon() {
  return (
    <svg viewBox="0 0 16 16" aria-hidden="true">
      <path d="M4 6 8 10l4-4" fill="none" stroke="currentColor" strokeWidth="1.6" strokeLinecap="round" strokeLinejoin="round" />
    </svg>
  );
}

function LeftIcon() {
  return (
    <svg viewBox="0 0 16 16" aria-hidden="true">
      <path d="M10 4 6 8l4 4" fill="none" stroke="currentColor" strokeWidth="1.6" strokeLinecap="round" strokeLinejoin="round" />
    </svg>
  );
}

function RightIcon() {
  return (
    <svg viewBox="0 0 16 16" aria-hidden="true">
      <path d="M6 4 10 8l-4 4" fill="none" stroke="currentColor" strokeWidth="1.6" strokeLinecap="round" strokeLinejoin="round" />
    </svg>
  );
}
