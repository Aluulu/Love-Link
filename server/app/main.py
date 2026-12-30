"""Love Link: authenticated HTTP + WebSocket messaging with SQLite persistence."""

from __future__ import annotations

import asyncio
import hmac
import json
import logging
import os
import re
import sqlite3
import time
from contextlib import asynccontextmanager, contextmanager, suppress
from dataclasses import dataclass
from datetime import datetime, timezone
from pathlib import Path
from typing import Any
from uuid import UUID, uuid4

from dotenv import load_dotenv
from fastapi import FastAPI, Header, HTTPException, Query, WebSocket, WebSocketDisconnect
from pydantic import BaseModel, Field, ValidationError

load_dotenv()

LOG_LEVEL = os.getenv("LOG_LEVEL", "INFO").upper()
logging.basicConfig(
    level=LOG_LEVEL,
    format="%(asctime)s %(levelname)s %(name)s: %(message)s",
)
logger = logging.getLogger("lovelink")

DEVICE_ID_PATTERN = re.compile(r"^[A-Za-z0-9_-]{1,64}$")
ALLOWED_DEVICE_STATUSES = {"work", "university", "break", "sleeping"}


def positive_int_setting(name: str, default: int) -> int:
    raw = os.getenv(name, str(default))
    try:
        value = int(raw)
    except ValueError as exc:
        raise RuntimeError(f"{name} must be a whole number of seconds.") from exc
    if value <= 0:
        raise RuntimeError(f"{name} must be greater than zero.")
    return value


def load_device_tokens() -> dict[str, str]:
    raw = os.getenv("DEVICE_TOKENS_JSON", "")
    if not raw:
        raise RuntimeError(
            "DEVICE_TOKENS_JSON is missing. Copy .env.example to .env and "
            "replace the example tokens with unique random values."
        )

    try:
        parsed = json.loads(raw)
    except json.JSONDecodeError as exc:
        raise RuntimeError("DEVICE_TOKENS_JSON must contain valid JSON.") from exc

    if not isinstance(parsed, dict) or len(parsed) < 2:
        raise RuntimeError("Configure at least two devices in DEVICE_TOKENS_JSON.")

    tokens: dict[str, str] = {}
    for device_id, token in parsed.items():
        if not isinstance(device_id, str) or not DEVICE_ID_PATTERN.fullmatch(device_id):
            raise RuntimeError(f"Invalid device ID in DEVICE_TOKENS_JSON: {device_id!r}")
        if not isinstance(token, str) or len(token) < 32 or "replace_me" in token.lower():
            raise RuntimeError(
                f"Token for {device_id} must be a unique random string of at least 32 characters."
            )
        tokens[device_id] = token

    if len(set(tokens.values())) != len(tokens):
        raise RuntimeError("Each device must have a different authentication token.")
    return tokens


DEVICE_TOKENS = load_device_tokens()
HEARTBEAT_INTERVAL_SECONDS = positive_int_setting("HEARTBEAT_INTERVAL_SECONDS", 20)
HEARTBEAT_TIMEOUT_SECONDS = positive_int_setting("HEARTBEAT_TIMEOUT_SECONDS", 75)
HEARTBEAT_CHECK_INTERVAL_SECONDS = positive_int_setting(
    "HEARTBEAT_CHECK_INTERVAL_SECONDS", 10
)
DATABASE_PATH = os.getenv("DATABASE_PATH", "./data/lovelink.sqlite3")
if HEARTBEAT_TIMEOUT_SECONDS <= HEARTBEAT_INTERVAL_SECONDS:
    raise RuntimeError(
        "HEARTBEAT_TIMEOUT_SECONDS must be greater than HEARTBEAT_INTERVAL_SECONDS."
    )


class SendMessageRequest(BaseModel):
    recipient_id: str = Field(min_length=1, max_length=64, pattern=r"^[A-Za-z0-9_-]+$")
    content: str = Field(min_length=1, max_length=500)
    # The sender reuses this ID if it retries a request after a timeout. The
    # database's (sender_id, client_message_id) constraint prevents duplicates.
    client_message_id: UUID


