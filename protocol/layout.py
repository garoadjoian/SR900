"""Load generated .command / .telemetry listings and pack or unpack packets."""

from __future__ import annotations

import struct
import zlib
from dataclasses import dataclass
from pathlib import Path

PROTOCOL_DIR = Path(__file__).resolve().parent

TYPE_STRUCT = {
    "u8": "B",
    "u16": "H",
    "u32": "I",
    "i16": "h",
}


@dataclass(frozen=True)
class Field:
    offset: int
    size: int
    type: str
    role: str
    name: str


@dataclass(frozen=True)
class Layout:
    name: str
    packet_bytes: int
    version: int
    packet_type: int
    layout_crc: int
    fields: tuple[Field, ...]

    @property
    def payload_fields(self) -> tuple[Field, ...]:
        return tuple(f for f in self.fields if f.role not in {"header", "trailer"})


def _parse_listing(path: Path) -> Layout:
    packet_bytes = 0
    version = 0
    packet_type = 0
    fields: list[Field] = []
    name = path.name
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line:
            continue
        if line.startswith("# packet_bytes:"):
            packet_bytes = int(line.split(":", 1)[1].strip())
            continue
        if line.startswith("# version:"):
            version = int(line.split(":", 1)[1].strip())
            continue
        if line.startswith("# type:"):
            packet_type = int(line.split(":", 1)[1].strip())
            continue
        if line.startswith("#"):
            continue
        offset, size, type_name, role, field_name = line.split()
        fields.append(
            Field(int(offset), int(size), type_name, role, field_name)
        )
    listing = path.read_bytes()
    layout_crc = zlib.crc32(listing) & 0xFFFFFFFF
    crc_path = path.with_name(f"CRC.{path.name}")
    expected = int(crc_path.read_text(encoding="utf-8").strip(), 16)
    if layout_crc != expected:
        raise ValueError(f"{path.name} CRC mismatch: file 0x{layout_crc:08X} vs {crc_path.name} 0x{expected:08X}")
    return Layout(name, packet_bytes, version, packet_type, layout_crc, tuple(fields))


def load_command() -> Layout:
    return _parse_listing(PROTOCOL_DIR / "command")


def load_telemetry() -> Layout:
    return _parse_listing(PROTOCOL_DIR / "telemetry")


def pack(layout: Layout, values: dict[str, int], seq: int) -> bytes:
    buf = bytearray(layout.packet_bytes)
    by_name = {field.name: field for field in layout.fields}
    values = dict(values)
    values["magic"] = 0x5253
    values["version"] = layout.version
    values["type"] = layout.packet_type
    values["seq"] = seq
    values["layout_crc"] = layout.layout_crc
    for field in layout.fields:
        if field.name == "crc32":
            continue
        if field.name not in values:
            raise KeyError(f"missing field {field.name}")
        struct.pack_into("<" + TYPE_STRUCT[field.type], buf, field.offset, int(values[field.name]))
    crc = zlib.crc32(buf[:-4]) & 0xFFFFFFFF
    struct.pack_into("<I", buf, layout.packet_bytes - 4, crc)
    return bytes(buf)


def unpack(layout: Layout, packet: bytes) -> dict[str, int]:
    if len(packet) != layout.packet_bytes:
        raise ValueError("bad length")
    if packet[0:2] != b"SR" or packet[2] != layout.version or packet[3] != layout.packet_type:
        raise ValueError("bad header")
    got_crc = struct.unpack_from("<I", packet, layout.packet_bytes - 4)[0]
    if got_crc != (zlib.crc32(packet[:-4]) & 0xFFFFFFFF):
        raise ValueError("bad packet crc")
    values = {}
    for field in layout.fields:
        values[field.name] = struct.unpack_from("<" + TYPE_STRUCT[field.type], packet, field.offset)[0]
    if values["layout_crc"] != layout.layout_crc:
        raise ValueError("bad layout crc")
    return values
