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

DIST = Path(__file__).resolve().parent / "web" / "dist"
SNAPSHOT_HZ = 20
HISTORY_S = 10 * 60


LINK = web.AppKey("link", Link)
CLIENTS = web.AppKey("clients", set)
BROADCAST = web.AppKey("broadcast", asyncio.Task)
ORIGIN = web.AppKey("origin", float)
HISTORY = web.AppKey("history", list)


def build_app(link: Link) -> web.Application:
    app = web.Application()
    app[LINK] = link
    app[CLIENTS] = set()
    app[ORIGIN] = time.time()
    app[HISTORY] = []
    app.router.add_get("/", _index)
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
        sample = _snapshot_message(app[LINK])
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


def _snapshot_message(link: Link) -> dict[str, object]:
    return {"type": "snapshot", "t": time.time(), "channels": link.snapshot()}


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
    await socket.send_str(json.dumps(_snapshot_message(request.app[LINK])))
    try:
        async for message in socket:
            if message.type != WSMsgType.TEXT:
                continue
            await _handle_client(request.app[LINK], socket, message.data)
    finally:
        request.app[CLIENTS].discard(socket)
    return socket


async def _handle_client(link: Link, socket: web.WebSocketResponse, raw: str) -> None:
    try:
        data = json.loads(raw)
    except json.JSONDecodeError:
        await socket.send_str(json.dumps({"type": "error", "message": "bad json"}))
        return
    if data.get("type") != "set":
        await socket.send_str(json.dumps({"type": "error", "message": "unknown message"}))
        return
    channel = str(data.get("channel", ""))
    try:
        link.set_writable(channel, data.get("value"))
    except ValueError as exc:
        await socket.send_str(json.dumps({"type": "error", "message": str(exc)}))
        return
    await socket.send_str(
        json.dumps({"type": "ok", "channel": channel, "value": link.snapshot().get(channel)})
    )


def _parse_http(value: str) -> tuple[str, int]:
    host, port = value.rsplit(":", 1)
    return host, int(port)


async def _async_main(args: argparse.Namespace) -> None:
    http_host, http_port = _parse_http(args.http)
    link = Link(args.bridge, args.port, command_hz=args.command_hz, log_path=args.log)
    await link.start()
    app = build_app(link)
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
    args = parser.parse_args()
    try:
        asyncio.run(_async_main(args))
    except KeyboardInterrupt:
        return
