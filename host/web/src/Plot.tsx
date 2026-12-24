import { useEffect, useRef } from "react";
import uPlot from "uplot";
import "uplot/dist/uPlot.min.css";
import {
  DEVELOPMENT_TOP_F,
  PROJECTION_DASH,
  PROJECTION_SERIES,
  PROJECTION_STROKE,
  PROJECTION_WIDTH,
  ROR_AXIS_MAX_F,
  TARGET_DASH,
  TARGET_SERIES,
  TARGET_STROKE,
  TARGET_WIDTH,
  projectionBeanAt,
  targetBeanAt,
  type ProjectionPoint,
  type TargetPoint,
} from "./roastPlot";
import type { Sample } from "./types";

const COLORS = ["#f0b27a", "#7ee0c8", "#f0a090", "#9ec0f0", "#e6d48a", "#d4b0ea"];
const AXIS_FONT = "11px 'Geist Mono Variable', monospace";
const AXIS_SCALES = ["y", "y2", "y3"] as const;
const AXIS_SIDES: uPlot.Axis.Side[] = [1, 3, 1];
const AXIS_COLORS = ["#8d8a84", "#9ec0f0", "#e6d48a"];
const AXIS_SIZES = [52, 56, 52];

export type PlotAxis = 0 | 1 | 2;

export interface PlotSeries {
  name: string;
  axis: PlotAxis;
  plot: number;
  dash?: boolean;
}

export interface PlotMarker {
  t: number;
  label: string;
}

export interface PlotBand {
  label: string;
  low: number;
  high: number | null;
  fill: string;
  active?: boolean;
}

interface PlotProps {
  series: PlotSeries[];
  history: Sample[];
  originMs: number | null;
  height: number;
  markers?: PlotMarker[];
  bands?: PlotBand[];
  targetPoints?: TargetPoint[];
  projectionPoints?: ProjectionPoint[];
  emptyLabel?: string;
}

