import type { RoastEvent, Sample } from "./types";

export const ROR_SERIES = "ror";
export const TARGET_SERIES = "target_f";
export const TARGET_STROKE = "#3db4ff";
export const TARGET_WIDTH = 2.75;
export const TARGET_DASH = [10, 5];
export const PROJECTION_SERIES = "proj_f";
export const PROJECTION_STROKE = "#d7c4ff";
export const PROJECTION_WIDTH = 1.25;
export const PROJECTION_DASH = [3, 4];
export const PROJECTION_LOOKAHEAD_S = 60;
export const PROJECTION_GATE_S = 30;
export const PROJECTION_MIN_SAMPLES = 4;
export const PROJECTION_MIN_F = 70;
export const PROJECTION_MAX_F = 450;
export const DEFAULT_PLOTTED = [
  { name: "active_f", axis: 0 as const, plot: 0 },
  { name: "heat", axis: 0 as const, plot: 1 },
  { name: "fan", axis: 0 as const, plot: 1 },
];
export const MAX_PLOTS = 3;
export const MAX_AXES = 3;
export const ROR_WINDOW_S = 30;
export const DRYING_BAND_F = 200;
export const MAILLARD_BAND_F = 322;
export const DEVELOPMENT_BAND_F = 400;
export const DEVELOPMENT_TOP_F = 500;
export const ROR_AXIS_MAX_F = 45;

export interface PhaseBand {
  label: string;
  low: number;
  high: number | null;
  fill: string;
  active: boolean;
}

const STATE_IDLE = 0;
const STATE_ROASTING = 1;
const STATE_COOLING = 2;

export interface RoastWindow {
  originMs: number;
  samples: Sample[];
  frozen: boolean;
}

export function roastIsActive(state: number | null | undefined): boolean {
  return state === STATE_ROASTING || state === STATE_COOLING;
}

export function latestRoastWindow(samples: Sample[], startedT: number | null): RoastWindow | null {
  if (samples.length === 0) return null;
  const lastState = samples[samples.length - 1].channels.roaster_state;
  let start = -1;
  if (startedT != null) {
    const startedMs = startedT * 1000;
    start = samples.findIndex((sample) => sample.t >= startedMs - 250);
  }
  if (start < 0) {
    for (let index = samples.length - 1; index >= 0; index -= 1) {
      if (roastIsActive(samples[index].channels.roaster_state)) {
        start = index;
        while (start > 0 && roastIsActive(samples[start - 1].channels.roaster_state)) start -= 1;
        break;
      }
    }
  }
  if (start < 0) return null;
  const slice = samples.slice(start);
  return {
    originMs: slice[0].t,
    samples: slice,
    frozen: lastState === STATE_IDLE,
  };
}

export function activePhaseLabel(tempF: number | null): string | null {
  if (tempF == null || tempF < DRYING_BAND_F) return null;
  if (tempF < MAILLARD_BAND_F) return "DRYING";
  if (tempF < DEVELOPMENT_BAND_F) return "MAILLARD";
  return "DEVELOPMENT";
}

export interface PhaseDurations {
  drying: number | null;
  maillard: number | null;
  development: number | null;
  active: string | null;
}

export function phaseDurations(samples: Sample[], nowMs: number, live: boolean): PhaseDurations {
  const totals: Record<"DRYING" | "MAILLARD" | "DEVELOPMENT", number> = {
    DRYING: 0,
    MAILLARD: 0,
    DEVELOPMENT: 0,
  };
  const started: Record<"DRYING" | "MAILLARD" | "DEVELOPMENT", boolean> = {
    DRYING: false,
    MAILLARD: false,
    DEVELOPMENT: false,
  };
  let phase: "DRYING" | "MAILLARD" | "DEVELOPMENT" | null = null;
  let lastT: number | null = null;

  const advance = (tempF: number | null) => {
    if (tempF == null) return;
    const next = activePhaseLabel(tempF);
    phase = next === "DRYING" || next === "MAILLARD" || next === "DEVELOPMENT" ? next : null;
    if (phase) started[phase] = true;
  };

  const addElapsed = (elapsedMs: number) => {
    if (phase === "DRYING") totals.DRYING += elapsedMs;
    else if (phase === "MAILLARD") totals.MAILLARD += elapsedMs;
    else if (phase === "DEVELOPMENT") totals.DEVELOPMENT += elapsedMs;
  };

  for (const sample of samples) {
    if (lastT != null) addElapsed(Math.max(0, sample.t - lastT));
    advance(beanTemp(sample));
    lastT = sample.t;
  }
  if (live && lastT != null) addElapsed(Math.max(0, nowMs - lastT));

  return {
    drying: started.DRYING ? totals.DRYING / 1000 : null,
    maillard: started.MAILLARD ? totals.MAILLARD / 1000 : null,
    development: started.DEVELOPMENT ? totals.DEVELOPMENT / 1000 : null,
    active: live ? phase : null,
  };
}

