#!/usr/bin/env python3
"""Generate packet listings, layout CRCs, and the firmware C++ codec from schema.yaml."""

from __future__ import annotations

import argparse
import sys
import zlib
from pathlib import Path

try:
    import yaml
except ImportError as exc:  # pragma: no cover
    raise SystemExit("PyYAML is required: python -m pip install pyyaml") from exc

def repo_root() -> Path:
    try:
        return Path(__file__).resolve().parents[1]
    except NameError:
        cwd = Path.cwd()
        if (cwd / "platformio.ini").exists():
            return cwd.parent
        return cwd


ROOT = repo_root()
SCHEMA_PATH = ROOT / "protocol" / "schema.yaml"
PROTOCOL_DIR = ROOT / "protocol"
HEADER_PATH = ROOT / "firmware" / "include" / "protocol_generated.h"

TYPE_SIZE = {
    "u8": 1,
    "u16": 2,
    "u32": 4,
    "i16": 2,
}

CPP_TYPE = {
    "u8": "uint8_t",
    "u16": "uint16_t",
    "u32": "uint32_t",
    "i16": "int16_t",
}

PY_STRUCT = {
    "u8": "B",
    "u16": "H",
    "u32": "I",
    "i16": "h",
}


def load_schema(path: Path) -> dict:
    with path.open("r", encoding="utf-8") as fh:
        data = yaml.safe_load(fh)
    if not isinstance(data, dict):
        raise SystemExit(f"{path} must contain a mapping")
    return data


def fields_for(schema: dict, packet: str) -> list[dict]:
    fields: list[dict] = []
    offset = 0
    for section in ("header", packet, "trailer"):
        for raw in schema[section]:
            field = dict(raw)
            type_name = field["type"]
            if type_name not in TYPE_SIZE:
                raise SystemExit(f"unsupported type {type_name} on {field['name']}")
            field["size"] = TYPE_SIZE[type_name]
            field["offset"] = offset
            field["section"] = section
            fields.append(field)
            offset += field["size"]
    return fields


def listing_text(packet: str, fields: list[dict], packet_type: int, version: int) -> str:
    lines = [
        f"# {packet}",
        f"# packet_bytes: {fields[-1]['offset'] + fields[-1]['size']}",
        f"# version: {version}",
        f"# type: {packet_type}",
        "# endian: little",
        "# packet_crc: crc32 over every byte before the crc32 field",
        "# layout_crc: crc32 of this file; carried in the packet header",
        "# offset size type role name",
    ]
    for field in fields:
        role = field.get("role", field["section"])
        lines.append(
            f"{field['offset']:<6} {field['size']:<4} {field['type']:<4} {role:<9} {field['name']}"
        )
    return "\n".join(lines) + "\n"


