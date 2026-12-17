#!/usr/bin/env python3
"""Connect a simulated device, send heartbeats, and print pushed events."""

import argparse
import asyncio
import getpass
import json
from datetime import datetime, timezone

import websockets
from websockets.exceptions import ConnectionClosed


def websocket_url(base_url: str, device_id: str) -> str:
    base = base_url.rstrip("/")
    if base.startswith("https://"):
        base = "wss://" + base[len("https://") :]
    elif base.startswith("http://"):
        base = "ws://" + base[len("http://") :]
    elif not base.startswith(("ws://", "wss://")):
        raise ValueError("Base URL must start with http:// or https://")
    return f"{base}/ws/{device_id}"


async def heartbeat_loop(ws, interval: int) -> None:
    while True:
        await asyncio.sleep(interval)
        await ws.send(
            json.dumps(
                {
                    "type": "heartbeat",
                    "client_time": datetime.now(timezone.utc).isoformat(),
                }
            )
        )


async def run(args: argparse.Namespace) -> None:
    token = getpass.getpass(f"Token for {args.device_id}: ")
    url = websocket_url(args.base_url, args.device_id)
    print(f"Connecting to {url}")

    heartbeat_task = None
    seen_message_ids: set[str] = set()
    try:
        async with websockets.connect(url, ping_interval=20, ping_timeout=20) as ws:
            await ws.send(json.dumps({"type": "authenticate", "token": token}))
            first = json.loads(await ws.recv())
            print("Server:", json.dumps(first, ensure_ascii=False))
            if first.get("type") != "connected":
                raise RuntimeError(f"Unexpected server response: {first!r}")

            interval = args.heartbeat_interval or int(
                first.get("heartbeat_interval_seconds", 20)
            )
            if interval < 1:
                raise ValueError("Heartbeat interval must be at least one second")

            if not args.disable_heartbeats:
                heartbeat_task = asyncio.create_task(heartbeat_loop(ws, interval))
                print(f"Sending application heartbeat every {interval}s.")
            else:
                print("Application heartbeats DISABLED (stale-connection test mode).")
            print("Listening for messages and presence changes. Press Ctrl+C to stop.")

            async for raw in ws:
                event = json.loads(raw)
                event_type = event.get("type")

                if event_type == "pong":
                    print(f"Heartbeat acknowledged by server: {event.get('server_time')}")
                    continue
                if event_type == "presence":
                    state = "ONLINE" if event.get("online") else "OFFLINE"
                    print(f"\nPresence: {event.get('device_id')} is now {state}")
                    continue
                if event_type == "delivery_update":
                    print(
                        f"\nMessage {event.get('message_id')} "
                        f"is {event.get('status')}"
                    )
                    continue

                if event_type == "message":
                    message_id = event.get("message_id")
                    if message_id and message_id in seen_message_ids:
                        print(f"Duplicate delivery ignored locally: {message_id}")
                        await ws.send(json.dumps({"type": "ack", "message_id": message_id}))
                        continue
                    if message_id:
                        seen_message_ids.add(message_id)
                    print("Received:", json.dumps(event, ensure_ascii=False, indent=2))
                    if message_id:
                        await ws.send(json.dumps({"type": "ack", "message_id": message_id}))
                        if args.auto_read:
                            await ws.send(json.dumps({"type": "read", "message_id": message_id}))
                    continue

                print("Received:", json.dumps(event, ensure_ascii=False, indent=2))
    except ConnectionClosed as exc:
        if exc.code == 4001:
            print(f"Server marked this device offline: {exc.reason or 'heartbeat timeout'}")
        else:
            print(f"WebSocket closed (code={exc.code}, reason={exc.reason!r}).")
    finally:
        if heartbeat_task is not None:
            heartbeat_task.cancel()
            try:
                await heartbeat_task
            except asyncio.CancelledError:
                pass


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base-url", default="http://127.0.0.1:8000")
    parser.add_argument("--device-id", default="device_002")
    parser.add_argument(
        "--heartbeat-interval",
        type=int,
        default=None,
        help="Override the server-provided heartbeat interval (seconds).",
    )
    parser.add_argument(
        "--disable-heartbeats",
        action="store_true",
        help="Do not send application heartbeats; useful for testing server timeout.",
    )
    parser.add_argument(
        "--auto-read",
        action="store_true",
        help="Also mark each received message as read (default: delivery ACK only).",
    )
    args = parser.parse_args()
    try:
        asyncio.run(run(args))
    except KeyboardInterrupt:
        print("\nListener stopped.")


if __name__ == "__main__":
    main()