export function phaseBands(activeLabel: string | null = null): PhaseBand[] {
  return [
    {
      label: "DRYING",
      low: DRYING_BAND_F,
      high: MAILLARD_BAND_F,
      fill: activeLabel === "DRYING" ? "rgba(72, 176, 138, 0.40)" : "rgba(72, 176, 138, 0.16)",
      active: activeLabel === "DRYING",
    },
    {
      label: "MAILLARD",
      low: MAILLARD_BAND_F,
      high: DEVELOPMENT_BAND_F,
      fill: activeLabel === "MAILLARD" ? "rgba(232, 158, 52, 0.40)" : "rgba(232, 158, 52, 0.16)",
      active: activeLabel === "MAILLARD",
    },
    {
      label: "DEVELOPMENT",
      low: DEVELOPMENT_BAND_F,
      high: DEVELOPMENT_TOP_F,
      fill: activeLabel === "DEVELOPMENT" ? "rgba(214, 88, 118, 0.40)" : "rgba(214, 88, 118, 0.16)",
      active: activeLabel === "DEVELOPMENT",
    },
  ];
}

export function roastMarkers(
  _originMs: number,
  _samples: Sample[],
  events: RoastEvent[],
): { t: number; label: string }[] {
  return events.map((event) => ({
    t: event.t * 1000,
    label: event.event === "fc" ? "FC" : "SC",
  }));
}

export function plotSamples(samples: Sample[], rorWindowS = ROR_WINDOW_S): Sample[] {
  const cleaned = samples.map((sample) => {
    if (typeof sample.channels.active_f === "number" && sample.channels.active_f < 0) {
      return { t: sample.t, channels: { ...sample.channels, active_f: null } };
    }
    return sample;
  });
  let windowStart = 0;
  return cleaned.map((sample, index) => {
    const target = sample.t - rorWindowS * 1000;
    while (windowStart < index && cleaned[windowStart + 1].t <= target) windowStart += 1;
    return {
      t: sample.t,
      channels: { ...sample.channels, [ROR_SERIES]: roastRor(cleaned, index, windowStart) },
    };
  });
}

function roastRor(samples: Sample[], index: number, windowStart: number): number | null {
  const latest = beanTemp(samples[index]);
  if (latest == null) return null;
  const earlier = samples[windowStart] ?? samples[0];
  const earlierF = beanTemp(earlier);
  if (earlierF == null) return null;
  const dt = (samples[index].t - earlier.t) / 1000;
  if (dt < 1) return null;
  return ((latest - earlierF) / dt) * 60;
}

function beanTemp(sample: Sample): number | null {
  const active = sample.channels.active_f;
  if (typeof active === "number") return active;
  const bean = sample.channels.bt_f;
  return typeof bean === "number" ? bean : null;
}

export interface ProjectionPoint {
  t_s: number;
  bean_f: number;
}

export function roastProjection(
  samples: Sample[],
  originMs: number | null,
  live: boolean,
): ProjectionPoint[] {
  if (!live || originMs == null) return [];
  const beanSamples = samples.filter((sample) => beanTemp(sample) != null);
  if (beanSamples.length < PROJECTION_MIN_SAMPLES) return [];
  const last = samples[samples.length - 1];
  if (last.channels.roaster_state !== STATE_ROASTING) return [];
  const elapsedS = (last.t - originMs) / 1000;
  if (elapsedS < PROJECTION_GATE_S) return [];
  const nowF = beanTemp(last);
  const ror = last.channels[ROR_SERIES];
  if (nowF == null || typeof ror !== "number" || !Number.isFinite(ror)) return [];
  const projected = nowF + ror * (PROJECTION_LOOKAHEAD_S / 60);
  if (projected < PROJECTION_MIN_F) return [];
  return [
    { t_s: elapsedS, bean_f: nowF },
    { t_s: elapsedS + PROJECTION_LOOKAHEAD_S, bean_f: Math.min(projected, PROJECTION_MAX_F) },
  ];
}

export function projectionBeanAt(points: ProjectionPoint[], tS: number): number | null {
  if (points.length < 2) return null;
  const start = points[0];
  const end = points[points.length - 1];
  if (tS < start.t_s - 0.001 || tS > end.t_s + 0.001) return null;
  const span = end.t_s - start.t_s;
  if (span <= 0) return start.bean_f;
  const mix = (tS - start.t_s) / span;
  return start.bean_f + (end.bean_f - start.bean_f) * mix;
}

export interface TargetPoint {
  t_s: number;
  bean_f: number;
}

export function profileTargetPoints(payload: unknown): TargetPoint[] {
  if (!payload || typeof payload !== "object") return [];
  const points = (payload as { points?: unknown }).points;
  if (!Array.isArray(points)) return [];
  return points
    .map((point) => {
      if (!point || typeof point !== "object") return null;
      const t = (point as { t_s?: unknown }).t_s;
      const bean = (point as { bean_f?: unknown }).bean_f;
      if (typeof t !== "number" || typeof bean !== "number" || !Number.isFinite(t) || !Number.isFinite(bean)) {
        return null;
      }
      return { t_s: t, bean_f: bean };
    })
    .filter((point): point is TargetPoint => point != null)
    .sort((left, right) => left.t_s - right.t_s);
}

export function targetBeanAt(points: TargetPoint[], tS: number): number | null {
  if (points.length === 0) return null;
  if (tS <= points[0].t_s) return points[0].bean_f;
  const last = points[points.length - 1];
  if (tS >= last.t_s) return last.bean_f;
  for (let index = 1; index < points.length; index += 1) {
    const right = points[index];
    const left = points[index - 1];
    if (tS <= right.t_s) {
      const span = right.t_s - left.t_s;
      if (span <= 0) return right.bean_f;
      const mix = (tS - left.t_s) / span;
      return left.bean_f + (right.bean_f - left.bean_f) * mix;
    }
  }
  return last.bean_f;
}
