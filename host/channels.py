"""Named channels exposed by the link service and the dashboard."""

from __future__ import annotations

from dataclasses import dataclass

from protocol.layout import load_command, load_telemetry

BLE_STATE = (
    (0, "scanning"),
    (1, "connecting"),
    (2, "handshake"),
    (3, "ready"),
)
ROASTER_STATE = (
    (0, "idle"),
    (1, "roasting"),
    (2, "cooling"),
    (255, "unknown"),
)
MODE = (
    (0, "idle"),
    (1, "roast"),
    (2, "cool"),
    (3, "stop"),
)
FAULT_BITS = (
    (0, "WATCHDOG"),
    (1, "BLE_DOWN"),
    (2, "TOKEN"),
    (3, "WIFI_DOWN"),
    (4, "HANDSHAKE"),
    (5, "LOCAL_COOL"),
    (6, "CMD_RANGE"),
    (7, "SETTINGS_TIMEOUT"),
)


@dataclass(frozen=True)
class Channel:
    name: str
    writable: bool
    kind: str
    field: str | None = None
    minimum: int | None = None
    maximum: int | None = None
    options: tuple[tuple[int, str], ...] = ()
    bits: tuple[tuple[int, str], ...] = ()
    unknown: int | None = None
    hint: str = ""


def _writable() -> tuple[Channel, ...]:
    return (
        Channel("mode.cmd", True, "enum", "mode", 0, 3, MODE),
        Channel("heat.cmd", True, "number", "heat", 0, 9),
        Channel("fan.cmd", True, "number", "fan", 0, 9),
        Channel("roast_min.cmd", True, "number", "roast_min", 0, 15, hint="0 uses 15 min"),
        Channel("cool_min.cmd", True, "number", "cool_min", 0, 15, hint="0 uses 4 min"),
        Channel("flags.cmd", True, "number", "flags", 0, 255, hint="reserved"),
    )


def _readonly() -> tuple[Channel, ...]:
    extras = {
        "ble_state": Channel("ble_state", False, "enum", options=BLE_STATE),
        "roaster_state": Channel("roaster_state", False, "enum", options=ROASTER_STATE),
        "bt_f": Channel("bt_f", False, "number", unknown=-1),
        "et_f": Channel("et_f", False, "number", unknown=-1),
        "fault_bits": Channel("fault_bits", False, "bits", bits=FAULT_BITS),
    }
    channels: list[Channel] = [
        Channel("telemetry_seq", False, "number"),
        Channel("control_loopback_latency_cycles", False, "number"),
    ]
    for field in load_telemetry().fields:
        if field.role != "readonly":
            continue
        channels.append(extras.get(field.name, Channel(field.name, False, "number")))
    return tuple(channels)


CHANNELS: tuple[Channel, ...] = _writable() + _readonly()
BY_NAME: dict[str, Channel] = {channel.name: channel for channel in CHANNELS}
WRITABLE_FIELDS: tuple[str, ...] = tuple(
    channel.field for channel in CHANNELS if channel.writable and channel.field
)


def catalog() -> list[dict[str, object]]:
    """JSON catalog sent to the dashboard."""
    items = []
    for channel in CHANNELS:
        items.append(
            {
                "name": channel.name,
                "writable": channel.writable,
                "kind": channel.kind,
                "min": channel.minimum,
                "max": channel.maximum,
                "options": [{"value": value, "label": label} for value, label in channel.options],
                "bits": [{"bit": bit, "label": label} for bit, label in channel.bits],
                "unknown": channel.unknown,
                "hint": channel.hint,
            }
        )
    return items


def writable_field_names() -> list[str]:
    """Writable command field names from the generated listing."""
    return [field.name for field in load_command().fields if field.role == "writable"]


def telemetry_field_names() -> list[str]:
    """Readonly telemetry field names from the generated listing."""
    return [field.name for field in load_telemetry().fields if field.role == "readonly"]