class MessageStore:
    """Small SQLite persistence layer; each operation uses its own transaction."""

    def __init__(self, database_path: str) -> None:
        self.database_path = database_path

    def _connect(self) -> sqlite3.Connection:
        if self.database_path != ":memory:":
            Path(self.database_path).parent.mkdir(parents=True, exist_ok=True)
        connection = sqlite3.connect(self.database_path, timeout=10)
        connection.row_factory = sqlite3.Row
        connection.execute("PRAGMA foreign_keys = ON")
        connection.execute("PRAGMA busy_timeout = 10000")
        return connection

    @contextmanager
    def _connection(self):
        connection = self._connect()
        try:
            with connection:
                yield connection
        finally:
            connection.close()

    def initialize(self) -> None:
        with self._connection() as connection:
            connection.execute("PRAGMA journal_mode = WAL")
            connection.executescript(
                """
                CREATE TABLE IF NOT EXISTS messages (
                    message_id TEXT PRIMARY KEY,
                    sender_id TEXT NOT NULL,
                    recipient_id TEXT NOT NULL,
                    client_message_id TEXT NOT NULL,
                    content TEXT NOT NULL,
                    sent_at TEXT NOT NULL,
                    delivered_at TEXT,
                    read_at TEXT,
                    last_attempt_at TEXT,
                    delivery_attempts INTEGER NOT NULL DEFAULT 0,
                    UNIQUE(sender_id, client_message_id)
                );

                CREATE INDEX IF NOT EXISTS idx_messages_recipient_pending
                    ON messages(recipient_id, delivered_at, sent_at);
                CREATE INDEX IF NOT EXISTS idx_messages_conversation
                    ON messages(sender_id, recipient_id, sent_at);

                CREATE TABLE IF NOT EXISTS device_statuses (
                    device_id TEXT PRIMARY KEY,
                    status TEXT NOT NULL,
                    updated_at TEXT NOT NULL
                );
                """
            )
            connection.execute("PRAGMA user_version = 2")

    @staticmethod
    def _row_to_dict(row: sqlite3.Row) -> dict[str, Any]:
        delivered_at = row["delivered_at"]
        read_at = row["read_at"]
        if read_at:
            status = "read"
        elif delivered_at:
            status = "delivered"
        else:
            status = "queued"
        return {
            "message_id": row["message_id"],
            "client_message_id": row["client_message_id"],
            "sender_id": row["sender_id"],
            "recipient_id": row["recipient_id"],
            "content": row["content"],
            "sent_at": row["sent_at"],
            "delivered_at": delivered_at,
            "read_at": read_at,
            "status": status,
            "delivery_attempts": row["delivery_attempts"],
        }

    def enqueue(
        self,
        *,
        message_id: str,
        sender_id: str,
        recipient_id: str,
        client_message_id: str,
        content: str,
        sent_at: str,
    ) -> tuple[dict[str, Any], bool]:
        with self._connection() as connection:
            cursor = connection.execute(
                """
                INSERT INTO messages (
                    message_id, sender_id, recipient_id, client_message_id,
                    content, sent_at
                ) VALUES (?, ?, ?, ?, ?, ?)
                ON CONFLICT(sender_id, client_message_id) DO NOTHING
                """,
                (message_id, sender_id, recipient_id, client_message_id, content, sent_at),
            )
            inserted = cursor.rowcount == 1
            row = connection.execute(
                "SELECT * FROM messages WHERE sender_id = ? AND client_message_id = ?",
                (sender_id, client_message_id),
            ).fetchone()
            if row is None:
                raise RuntimeError("Message insert failed without a matching idempotency record.")
            return self._row_to_dict(row), inserted

    def get_message(self, message_id: str) -> dict[str, Any] | None:
        with self._connection() as connection:
            row = connection.execute(
                "SELECT * FROM messages WHERE message_id = ?", (message_id,)
            ).fetchone()
            return self._row_to_dict(row) if row else None

    def pending_for(self, recipient_id: str, limit: int = 100) -> list[dict[str, Any]]:
        with self._connection() as connection:
            rows = connection.execute(
                """
                SELECT * FROM messages
                WHERE recipient_id = ? AND delivered_at IS NULL
                ORDER BY sent_at ASC
                LIMIT ?
                """,
                (recipient_id, limit),
            ).fetchall()
            return [self._row_to_dict(row) for row in rows]

    def record_delivery_attempt(self, message_id: str) -> None:
        attempted_at = utc_now()
        with self._connection() as connection:
            connection.execute(
                """
                UPDATE messages
                SET last_attempt_at = ?, delivery_attempts = delivery_attempts + 1
                WHERE message_id = ? AND delivered_at IS NULL
                """,
                (attempted_at, message_id),
            )

    def acknowledge_delivery(
        self, message_id: str, recipient_id: str
    ) -> tuple[dict[str, Any] | None, bool]:
        acknowledged_at = utc_now()
        with self._connection() as connection:
            cursor = connection.execute(
                """
                UPDATE messages SET delivered_at = ?
                WHERE message_id = ? AND recipient_id = ? AND delivered_at IS NULL
                """,
                (acknowledged_at, message_id, recipient_id),
            )
            row = connection.execute(
                "SELECT * FROM messages WHERE message_id = ? AND recipient_id = ?",
                (message_id, recipient_id),
            ).fetchone()
            return (self._row_to_dict(row) if row else None, cursor.rowcount == 1)

    def mark_read(self, message_id: str, recipient_id: str) -> tuple[dict[str, Any] | None, bool]:
        read_at = utc_now()
        with self._connection() as connection:
            # Reading implies delivery if an acknowledgement was lost or omitted.
            connection.execute(
                """
                UPDATE messages SET delivered_at = COALESCE(delivered_at, ?)
                WHERE message_id = ? AND recipient_id = ?
                """,
                (read_at, message_id, recipient_id),
            )
            cursor = connection.execute(
                """
                UPDATE messages SET read_at = ?
                WHERE message_id = ? AND recipient_id = ? AND read_at IS NULL
                """,
                (read_at, message_id, recipient_id),
            )
            row = connection.execute(
                "SELECT * FROM messages WHERE message_id = ? AND recipient_id = ?",
                (message_id, recipient_id),
            ).fetchone()
            return (self._row_to_dict(row) if row else None, cursor.rowcount == 1)

    def history(self, device_id: str, limit: int = 50) -> list[dict[str, Any]]:
        with self._connection() as connection:
            rows = connection.execute(
                """
                SELECT * FROM messages
                WHERE sender_id = ? OR recipient_id = ?
                ORDER BY sent_at DESC
                LIMIT ?
                """,
                (device_id, device_id, limit),
            ).fetchall()
            # Return chronological order for easier rendering in a conversation UI.
            return [self._row_to_dict(row) for row in reversed(rows)]

    def set_device_status(self, device_id: str, status: str | None) -> dict[str, Any] | None:
        """Persist a device activity. None clears the current status."""
        with self._connection() as connection:
            if status is None:
                connection.execute(
                    "DELETE FROM device_statuses WHERE device_id = ?", (device_id,)
                )
                return None
            updated_at = utc_now()
            connection.execute(
                """
                INSERT INTO device_statuses (device_id, status, updated_at)
                VALUES (?, ?, ?)
                ON CONFLICT(device_id) DO UPDATE SET
                    status = excluded.status,
                    updated_at = excluded.updated_at
                """,
                (device_id, status, updated_at),
            )
            row = connection.execute(
                "SELECT device_id, status, updated_at FROM device_statuses WHERE device_id = ?",
                (device_id,),
            ).fetchone()
            return dict(row) if row else None

    def all_device_statuses(self) -> list[dict[str, Any]]:
        with self._connection() as connection:
            rows = connection.execute(
                "SELECT device_id, status, updated_at FROM device_statuses ORDER BY device_id"
            ).fetchall()
            return [dict(row) for row in rows]

    def healthcheck(self) -> bool:
        with self._connection() as connection:
            connection.execute("SELECT 1").fetchone()
        return True