def crc32_bytes(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def write_text(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8", newline="\n")


def cpp_struct(name: str, fields: list[dict]) -> str:
    lines = ["#pragma pack(push, 1)", f"struct {name} {{"]
    for field in fields:
        lines.append(f"  {CPP_TYPE[field['type']]} {field['name']};")
    lines.append("};")
    lines.append("#pragma pack(pop)")
    return "\n".join(lines)


def emit_codec(packet: str, struct_name: str, fields: list[dict], packet_type: int,
               layout_crc: int, version: int) -> str:
    size = fields[-1]["offset"] + fields[-1]["size"]
    crc_off = fields[-1]["offset"]
    lines = [
        f"static constexpr size_t {packet.upper()}_PACKET_LEN = {size};",
        f"static constexpr uint32_t {packet.upper()}_LAYOUT_CRC = 0x{layout_crc:08X}u;",
        "",
        f"inline bool decode_{packet}(const uint8_t *buf, size_t len, {struct_name} *out) {{",
        f"  if (len != {packet.upper()}_PACKET_LEN || out == nullptr) {{",
        "    return false;",
        "  }",
        "  if (buf[0] != 'S' || buf[1] != 'R') {",
        "    return false;",
        "  }",
        f"  if (buf[2] != {version} || buf[3] != {packet_type}) {{",
        "    return false;",
        "  }",
        f"  const uint32_t got_crc = protocol_get_u32(buf + {crc_off});",
        f"  if (got_crc != protocol_crc32(buf, {crc_off})) {{",
        "    return false;",
        "  }",
        f"  const uint32_t got_layout = protocol_get_u32(buf + 8);",
        f"  if (got_layout != {packet.upper()}_LAYOUT_CRC) {{",
        "    return false;",
        "  }",
        f"  memcpy(out, buf, {packet.upper()}_PACKET_LEN);",
        "  return true;",
        "}",
        "",
        f"inline size_t encode_{packet}({struct_name} pkt, uint8_t *buf, size_t cap) {{",
        f"  if (buf == nullptr || cap < {packet.upper()}_PACKET_LEN) {{",
        "    return 0;",
        "  }",
        "  pkt.magic = PROTOCOL_MAGIC;",
        f"  pkt.version = {version};",
        f"  pkt.type = {packet_type};",
        f"  pkt.layout_crc = {packet.upper()}_LAYOUT_CRC;",
        f"  memcpy(buf, &pkt, {packet.upper()}_PACKET_LEN);",
        f"  const uint32_t crc = protocol_crc32(buf, {crc_off});",
        f"  protocol_put_u32(buf + {crc_off}, crc);",
        f"  return {packet.upper()}_PACKET_LEN;",
        "}",
    ]
    return "\n".join(lines)


def generate(schema_path: Path = SCHEMA_PATH) -> None:
    schema = load_schema(schema_path)
    version = int(schema["protocol"]["version"])
    command_fields = fields_for(schema, "command")
    telemetry_fields = fields_for(schema, "telemetry")

    command_listing = listing_text("command", command_fields, 1, version)
    telemetry_listing = listing_text("telemetry", telemetry_fields, 2, version)
    write_text(PROTOCOL_DIR / "command", command_listing)
    write_text(PROTOCOL_DIR / "telemetry", telemetry_listing)

    command_crc = crc32_bytes(command_listing.encode("utf-8"))
    telemetry_crc = crc32_bytes(telemetry_listing.encode("utf-8"))
    write_text(PROTOCOL_DIR / "CRC.command", f"0x{command_crc:08X}\n")
    write_text(PROTOCOL_DIR / "CRC.telemetry", f"0x{telemetry_crc:08X}\n")

    header = f"""#pragma once

// Generated by tools/gen_protocol.py from protocol/schema.yaml. Do not edit.

#include <stddef.h>
#include <stdint.h>
#include <string.h>

static constexpr uint16_t PROTOCOL_MAGIC = 0x5253;  // 'S','R' little-endian
static constexpr uint8_t PROTOCOL_VERSION = {version};
static constexpr uint8_t PKT_TYPE_COMMAND = 1;
static constexpr uint8_t PKT_TYPE_TELEMETRY = 2;

inline uint32_t protocol_get_u32(const uint8_t *p) {{
  return static_cast<uint32_t>(p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24));
}}

inline void protocol_put_u32(uint8_t *p, uint32_t v) {{
  p[0] = static_cast<uint8_t>(v & 0xFF);
  p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
  p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
  p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}}

#if defined(ARDUINO)
#include <Arduino.h>
#endif

#if defined(ESP_PLATFORM) || defined(ARDUINO_ARCH_ESP32)
#include <esp_crc.h>
inline uint32_t protocol_crc32(const uint8_t *data, size_t len) {{
  return esp_crc32_le(0, data, static_cast<uint32_t>(len));
}}
#else
inline uint32_t protocol_crc32(const uint8_t *data, size_t len) {{
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; ++i) {{
    crc ^= data[i];
    for (int b = 0; b < 8; ++b) {{
      const uint32_t mask = -(crc & 1u);
      crc = (crc >> 1) ^ (0xEDB88320u & mask);
    }}
  }}
  return ~crc;
}}
#endif

{cpp_struct("Command", command_fields)}

static_assert(sizeof(Command) == {command_fields[-1]['offset'] + command_fields[-1]['size']},
              "Command packet size mismatch");

{cpp_struct("Telemetry", telemetry_fields)}

static_assert(sizeof(Telemetry) == {telemetry_fields[-1]['offset'] + telemetry_fields[-1]['size']},
              "Telemetry packet size mismatch");

{emit_codec("command", "Command", command_fields, 1, command_crc, version)}

{emit_codec("telemetry", "Telemetry", telemetry_fields, 2, telemetry_crc, version)}
"""
    write_text(HEADER_PATH, header)
    print(f"wrote {PROTOCOL_DIR / 'command'}")
    print(f"wrote {PROTOCOL_DIR / 'telemetry'}")
    print(f"wrote {PROTOCOL_DIR / 'CRC.command'} = 0x{command_crc:08X}")
    print(f"wrote {PROTOCOL_DIR / 'CRC.telemetry'} = 0x{telemetry_crc:08X}")
    print(f"wrote {HEADER_PATH}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--schema", type=Path, default=SCHEMA_PATH)
    args = parser.parse_args()
    generate(args.schema)
    return 0


# PlatformIO pre-script entry point.
if __name__ == "__main__":
    sys.exit(main())
else:
    try:
        Import("env")  # type: ignore[name-defined]  # noqa: F821
    except Exception:
        pass
    else:
        generate()
