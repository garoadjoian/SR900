import type { Channel } from "./types";

export function formatValue(channel: Channel | undefined, value: number | null | undefined): string {
  if (!channel || value == null) return "—";
  if (channel.unknown != null && value === channel.unknown) return "unknown";
  if (channel.kind === "enum") {
    const match = channel.options.find((option) => option.value === value);
    return match ? match.label : String(value);
  }
  if (channel.kind === "bits") {
    const names = channel.bits
      .filter((bit) => (value & (1 << bit.bit)) !== 0)
      .map((bit) => bit.label);
    return names.length ? names.join(" · ") : "clear";
  }
  return String(value);
}

export function unitFor(name: string): string {
  if (name === "bt_f" || name === "et_f" || name === "active_f" || name === "base_temp_f") {
    return "°F";
  }
  if (name === "roast_time_s" || name === "status_age_ms") return name === "status_age_ms" ? "ms" : "s";
  if (name === "control_loopback_latency_cycles") return "cyc";
  return "";
}