def utc_now() -> str:
    return datetime.now(timezone.utc).isoformat()


store = MessageStore(DATABASE_PATH)


@dataclass(slots=True)
class DeviceConnection:
    websocket: WebSocket
    last_heartbeat_monotonic: float
    last_seen_at: datetime


class ConnectionManager:
    """Tracks active sockets and application-level heartbeat timestamps."""

    def __init__(self) -> None:
        self.active: dict[str, DeviceConnection] = {}
        self.lock = asyncio.Lock()

    async def connect(self, device_id: str, websocket: WebSocket) -> tuple[WebSocket | None, bool]:
        now = datetime.now(timezone.utc)
        async with self.lock:
            previous = self.active.get(device_id)
            self.active[device_id] = DeviceConnection(
                websocket=websocket,
                last_heartbeat_monotonic=time.monotonic(),
                last_seen_at=now,
            )
            return (previous.websocket if previous else None, previous is None)

    async def disconnect(self, device_id: str, websocket: WebSocket) -> bool:
        async with self.lock:
            current = self.active.get(device_id)
            if current is not None and current.websocket is websocket:
                del self.active[device_id]
                return True
            return False

    async def touch(self, device_id: str, websocket: WebSocket) -> bool:
        now = datetime.now(timezone.utc)
        async with self.lock:
            current = self.active.get(device_id)
            if current is None or current.websocket is not websocket:
                return False
            current.last_heartbeat_monotonic = time.monotonic()
            current.last_seen_at = now
            return True

    async def online_devices(self) -> list[str]:
        async with self.lock:
            return sorted(self.active)

    async def presence_snapshot(self) -> dict[str, dict[str, Any]]:
        async with self.lock:
            return {
                device_id: {
                    "online": True,
                    "last_seen": connection.last_seen_at.isoformat(),
                }
                for device_id, connection in self.active.items()
            }

    async def expire_stale(self, timeout_seconds: int) -> list[tuple[str, WebSocket, float]]:
        now = time.monotonic()
        stale: list[tuple[str, WebSocket, float]] = []
        async with self.lock:
            for device_id, connection in list(self.active.items()):
                age = now - connection.last_heartbeat_monotonic
                if age > timeout_seconds:
                    del self.active[device_id]
                    stale.append((device_id, connection.websocket, age))
        return stale

    async def send_to(self, device_id: str, payload: dict[str, Any]) -> bool:
        async with self.lock:
            connection = self.active.get(device_id)
        if connection is None:
            return False

        try:
            await connection.websocket.send_json(payload)
            return True
        except Exception:
            removed = await self.disconnect(device_id, connection.websocket)
            if removed:
                logger.info("device_socket_send_failed device_id=%s", device_id)
                await self.notify_presence(device_id, False)
            return False

    async def notify_presence(self, changed_device_id: str, online: bool) -> None:
        payload = {
            "type": "presence",
            "device_id": changed_device_id,
            "online": online,
            "updated_at": utc_now(),
        }
        async with self.lock:
            recipients = [
                (device_id, connection.websocket)
                for device_id, connection in self.active.items()
                if device_id != changed_device_id
            ]

        failed: list[tuple[str, WebSocket]] = []
        for recipient_id, websocket in recipients:
            try:
                await websocket.send_json(payload)
            except Exception:
                if await self.disconnect(recipient_id, websocket):
                    failed.append((recipient_id, websocket))

        for recipient_id, _ in failed:
            logger.info("device_socket_send_failed device_id=%s", recipient_id)
            await self.notify_presence(recipient_id, False)

    async def broadcast_except(self, sender_id: str, payload: dict[str, Any]) -> None:
        async with self.lock:
            recipients = [
                (device_id, connection.websocket)
                for device_id, connection in self.active.items()
                if device_id != sender_id
            ]
        failed: list[tuple[str, WebSocket]] = []
        for recipient_id, websocket in recipients:
            try:
                await websocket.send_json(payload)
            except Exception:
                if await self.disconnect(recipient_id, websocket):
                    failed.append((recipient_id, websocket))
        for recipient_id, _ in failed:
            logger.info("device_socket_send_failed device_id=%s", recipient_id)
            await self.notify_presence(recipient_id, False)


