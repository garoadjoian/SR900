"""HTTP and WebSocket server for the SR900 dashboard."""

from __future__ import annotations

import argparse
import asyncio
import contextlib
import json
import time
from pathlib import Path

from aiohttp import WSMsgType, web

from host.channels import catalog
from host.link import COMMAND_HZ, Link
from host.roast import DRYING_F_DEFAULT, ROR_WINDOW_S_DEFAULT, RoastSession

DIST = Path(__file__).resolve().parent / "web" / "dist"
PROFILES = Path(__file__).resolve().parent / "profiles"
SNAPSHOT_HZ = 20
HISTORY_S = 10 * 60


LINK = web.AppKey("link", Link)
ROAST = web.AppKey("roast", RoastSession)
CLIENTS = web.AppKey("clients", set)
BROADCAST = web.AppKey("broadcast", asyncio.Task)
ORIGIN = web.AppKey("origin", float)
HISTORY = web.AppKey("history", list)


def build_app(link: Link, roast: RoastSession | None = None) -> web.Application:
    app = web.Application()
    app[LINK] = link
    app[ROAST] = roast if roast is not None else RoastSession()
    app[CLIENTS] = set()
    app[ORIGIN] = time.time()
    app[HISTORY] = []
    app.router.add_get("/", _index)
    app.router.add_get("/export", _export)
    app.router.add_get("/profiles/default", _default_profile)
    app.router.add_post("/profiles", _upload_profile)
    app.router.add_get("/ws", _websocket)
    if (DIST / "assets").is_dir():
        app.router.add_static("/assets", DIST / "assets")
    app.on_startup.append(_start_broadcast)
    app.on_cleanup.append(_stop_broadcast)
    return app


async def _index(_request: web.Request) -> web.StreamResponse:
    index = DIST / "index.html"
    if not index.is_file():
        return web.Response(
            text="Dashboard is not built. In host/web run: npm install && npm run build",
            status=503,
        )
    return web.FileResponse(index)


async def _export(request: web.Request) -> web.StreamResponse:
    payload = request.app[ROAST].export(request.app[LINK].snapshot())
    return web.json_response(payload)


def _profile_filename(name: str) -> str:
    cleaned = "".join(ch if ch.isalnum() or ch in "-_" else "_" for ch in name).strip("_")
    return f"{cleaned or 'profile'}.json"


def _read_profile(path: Path) -> dict[str, object] | None:
    if not path.is_file():
        return None
    try:
        payload = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return None
    if not isinstance(payload, dict) or not isinstance(payload.get("name"), str) or not isinstance(payload.get("points"), list):
        return None
    return payload


async def _default_profile(_request: web.Request) -> web.StreamResponse:
    payload = _read_profile(PROFILES / "default.json")
    if payload is None:
        return web.json_response({"error": "default profile is missing"}, status=404)
    return web.json_response(payload)


async def _upload_profile(request: web.Request) -> web.StreamResponse:
    try:
        payload = await request.json()
    except json.JSONDecodeError:
        return web.json_response({"error": "profile must be JSON"}, status=400)
    if not isinstance(payload, dict) or not isinstance(payload.get("name"), str) or not isinstance(payload.get("points"), list):
        return web.json_response({"error": "profile needs a name and points"}, status=400)
    PROFILES.mkdir(parents=True, exist_ok=True)
    filename = _profile_filename(payload["name"])
    (PROFILES / filename).write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
    return web.json_response({"ok": True, "file": filename, "name": payload["name"]})


async def _start_broadcast(app: web.Application) -> None:
    app[BROADCAST] = asyncio.create_task(_broadcast(app))


async def _stop_broadcast(app: web.Application) -> None:
    task = app.get(BROADCAST)
    if task is None:
        return
    task.cancel()
    with contextlib.suppress(asyncio.CancelledError):
        await task


async def _broadcast(app: web.Application) -> None:
    period = 1.0 / SNAPSHOT_HZ
    while True:
        sample = _snapshot_message(app[LINK], app[ROAST])
        _remember(app, sample)
        payload = json.dumps(sample)
        dead: list[web.WebSocketResponse] = []
        for client in list(app[CLIENTS]):
            try:
                await client.send_str(payload)
            except (ConnectionError, RuntimeError):
                dead.append(client)
        for client in dead:
            app[CLIENTS].discard(client)
        await asyncio.sleep(period)


def _snapshot_message(link: Link, roast: RoastSession) -> dict[str, object]:
    channels = link.snapshot()
    now = time.time()
    roast.update(now, channels)
    return {
        "type": "snapshot",
        "t": now,
        "channels": channels,
        "metrics": roast.metrics(channels),
        "telemetry_age_ms": link.telemetry_age_ms(),
    }


