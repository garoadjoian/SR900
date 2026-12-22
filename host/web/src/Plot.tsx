import { useEffect, useRef } from "react";
import uPlot from "uplot";
import "uplot/dist/uPlot.min.css";
import type { Sample } from "./types";

const COLORS = ["#f0b27a", "#7ee0c8", "#f0a090", "#9ec0f0", "#e6d48a", "#d4b0ea"];
const WINDOW_MS = 10 * 60 * 1000;
const AXIS_FONT = "11px 'Geist Mono Variable', monospace";

export type PlotSide = "left" | "right";

export interface PlotSeries {
  name: string;
  axis: PlotSide;
}

interface PlotProps {
  series: PlotSeries[];
  history: Sample[];
  originMs: number | null;
  height: number;
}

export function Plot({ series, history, originMs, height }: PlotProps) {
  const host = useRef<HTMLDivElement>(null);
  const chart = useRef<uPlot | null>(null);
  const key = seriesKey(series);

  useEffect(() => {
    const node = host.current;
    if (!node) return;

    const plot = new uPlot(
      {
        width: node.clientWidth || 640,
        height,
        legend: { show: false },
        cursor: { drag: { x: false, y: false } },
        scales: chartScales(series),
        axes: chartAxes(series),
        series: [
          {},
          ...series.map((item, index) => ({
            label: item.name,
            scale: item.axis === "right" ? "y2" : "y",
            stroke: COLORS[index % COLORS.length],
            width: 2,
            points: { show: false },
          })),
        ],
      },
      [[], ...series.map(() => [])],
      node,
    );
    chart.current = plot;

    const resize = () => {
      plot.setSize({
        width: node.clientWidth || 640,
        height,
      });
    };
    const observer = new ResizeObserver(resize);
    observer.observe(node);

    return () => {
      observer.disconnect();
      plot.destroy();
      chart.current = null;
    };
  }, [key, height]);

  useEffect(() => {
    const plot = chart.current;
    if (!plot || history.length === 0 || series.length === 0) return;
    const started = originMs ?? history[0].t;
    const now = history[history.length - 1].t;
    const elapsed = Math.max(0, now - started);
    const windowStart = elapsed > WINDOW_MS ? now - WINDOW_MS : started;
    const visible = history.filter((sample) => sample.t >= windowStart);
    const xs = visible.map((sample) => (sample.t - started) / 1000);
    const columns = series.map((item) =>
      visible.map((sample) => {
        const value = sample.channels[item.name];
        return value == null ? null : value;
      }),
    );
    plot.setData([xs, ...columns]);
    if (xs.length > 1) {
      const xMin = (windowStart - started) / 1000;
      const xMax = Math.max(xs[xs.length - 1], xMin + 1);
      plot.setScale("x", { min: xMin, max: xMax });
    }
  }, [history, series, originMs]);

  if (series.length === 0) {
    return <div className="plot-empty">Turn on a channel plot to draw it here.</div>;
  }

  return <div className="plot-host" ref={host} style={{ height }} />;
}

function seriesKey(series: PlotSeries[]): string {
  return series.map((item) => `${item.name}:${item.axis}`).join("|");
}

function chartScales(series: PlotSeries[]): uPlot.Scales {
  const scales: uPlot.Scales = { x: { time: false } };
  if (series.some((item) => item.axis === "left")) scales.y = {};
  if (series.some((item) => item.axis === "right")) scales.y2 = {};
  return scales;
}

function chartAxes(series: PlotSeries[]): uPlot.Axis[] {
  const hasLeft = series.some((item) => item.axis === "left");
  const hasRight = series.some((item) => item.axis === "right");
  const axes: uPlot.Axis[] = [
    {
      stroke: "#8d8a84",
      grid: { stroke: "rgba(255,255,255,0.045)", width: 1 },
      ticks: { show: false },
      font: AXIS_FONT,
      incrs: [1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 900, 1200, 1800, 3600],
      values: (_u, splits) => splits.map((value) => `${Math.round(value)}s`),
    },
  ];
  if (hasLeft) axes.push(yAxis("y", 3, "#8d8a84", true, 56));
  if (hasRight) axes.push(yAxis("y2", 1, "#9ec0f0", !hasLeft, 68));
  return axes;
}

function yAxis(
  scale: string,
  side: uPlot.Axis.Side,
  stroke: string,
  grid: boolean,
  size: number,
): uPlot.Axis {
  return {
    scale,
    side,
    stroke,
    size,
    grid: grid ? { stroke: "rgba(255,255,255,0.045)", width: 1 } : { show: false },
    ticks: { show: false },
    font: AXIS_FONT,
    values: (_u, splits) => splits.map(formatTick),
  };
}

function formatTick(value: number): string {
  const abs = Math.abs(value);
  if (abs >= 10000) {
    return new Intl.NumberFormat("en", { notation: "compact", maximumFractionDigits: 1 }).format(value);
  }
  if (Number.isInteger(value)) return String(value);
  const rounded = Math.round(value * 10) / 10;
  return Number.isInteger(rounded) ? String(rounded) : rounded.toFixed(1);
}