manager = ConnectionManager()


async def dispatch_message(message: dict[str, Any]) -> bool:
    """Attempt live delivery; the DB row remains pending until recipient ACKs."""
    await asyncio.to_thread(store.record_delivery_attempt, message["message_id"])
    payload = {
        "type": "message",
        "message_id": message["message_id"],
        "sender_id": message["sender_id"],
        "recipient_id": message["recipient_id"],
        "content": message["content"],
        "sent_at": message["sent_at"],
    }
    return await manager.send_to(message["recipient_id"], payload)


async def dispatch_pending(recipient_id: str) -> int:
    pending = await asyncio.to_thread(store.pending_for, recipient_id, 500)
    sent = 0
    for message in pending:
        if await dispatch_message(message):
            sent += 1
        else:
            break
    if pending:
        logger.info(
            "pending_messages_dispatched device_id=%s pending=%s sent_to_connection=%s",
            recipient_id,
            len(pending),
            sent,
        )
    return sent


async def notify_sender_of_status(message: dict[str, Any], status: str) -> None:
    await manager.send_to(
        message["sender_id"],
        {
            "type": "delivery_update",
            "message_id": message["message_id"],
            "recipient_id": message["recipient_id"],
            "status": status,
            "updated_at": message["read_at"] or message["delivered_at"],
        },
    )


