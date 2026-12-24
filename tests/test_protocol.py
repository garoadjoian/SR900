"""Protocol schema, listing CRC, and pack/unpack tests."""

from __future__ import annotations

import sys
import unittest
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT / "tools"))

import gen_protocol  # noqa: E402
from protocol.layout import load_command, load_telemetry, pack, unpack  # noqa: E402

PROTOCOL = ROOT / "protocol"
HEADER = ROOT / "firmware" / "include" / "protocol_generated.h"

COMMAND_VALUES = {
    "control_loopback_cmd": 3,
    "mode": 1,
    "heat": 5,
    "fan": 4,
    "roast_min": 15,
    "cool_min": 4,
    "flags": 0,
    "auto_stop_code": 9,
    "cool_fan": 3,
    "settings": 66,
    "settings_seq": 1,
}

TELEMETRY_VALUES = {
    "control_loopback_fb": 3,
    "status_seq": 9,
    "ble_state": 3,
    "roaster_state": 1,
    "bt_f": 350,
    "et_f": 410,
    "heat": 5,
    "fan": 4,
    "roast_time_s": 90,
    "status_age_ms": 120,
    "fault_bits": 0,
    "rx_crc_errors": 0,
    "active_f": 348,
    "event_bits": 0,
    "last_reply": 0,
    "base_temp_f": -1,
    "fw_major": 2,
    "fw_minor": 6,
    "fw_patch": 6,
    "ble_chip": 32,
    "thermistor_flag": 1,
}


def _crc_file(name: str) -> int:
    return int((PROTOCOL / name).read_text(encoding="utf-8").strip(), 16)


class ProtocolTests(unittest.TestCase):
    def test_generator_is_idempotent(self) -> None:
        before = {
            path.name: path.read_bytes()
            for path in (
                PROTOCOL / "command",
                PROTOCOL / "telemetry",
                PROTOCOL / "CRC.command",
                PROTOCOL / "CRC.telemetry",
                HEADER,
            )
        }
        gen_protocol.generate()
        after = {name: (PROTOCOL / name).read_bytes() if name != HEADER.name else HEADER.read_bytes()
                 for name in before}
        self.assertEqual(before, after)

    def test_listing_crc_matches_crc_files(self) -> None:
        for listing_name, crc_name in (("command", "CRC.command"), ("telemetry", "CRC.telemetry")):
            listing = (PROTOCOL / listing_name).read_bytes()
            self.assertEqual(zlib.crc32(listing) & 0xFFFFFFFF, _crc_file(crc_name))

    def test_generated_header_embeds_layout_crcs(self) -> None:
        header = HEADER.read_text(encoding="utf-8")
        self.assertIn(f"COMMAND_LAYOUT_CRC = 0x{_crc_file('CRC.command'):08X}u", header)
        self.assertIn(f"TELEMETRY_LAYOUT_CRC = 0x{_crc_file('CRC.telemetry'):08X}u", header)
        self.assertIn("struct Command", header)
        self.assertIn("struct Telemetry", header)
        self.assertIn("uint8_t heat;", header)
        self.assertIn("uint8_t auto_stop_code;", header)
        self.assertIn("int16_t active_f;", header)

    def test_listings_match_schema_field_order(self) -> None:
        schema = gen_protocol.load_schema(PROTOCOL / "schema.yaml")
        command = load_command()
        telemetry = load_telemetry()
        command_names = [field["name"] for field in schema["header"] + schema["command"] + schema["trailer"]]
        telemetry_names = [field["name"] for field in schema["header"] + schema["telemetry"] + schema["trailer"]]
        self.assertEqual([field.name for field in command.fields], command_names)
        self.assertEqual([field.name for field in telemetry.fields], telemetry_names)
        self.assertEqual(command.packet_bytes, 30)
        self.assertEqual(telemetry.packet_bytes, 53)
        self.assertEqual(command.version, 4)
        self.assertEqual(telemetry.version, 4)

    def test_command_round_trip(self) -> None:
        layout = load_command()
        packet = pack(layout, COMMAND_VALUES, seq=7)
        fields = unpack(layout, packet)
        self.assertEqual(len(packet), 30)
        self.assertEqual(fields["seq"], 7)
        self.assertEqual(fields["heat"], 5)
        self.assertEqual(fields["auto_stop_code"], 9)
        self.assertEqual(fields["settings"], 66)
        self.assertEqual(fields["layout_crc"], layout.layout_crc)
        self.assertEqual(fields["crc32"], zlib.crc32(packet[:-4]) & 0xFFFFFFFF)

    def test_telemetry_round_trip_signed_temps(self) -> None:
        layout = load_telemetry()
        values = dict(TELEMETRY_VALUES)
        values["bt_f"] = -1
        values["et_f"] = -1
        values["active_f"] = -1
        packet = pack(layout, values, seq=1)
        fields = unpack(layout, packet)
        self.assertEqual(len(packet), 53)
        self.assertEqual(fields["bt_f"], -1)
        self.assertEqual(fields["et_f"], -1)
        self.assertEqual(fields["active_f"], -1)
        self.assertEqual(fields["status_seq"], 9)
        self.assertEqual(fields["ble_chip"], 32)

    def test_rejects_bad_length_magic_version_crc_and_layout(self) -> None:
        layout = load_command()
        packet = pack(layout, COMMAND_VALUES, seq=7)

        with self.assertRaisesRegex(ValueError, "bad length"):
            unpack(layout, packet[:-1])

        bad_magic = bytearray(packet)
        bad_magic[0] = ord("X")
        with self.assertRaisesRegex(ValueError, "bad header"):
            unpack(layout, bytes(bad_magic))

        bad_version = bytearray(packet)
        bad_version[2] = 2
        with self.assertRaisesRegex(ValueError, "bad header"):
            unpack(layout, bytes(bad_version))

        bad_crc = bytearray(packet)
        bad_crc[17] ^= 0x01
        with self.assertRaisesRegex(ValueError, "bad packet crc"):
            unpack(layout, bytes(bad_crc))

        bad_layout = bytearray(packet)
        bad_layout[8] ^= 0xFF
        crc = zlib.crc32(bad_layout[:-4]) & 0xFFFFFFFF
        bad_layout[-4:] = crc.to_bytes(4, "little")
        with self.assertRaisesRegex(ValueError, "bad layout crc"):
            unpack(layout, bytes(bad_layout))


if __name__ == "__main__":
    unittest.main()