export function Plot({
  series,
  history,
  originMs,
  height,
  markers = [],
  bands = [],
  targetPoints = [],
  projectionPoints = [],
  emptyLabel = "Start a roast to draw the curve.",
}: PlotProps) {
  const host = useRef<HTMLDivElement>(null);
  const chart = useRef<uPlot | null>(null);
  const bandsRef = useRef(bands);
  const key = seriesKey(series);
  const ready = series.length > 0 && (history.length > 0 || targetPoints.length > 0);
  bandsRef.current = bands;

  useEffect(() => {
    const node = host.current;
    if (!node || !ready) return;

    const plot = new uPlot(
      {
        width: node.clientWidth || 640,
        height,
        legend: { show: false },
        cursor: { drag: { x: false, y: false } },
        scales: chartScales(series, bandsRef.current),
        axes: chartAxes(series),
        series: [
          {},
          ...series.map((item) => ({
            label: item.name,
            scale: item.name === "ror" ? "ror" : AXIS_SCALES[item.axis],
            stroke:
              item.name === TARGET_SERIES
                ? TARGET_STROKE
                : item.name === PROJECTION_SERIES
                  ? PROJECTION_STROKE
                  : item.dash
                    ? "rgba(240, 178, 122, 0.55)"
                    : COLORS[seriesColorIndex(series, item) % COLORS.length],
            width:
              item.name === TARGET_SERIES
                ? TARGET_WIDTH
                : item.name === PROJECTION_SERIES
                  ? PROJECTION_WIDTH
                  : item.dash
                    ? 1.5
                    : 2,
            dash:
              item.name === TARGET_SERIES
                ? TARGET_DASH
                : item.name === PROJECTION_SERIES
                  ? PROJECTION_DASH
                  : item.dash
                    ? [7, 5]
                    : undefined,
            spanGaps: true,
            points: { show: false },
          })),
        ],
        hooks: {
          drawClear: [(plot) => drawPhaseBands(plot, series, bandsRef.current)],
        },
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
  }, [key, height, ready]);

  useEffect(() => {
    const plot = chart.current;
    if (!plot || series.length === 0 || (history.length === 0 && targetPoints.length === 0)) return;
    const started = originMs ?? history[0]?.t ?? 0;
    const roastXs = history.map((sample) => (sample.t - started) / 1000);
    const targetXs = targetPoints.map((point) => point.t_s);
    const projectionXs = projectionPoints.map((point) => point.t_s);
    const xs = uniqueSorted([...roastXs, ...targetXs, ...projectionXs]);
    const historyColumns = sampleHistoryColumns(
      history,
      started,
      xs,
      series.filter((item) => item.name !== TARGET_SERIES && item.name !== PROJECTION_SERIES).map((item) => item.name),
    );
    const columns = series.map((item) => {
      if (item.name === TARGET_SERIES) {
        return xs.map((t) => targetBeanAt(targetPoints, t));
      }
      if (item.name === PROJECTION_SERIES) {
        return xs.map((t) => projectionBeanAt(projectionPoints, t));
      }
      return historyColumns.get(item.name) ?? xs.map(() => null);
    });
    plot.setData([xs, ...columns]);
    if (xs.length > 0) {
      plot.setScale("x", { min: 0, max: Math.max(xs[xs.length - 1], 1) });
    }
    drawBandLabels(plot, host.current, series, bands);
    drawMarkers(plot, host.current, history, originMs, markers);
  }, [history, series, originMs, markers, bands, targetPoints, projectionPoints]);

  useEffect(() => {
    const plot = chart.current;
    const node = host.current;
    if (!plot || !node) return;
    const redraw = () => {
      drawBandLabels(plot, node, series, bands);
      drawMarkers(plot, node, history, originMs, markers);
    };
    const observer = new ResizeObserver(redraw);
    observer.observe(node);
    return () => observer.disconnect();
  }, [history, markers, originMs, series, bands]);

  if (!ready) {
    return <div className="plot-empty">{emptyLabel}</div>;
  }

  return <div className="plot-host" ref={host} style={{ height }} />;
}

function drawPhaseBands(plot: uPlot, series: PlotSeries[], bands: PlotBand[]) {
  if (bands.length === 0) return;
  const tempSeries = series.find((item) => item.name === "active_f" || item.name === "bt_f" || item.name === "et_f");
  if (!tempSeries) return;
  const scale = AXIS_SCALES[tempSeries.axis];
  const yScale = plot.scales[scale];
  if (yScale?.min == null || yScale.max == null) return;
  const { left, top, width, height } = plot.bbox;
  const ctx = plot.ctx;
  ctx.save();
  ctx.beginPath();
  ctx.rect(left, top, width, height);
  ctx.clip();
  for (const band of bands) {
    const high = band.high ?? yScale.max;
    const yHigh = plot.valToPos(high, scale, true);
    const yLow = plot.valToPos(band.low, scale, true);
    const bandTop = Math.max(top, Math.min(yHigh, yLow));
    const bandBottom = Math.min(top + height, Math.max(yHigh, yLow));
    const bandHeight = bandBottom - bandTop;
    if (bandHeight < 1) continue;
    ctx.fillStyle = band.fill;
    ctx.fillRect(left, bandTop, width, bandHeight);
    ctx.fillStyle = "rgba(255, 255, 255, 0.06)";
    ctx.fillRect(left, bandTop, width, 1);
  }
  ctx.restore();
}

function drawBandLabels(
  plot: uPlot,
  node: HTMLDivElement | null,
  series: PlotSeries[],
  bands: PlotBand[],
) {
  if (!node) return;
  node.querySelectorAll(".plot-band-label").forEach((item) => item.remove());
  if (bands.length === 0) return;
  const tempSeries = series.find((item) => item.name === "active_f" || item.name === "bt_f" || item.name === "et_f");
  if (!tempSeries) return;
  const scale = AXIS_SCALES[tempSeries.axis];
  const yScale = plot.scales[scale];
  if (yScale?.min == null || yScale.max == null) return;
  const plotLeft = plot.bbox.left / devicePixelRatio;
  const plotTop = plot.bbox.top / devicePixelRatio;
  const plotHeight = plot.bbox.height / devicePixelRatio;
  for (const band of bands) {
    const high = band.high ?? yScale.max;
    const yHigh = plotTop + plot.valToPos(high, scale);
    const yLow = plotTop + plot.valToPos(band.low, scale);
    const bandTop = Math.max(plotTop, Math.min(yHigh, yLow));
    const bandBottom = Math.min(plotTop + plotHeight, Math.max(yHigh, yLow));
    if (bandBottom - bandTop < 20) continue;
    const label = document.createElement("div");
    label.className = `plot-band-label ${band.label.toLowerCase()}${band.active ? " active" : ""}`;
    label.textContent = band.label;
    label.style.left = `${plotLeft + 8}px`;
    label.style.top = `${bandTop + 5}px`;
    node.appendChild(label);
  }
}

function drawMarkers(
  plot: uPlot,
  node: HTMLDivElement | null,
  history: Sample[],
  originMs: number | null,
  markers: PlotMarker[],
) {
  if (!node) return;
  node.querySelectorAll(".plot-marker").forEach((item) => item.remove());
  if (history.length === 0) return;
  const started = originMs ?? history[0].t;
  const plotLeft = plot.bbox.left / devicePixelRatio;
  const plotRight = plotLeft + plot.bbox.width / devicePixelRatio;
  const plotTop = plot.bbox.top / devicePixelRatio;
  const plotHeight = plot.bbox.height / devicePixelRatio;
  for (const marker of markers) {
    const x = (marker.t - started) / 1000;
    const left = plotLeft + plot.valToPos(x, "x");
    if (!Number.isFinite(left) || left < plotLeft || left > plotRight) continue;
    const line = document.createElement("div");
    line.className = "plot-marker";
    line.style.left = `${left}px`;
    line.style.top = `${plotTop}px`;
    line.style.height = `${plotHeight}px`;
    line.style.bottom = "auto";
    line.dataset.label = marker.label;
    node.appendChild(line);
  }
}

function uniqueSorted(values: number[]): number[] {
  return [...new Set(values)].sort((left, right) => left - right);
}

function sampleHistoryColumns(
  history: Sample[],
  started: number,
  xs: number[],
  names: string[],
): Map<string, (number | null)[]> {
  const columns = new Map(names.map((name) => [name, xs.map(() => null as number | null)]));
  if (history.length === 0 || names.length === 0) return columns;
  let cursor = 0;
  for (let index = 0; index < xs.length; index += 1) {
    const tS = xs[index];
    while (cursor + 1 < history.length) {
      const currentDelta = Math.abs((history[cursor].t - started) / 1000 - tS);
      const nextDelta = Math.abs((history[cursor + 1].t - started) / 1000 - tS);
      if (nextDelta <= currentDelta) cursor += 1;
      else break;
    }
    const sampleT = (history[cursor].t - started) / 1000;
    if (Math.abs(sampleT - tS) > 0.05) continue;
    for (const name of names) {
      const value = history[cursor].channels[name];
      columns.get(name)![index] = value == null ? null : value;
    }
  }
  return columns;
}

function seriesKey(series: PlotSeries[]): string {
  return series.map((item) => `${item.name}:${item.axis}:${item.dash ? 1 : 0}`).join("|");
}

function seriesColorIndex(series: PlotSeries[], item: PlotSeries): number {
  return series.filter((entry) => !entry.dash).findIndex((entry) => entry.name === item.name);
}

function chartScales(series: PlotSeries[], bands: PlotBand[]): uPlot.Scales {
  const scales: uPlot.Scales = { x: { time: false } };
  for (const item of series) {
    if (item.name === "ror") {
      scales.ror = {
        range: (_u, _dataMin, dataMax) => [0, Math.max(dataMax ?? 0, ROR_AXIS_MAX_F)],
      };
    } else scales[AXIS_SCALES[item.axis]] = {};
  }
  const tempSeries = series.find((item) => item.name === "active_f" || item.name === "bt_f" || item.name === "et_f");
  if (bands.length > 0 && tempSeries) {
    scales[AXIS_SCALES[tempSeries.axis]] = {
      range: (_u, _dataMin, dataMax) => [0, Math.max(dataMax ?? DEVELOPMENT_TOP_F, DEVELOPMENT_TOP_F)],
    };
  }
  return scales;
}

function chartAxes(series: PlotSeries[]): uPlot.Axis[] {
  const used = new Set(series.filter((item) => item.name !== "ror").map((item) => item.axis));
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
  if (series.some((item) => item.name === "ror")) {
    axes.push({
      scale: "ror",
      side: 3,
      stroke: "rgba(240, 178, 122, 0.7)",
      size: 48,
      gap: 6,
      grid: { show: false },
      ticks: { show: false },
      font: AXIS_FONT,
      values: (_u, splits) => splits.map(formatTick),
    });
  }
  for (const axis of [0, 1, 2] as PlotAxis[]) {
    if (!used.has(axis)) continue;
    axes.push({
      scale: AXIS_SCALES[axis],
      side: AXIS_SIDES[axis],
      stroke: AXIS_COLORS[axis],
      size: AXIS_SIZES[axis],
      gap: 6,
      grid: axis === 0 ? { stroke: "rgba(255,255,255,0.045)", width: 1 } : { show: false },
      ticks: { show: false },
      font: AXIS_FONT,
      values: (_u, splits) => splits.map(formatTick),
    });
  }
  return axes;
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