async def persist_and_broadcast_status(device_id: str, raw_status: Any) -> dict[str, Any]:
    """Persist a validated status, acknowledge its owner and notify peers."""
    if raw_status is None or raw_status == "clear":
        status = None
    elif isinstance(raw_status, str) and raw_status in ALLOWED_DEVICE_STATUSES:
        status = raw_status
    else:
        raise ValueError("Unsupported status. Choose work, university, break, sleeping or clear.")

    record = await asyncio.to_thread(store.set_device_status, device_id, status)
    payload = {
        "type": "status_update",
        "device_id": device_id,
        "status": record["status"] if record else None,
        "updated_at": record["updated_at"] if record else utc_now(),
    }
    await manager.broadcast_except(device_id, payload)
    return payload


async def heartbeat_monitor() -> None:
    while True:
        await asyncio.sleep(HEARTBEAT_CHECK_INTERVAL_SECONDS)
        stale = await manager.expire_stale(HEARTBEAT_TIMEOUT_SECONDS)
        for device_id, websocket, age in stale:
            logger.warning(
                "heartbeat_timeout device_id=%s last_seen_seconds_ago=%.1f",
                device_id,
                age,
            )
            try:
                await websocket.close(code=4001, reason="Heartbeat timeout")
            except Exception:
                pass
            await manager.notify_presence(device_id, False)


@asynccontextmanager
async def lifespan(_: FastAPI):
    await asyncio.to_thread(store.initialize)
    monitor_task = asyncio.create_task(heartbeat_monitor(), name="lovelink-heartbeat-monitor")
    logger.info(
        "heartbeat_monitor_started interval_seconds=%s timeout_seconds=%s check_interval_seconds=%s",
        HEARTBEAT_INTERVAL_SECONDS,
        HEARTBEAT_TIMEOUT_SECONDS,
        HEARTBEAT_CHECK_INTERVAL_SECONDS,
    )
    logger.info("sqlite_initialized database_path=%s", DATABASE_PATH)
    try:
        yield
    finally:
        monitor_task.cancel()
        with suppress(asyncio.CancelledError):
            await monitor_task