def _remember(app: web.Application, sample: dict[str, object]) -> None:
    history = app[HISTORY]
    history.append(sample)
    cutoff = float(sample["t"]) - HISTORY_S
    while history and float(history[0]["t"]) < cutoff:
        history.pop(0)


async def _websocket(request: web.Request) -> web.WebSocketResponse:
    socket = web.WebSocketResponse()
    await socket.prepare(request)
    request.app[CLIENTS].add(socket)
    await socket.send_str(json.dumps({"type": "catalog", "channels": catalog()}))
    await socket.send_str(
        json.dumps(
            {
                "type": "history",
                "origin": request.app[ORIGIN],
                "samples": request.app[HISTORY],
            }
        )
    )
    await socket.send_str(json.dumps(_snapshot_message(request.app[LINK], request.app[ROAST])))
    try:
        async for message in socket:
            if message.type != WSMsgType.TEXT:
                continue
            await _handle_client(request.app[LINK], request.app[ROAST], socket, message.data)
    finally:
        request.app[CLIENTS].discard(socket)
    return socket


async def _handle_client(
    link: Link,
    roast: RoastSession,
    socket: web.WebSocketResponse,
    raw: str,
) -> None:
    try:
        data = json.loads(raw)
    except json.JSONDecodeError:
        await socket.send_str(json.dumps({"type": "error", "message": "bad json"}))
        return
    kind = data.get("type")
    if kind == "set":
        channel = str(data.get("channel", ""))
        try:
            link.set_writable(channel, data.get("value"))
        except ValueError as exc:
            await socket.send_str(json.dumps({"type": "error", "message": str(exc)}))
            return
        await socket.send_str(
            json.dumps({"type": "ok", "channel": channel, "value": link.snapshot().get(channel)})
        )
        return
    if kind == "mark":
        event_name = str(data.get("event", ""))
        snapshot = link.snapshot()
        if snapshot.get("roaster_state") != 1:
            await socket.send_str(json.dumps({"type": "error", "message": "crack marks are only allowed while roasting"}))
            return
        try:
            event = roast.mark(event_name, time.time(), snapshot)
        except ValueError as exc:
            await socket.send_str(json.dumps({"type": "error", "message": str(exc)}))
            return
        await socket.send_str(json.dumps({"type": "ok", "event": event}))
        return
    if kind == "notes":
        roast.set_notes(str(data.get("text", "")))
        await socket.send_str(json.dumps({"type": "ok", "notes": roast.notes}))
        return
    if kind == "export":
        await socket.send_str(json.dumps({"type": "export", **roast.export(link.snapshot())}))
        return
    await socket.send_str(json.dumps({"type": "error", "message": "unknown message"}))


def _parse_http(value: str) -> tuple[str, int]:
    host, port = value.rsplit(":", 1)
    return host, int(port)


async def _async_main(args: argparse.Namespace) -> None:
    http_host, http_port = _parse_http(args.http)
    events_path = None
    if args.log is not None:
        events_path = args.log.with_suffix(args.log.suffix + ".events.csv")
    link = Link(args.bridge, args.port, command_hz=args.command_hz, log_path=args.log)
    roast = RoastSession(
        drying_f=args.drying_f,
        ror_window_s=args.ror_window_s,
        events_path=events_path,
    )
    await link.start()
    app = build_app(link, roast)
    runner = web.AppRunner(app)
    await runner.setup()
    site = web.TCPSite(runner, http_host, http_port)
    await site.start()
    print(f"Dashboard http://{http_host}:{http_port}")
    print(f"Commands to {args.bridge}:{args.port} at {args.command_hz:g} Hz")
    try:
        await asyncio.Event().wait()
    finally:
        await runner.cleanup()
        await link.stop()


def main() -> None:
    parser = argparse.ArgumentParser(description="SR900 link service and dashboard")
    parser.add_argument("--bridge", default="sr900-bridge.local")
    parser.add_argument("--port", type=int, default=9050)
    parser.add_argument("--http", default="127.0.0.1:8080")
    parser.add_argument("--command-hz", type=float, default=COMMAND_HZ)
    parser.add_argument("--log", type=Path, default=None)
    parser.add_argument("--drying-f", type=int, default=DRYING_F_DEFAULT)
    parser.add_argument("--ror-window-s", type=float, default=ROR_WINDOW_S_DEFAULT)
    args = parser.parse_args()
    try:
        asyncio.run(_async_main(args))
    except KeyboardInterrupt:
        return
