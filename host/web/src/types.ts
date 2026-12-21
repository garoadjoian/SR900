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