app = FastAPI(
    title="Love Link",
    description="A small private messaging server for two ESP32 devices.",
    version="0.5.0",
    lifespan=lifespan,
)


def match_device_token(token: str) -> str | None:
    for device_id, expected in DEVICE_TOKENS.items():
        if hmac.compare_digest(token, expected):
            return device_id
    return None


def authenticate_token(token: str | None) -> str:
    if not token:
        raise HTTPException(status_code=401, detail="Missing device token")
    matched = match_device_token(token)
    if matched is not None:
        return matched
    raise HTTPException(status_code=401, detail="Invalid device token")


def bearer_token(authorization: str | None) -> str | None:
    if not authorization:
        return None
    scheme, separator, value = authorization.partition(" ")
    if separator and scheme.lower() == "bearer" and value.strip():
        return value.strip()
    return None


@app.get("/healthz")
async def healthz() -> dict[str, Any]:
    try:
        await asyncio.to_thread(store.healthcheck)
        database_status = "ok"
    except Exception:
        logger.exception("database_healthcheck_failed")
        database_status = "error"
    return {
        "status": "ok" if database_status == "ok" else "degraded",
        "service": "love-link",
        "database": database_status,
        "connected_devices": await manager.online_devices(),
    }


@app.get("/api/v1/presence")
async def presence(authorization: str | None = Header(default=None)) -> dict[str, Any]:
    authenticate_token(bearer_token(authorization))
    snapshot = await manager.presence_snapshot()
    return {
        "devices": {
            device_id: snapshot.get(device_id, {"online": False, "last_seen": None})
            for device_id in DEVICE_TOKENS
        }
    }


async def persist_message_submission(
    sender_id: str, body: SendMessageRequest
) -> tuple[dict[str, Any], bool]:
    """Validate routing and durably store a message before acknowledging it."""
    if body.recipient_id not in DEVICE_TOKENS:
        raise HTTPException(status_code=404, detail="Unknown recipient device")
    if body.recipient_id == sender_id:
        raise HTTPException(status_code=400, detail="A device cannot message itself")

    now = utc_now()
    candidate_id = str(uuid4())
    message, inserted = await asyncio.to_thread(
        store.enqueue,
        message_id=candidate_id,
        sender_id=sender_id,
        recipient_id=body.recipient_id,
        client_message_id=str(body.client_message_id),
        content=body.content,
        sent_at=now,
    )

    if not inserted and (
        message["recipient_id"] != body.recipient_id or message["content"] != body.content
    ):
        raise HTTPException(
            status_code=409,
            detail="That client_message_id was already used for a different message.",
        )

    if inserted:
        logger.info(
            "message_stored message_id=%s sender_id=%s recipient_id=%s",
            message["message_id"],
            sender_id,
            body.recipient_id,
        )
    return message, inserted


async def message_submission_result(
    message: dict[str, Any], inserted: bool, *, dispatch: bool
) -> dict[str, Any]:
    """Build the same acceptance payload for HTTP and WebSocket submissions."""
    sent_to_connection = False
    if dispatch and message["delivered_at"] is None:
        sent_to_connection = await dispatch_message(message)

    current = await asyncio.to_thread(store.get_message, message["message_id"])
    assert current is not None
    if current["status"] in {"delivered", "read"}:
        status = current["status"]
    elif sent_to_connection:
        status = "sent_to_connection"
    else:
        status = "queued"

    logger.info(
        "message_submission message_id=%s sender_id=%s recipient_id=%s status=%s inserted=%s",
        message["message_id"],
        message["sender_id"],
        message["recipient_id"],
        status,
        inserted,
    )
    return {
        "message_id": current["message_id"],
        "client_message_id": current["client_message_id"],
        "recipient_id": current["recipient_id"],
        "status": status,
        "created": inserted,
        "delivery_acknowledged": current["delivered_at"] is not None,
        "read": current["read_at"] is not None,
    }


