export type ChannelKind = "number" | "enum" | "bits";

export interface ChannelOption {
  value: number;
  label: string;
}

export interface ChannelBit {
  bit: number;
  label: string;
}

export interface Channel {
  name: string;
  writable: boolean;
  kind: ChannelKind;
  min: number | null;
  max: number | null;
  options: ChannelOption[];
  bits: ChannelBit[];
  unknown: number | null;
  hint: string;
}

export type ChannelValues = Record<string, number | null>;

export interface Sample {
  t: number;
  channels: ChannelValues;
}

export interface RoastEvent {
  t: number;
  event: string;
  roast_time_s: number;
  active_f?: number | null;
  bt_f?: number | null;
  et_f?: number | null;
}

export interface RoastMetrics {
  ror_f_per_min: number | null;
  dtr_pct: number | null;
  phase: string;
  fc_t: number | null;
  sc_t: number | null;
  fc_roast_s: number | null;
  sc_roast_s: number | null;
  roast_started_t: number | null;
  notes: string;
  drying_f: number;
  ror_window_s: number;
  events: RoastEvent[];
}

export interface TargetPoint {
  t: number;
  f: number;
}