@app.post("/api/v1/messages")
async def send_message(
    body: SendMessageRequest,
    authorization: str | None = Header(default=None),
) -> dict[str, Any]:
    sender_id = authenticate_token(bearer_token(authorization))
    message, inserted = await persist_message_submission(sender_id, body)
    return await message_submission_result(message, inserted, dispatch=True)


@app.get("/api/v1/messages/pending")
async def pending_messages(
    authorization: str | None = Header(default=None),
    limit: int = Query(default=100, ge=1, le=500),
) -> dict[str, Any]:
    device_id = authenticate_token(bearer_token(authorization))
    messages = await asyncio.to_thread(store.pending_for, device_id, limit)
    return {"messages": messages, "count": len(messages)}


@app.get("/api/v1/messages/history")
async def message_history(
    authorization: str | None = Header(default=None),
    limit: int = Query(default=50, ge=1, le=200),
) -> dict[str, Any]:
    device_id = authenticate_token(bearer_token(authorization))
    messages = await asyncio.to_thread(store.history, device_id, limit)
    return {"messages": messages, "count": len(messages)}


@app.post("/api/v1/messages/{message_id}/ack")
async def acknowledge_message(
    message_id: str,
    authorization: str | None = Header(default=None),
) -> dict[str, Any]:
    recipient_id = authenticate_token(bearer_token(authorization))
    message, changed = await asyncio.to_thread(
        store.acknowledge_delivery, message_id, recipient_id
    )
    if message is None:
        raise HTTPException(status_code=404, detail="Message not found for this device")
    if changed:
        logger.info("message_delivered message_id=%s recipient_id=%s", message_id, recipient_id)
        await notify_sender_of_status(message, "delivered")
    return {"message_id": message_id, "status": message["status"], "changed": changed}


@app.post("/api/v1/messages/{message_id}/read")
async def mark_message_read(
    message_id: str,
    authorization: str | None = Header(default=None),
) -> dict[str, Any]:
    recipient_id = authenticate_token(bearer_token(authorization))
    message, changed = await asyncio.to_thread(store.mark_read, message_id, recipient_id)
    if message is None:
        raise HTTPException(status_code=404, detail="Message not found for this device")
    if changed:
        logger.info("message_read message_id=%s recipient_id=%s", message_id, recipient_id)
        await notify_sender_of_status(message, "read")
    return {"message_id": message_id, "status": message["status"], "changed": changed}


@app.websocket("/ws/{device_id}")
async def device_websocket(websocket: WebSocket, device_id: str) -> None:
    if device_id not in DEVICE_TOKENS:
        await websocket.close(code=1008, reason="Unknown device")
        return

    await websocket.accept()
    connected = False
    try:
        try:
            auth_frame = await asyncio.wait_for(websocket.receive_json(), timeout=10)
        except (asyncio.TimeoutError, ValueError):
            await websocket.close(code=1008, reason="Authentication required")
            return

        supplied_token = auth_frame.get("token") if isinstance(auth_frame, dict) else None
        authenticated_device = (
            match_device_token(supplied_token) if isinstance(supplied_token, str) else None
        )
        if authenticated_device != device_id:
            await websocket.close(code=1008, reason="Invalid device credentials")
            logger.warning("websocket_auth_failed device_id=%s", device_id)
            return

        previous, changed_online = await manager.connect(device_id, websocket)
        if previous is not None and previous is not websocket:
            try:
                await previous.close(code=1000, reason="Replaced by a newer connection")
            except Exception:
                pass
            logger.info("device_connection_replaced device_id=%s", device_id)

        connected = True
        online_devices = await manager.online_devices()
        statuses = await asyncio.to_thread(store.all_device_statuses)
        logger.info("device_connected device_id=%s", device_id)
        await websocket.send_json(
            {
                "type": "connected",
                "device_id": device_id,
                "online_devices": online_devices,
                "statuses": statuses,
                "heartbeat_interval_seconds": HEARTBEAT_INTERVAL_SECONDS,
                "heartbeat_timeout_seconds": HEARTBEAT_TIMEOUT_SECONDS,
            }
        )
        if changed_online:
            await manager.notify_presence(device_id, True)

        # Re-send every message without a delivery ACK. This is at-least-once:
        # clients should remember processed message IDs to avoid duplicate UI items.
        await dispatch_pending(device_id)

        while True:
            frame = await websocket.receive_json()
            if not isinstance(frame, dict):
                continue

            await manager.touch(device_id, websocket)
            frame_type = frame.get("type")

            if frame_type in {"heartbeat", "ping"}:
                await websocket.send_json(
                    {"type": "pong", "server_time": utc_now()}
                )
            elif frame_type == "send_message":
                client_message_id = str(frame.get("client_message_id", ""))
                try:
                    body = SendMessageRequest(
                        recipient_id=frame.get("recipient_id", ""),
                        content=frame.get("content", ""),
                        client_message_id=frame.get("client_message_id", ""),
                    )
                except ValidationError:
                    await websocket.send_json(
                        {
                            "type": "message_rejected",
                            "client_message_id": client_message_id,
                            "status_code": 422,
                            "detail": "Invalid message payload",
                        }
                    )
                    continue

                try:
                    message, inserted = await persist_message_submission(device_id, body)
                except HTTPException as exc:
                    await websocket.send_json(
                        {
                            "type": "message_rejected",
                            "client_message_id": client_message_id,
                            "status_code": exc.status_code,
                            "detail": str(exc.detail),
                        }
                    )
                    continue

                # Tell the sender only after SQLite has committed the row. The
                # device can now safely clear its durable outbox. Dispatch then
                # happens over the recipient's existing socket; a crash between
                # these steps is recovered by dispatch_pending on reconnect.
                accepted = await message_submission_result(message, inserted, dispatch=False)
                try:
                    await websocket.send_json({"type": "message_accepted", **accepted})
                finally:
                    if message["delivered_at"] is None:
                        await dispatch_message(message)
            elif frame_type == "set_status":
                if "status" not in frame:
                    await websocket.send_json(
                        {"type": "status_rejected", "detail": "Missing status field"}
                    )
                    continue
                try:
                    status_payload = await persist_and_broadcast_status(
                        device_id, frame.get("status")
                    )
                except ValueError as exc:
                    await websocket.send_json(
                        {"type": "status_rejected", "detail": str(exc)}
                    )
                    continue
                await websocket.send_json({**status_payload, "type": "status_accepted"})
                logger.info(
                    "device_status_updated device_id=%s status=%s",
                    device_id,
                    status_payload["status"] or "clear",
                )
            elif frame_type == "ack":
                message_id = str(frame.get("message_id", ""))
                message, changed = await asyncio.to_thread(
                    store.acknowledge_delivery, message_id, device_id
                )
                if message is None:
                    await websocket.send_json(
                        {"type": "error", "detail": "Message not found for this device"}
                    )
                elif changed:
                    logger.info("message_delivered message_id=%s recipient_id=%s", message_id, device_id)
                    await notify_sender_of_status(message, "delivered")
            elif frame_type == "read":
                message_id = str(frame.get("message_id", ""))
                message, changed = await asyncio.to_thread(
                    store.mark_read, message_id, device_id
                )
                if message is None:
                    await websocket.send_json(
                        {"type": "error", "detail": "Message not found for this device"}
                    )
                elif changed:
                    logger.info("message_read message_id=%s recipient_id=%s", message_id, device_id)
                    await notify_sender_of_status(message, "read")
            else:
                await websocket.send_json(
                    {"type": "error", "detail": "Unsupported frame type"}
                )

    except WebSocketDisconnect:
        pass
    except Exception:
        logger.exception("websocket_error device_id=%s", device_id)
        try:
            await websocket.close(code=1011, reason="Internal server error")
        except Exception:
            pass
    finally:
        if connected:
            removed = await manager.disconnect(device_id, websocket)
            if removed:
                logger.info("device_disconnected device_id=%s", device_id)
                await manager.notify_presence(device_id, False)
