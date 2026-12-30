# Love Link — server v0.4.0 (WebSocket message submission)

Love Link is a small private messaging service for two ESP32 devices. This version adds durable message storage, offline queuing, delivery/read receipts and an idempotent send API while retaining the existing heartbeat/presence system.

## Architecture

- **FastAPI** serves the REST API and authenticated WebSocket endpoint in one Python process.
- **Nginx Proxy Manager** terminates HTTPS/WSS and forwards to `lovelink-server:8000` over the existing `ubuntu_default` Docker network.
- **SQLite** stores messages in a persistent Docker named volume (`lovelink_data`).
- **One bearer token per device** authenticates each device independently.
- **WebSockets** deliver messages and presence updates in real time. SQLite remains the source of truth.

There is still no MQTT, Redis or separate message broker.

## Message lifecycle

1. A device sends a `send_message` frame over its existing authenticated WebSocket, including a client-generated `client_message_id` UUID. Non-device tools may continue using the HTTPS endpoint.
2. The server commits the message to SQLite before returning `message_accepted` to the sender.
3. After acceptance, the server pushes it over the recipient's WebSocket if connected. Otherwise, it remains queued.
4. The recipient sends an `ack` only after its application has accepted the message. The server records `delivered_at` and notifies the sender.
5. When the recipient actually displays/opens the message, its application can send `read`. The server records `read_at` and notifies the sender.
6. Every device connection triggers a scan for messages that have not received a delivery ACK. These are pushed again (up to 500 pending messages per connection attempt).

### Delivery guarantee: at-least-once

The server deliberately keeps a message pending until the recipient acknowledges it. If a connection drops after the server sends a message but before its ACK is committed, the server sends it again after reconnect. This avoids silently losing messages, but means a recipient may see the same message more than once.

Clients should de-duplicate messages using the server's stable `message_id`. The included listener does this for the lifetime of its process. A future ESP32 client should persist recently processed IDs (or keep message IDs in its local message store).

The sender must reuse the same `client_message_id` when retrying a send after a timeout. SQLite enforces `UNIQUE(sender_id, client_message_id)`, so retrying the same logical send does not create a second message. Reusing the same client ID with different content or recipient returns HTTP 409.

## Message statuses

| Status | Meaning |
|---|---|
| `queued` | Stored, but not yet acknowledged by the recipient |
| `sent_to_connection` | The server wrote the message to an active WebSocket; recipient ACK is still pending |
| `delivered` | Recipient application sent an explicit delivery ACK |
| `read` | Recipient application marked the message as read |

A live socket write is **not** treated as delivery. Only the recipient's ACK changes `delivered_at`.

## 1. Device credentials

The existing `.env` remains unchanged during an update. Each device needs a different random token of at least 32 characters. Generate tokens with:

```bash
python3 -c 'import secrets; print(secrets.token_urlsafe(32))'
```

Example `.env` entries:

```dotenv
DEVICE_TOKENS_JSON='{"device_001":"YOUR_FIRST_RANDOM_TOKEN","device_002":"YOUR_SECOND_RANDOM_TOKEN"}'
LOG_LEVEL=INFO
HEARTBEAT_INTERVAL_SECONDS=20
HEARTBEAT_TIMEOUT_SECONDS=75
HEARTBEAT_CHECK_INTERVAL_SECONDS=10
```

Keep `.env` private and out of source control.

## 2. Deploy/update on the Oracle VM

**Back up your current `.env` before updating. Do not replace it with `.env.example` and do not regenerate device tokens.**

The new Compose file adds a named volume called `lovelink_data` mounted at `/data`. This is where `/data/lovelink.sqlite3` lives. Docker preserves named volumes when containers are recreated or updated.

From `~/love-link-server`, after copying/extracting the v0.4.0 project files over the existing project:

```bash
# Keep your existing .env; it is not part of the archive.
cp compose.yaml compose.yaml.v0.2.bak

docker compose config
docker compose up -d --build --force-recreate
docker compose ps
docker compose logs -f lovelink
```

Look for:

```text
sqlite_initialized database_path=/data/lovelink.sqlite3
heartbeat_monitor_started interval_seconds=20 timeout_seconds=75 check_interval_seconds=10
```

Check the public health endpoint:

```bash
curl https://YOUR_LOVE_LINK_HOSTNAME/healthz
```

It should include `"database":"ok"`.

NPM should remain configured as before:

- Scheme: `http`
- Forward hostname: `lovelink-server`
- Forward port: `8000`
- WebSockets Support: enabled
- Your existing HTTPS certificate and Force SSL setting

No new public firewall port is needed. Port 8000 is not published on the Oracle host; NPM accesses it through `ubuntu_default`.

### Important: persistent volume

The Compose project explicitly names its volume `lovelink_data`, so it is independent of the project directory name. Do not run `docker compose down -v` unless you intentionally want to delete the database. Ordinary `docker compose down` and container recreation preserve it.

## 3. Run locally outside Docker

Python 3.10+ is recommended (the container uses Python 3.12).

```bash
python3 -m venv .venv
source .venv/bin/activate       # Bash
# Fish users: source .venv/bin/activate.fish
python -m pip install -r requirements.txt
export DATABASE_PATH=./data/lovelink.sqlite3
uvicorn app.main:app --host 127.0.0.1 --port 8000 --log-level info
```

## 4. Test two simulated devices

Open two terminals, activate the venv in each, and connect both devices. Each listener sends heartbeats and automatically sends a delivery ACK after receiving a message.

Terminal 1:

```bash
python scripts/listen.py --base-url https://YOUR_LOVE_LINK_HOSTNAME --device-id device_001
```

Terminal 2:

```bash
python scripts/listen.py --base-url https://YOUR_LOVE_LINK_HOSTNAME --device-id device_002
```

The listener prints incoming messages, `delivery_update` events and presence changes. It acknowledges delivery automatically. By default, it does not mark messages as read.

To have the simulated recipient mark messages as read immediately too, add `--auto-read`:

```bash
python scripts/listen.py --base-url https://YOUR_LOVE_LINK_HOSTNAME --device-id device_002 --auto-read
```

### Send a message

```bash
python scripts/send_message.py \
  --base-url https://YOUR_LOVE_LINK_HOSTNAME \
  --device-id device_001 \
  --recipient device_002 \
  --message 'I miss you ❤️'
```

The script prints a `client_message_id` UUID. Save it if you want to retry the exact same logical message:

```bash
python scripts/send_message.py \
  --base-url https://YOUR_LOVE_LINK_HOSTNAME \
  --device-id device_001 \
  --recipient device_002 \
  --message 'I miss you ❤️' \
  --client-message-id THE_SAME_UUID_AS_BEFORE
```

A duplicate retry returns the original server `message_id` and `created: false` instead of inserting another row.

### Test offline queuing

1. Leave device 001 connected.
2. Stop device 002 with Ctrl+C.
3. Send a message from device 001. The API should return `status: queued`.
4. Start device 002 again.
5. The server should push the queued message immediately after its `connected` event.
6. Device 002's listener sends an ACK. Device 001 should receive a `delivery_update` with `status: delivered`.

### Retrieve history or pending messages

Conversation history:

```bash
python scripts/get_messages.py --base-url https://YOUR_LOVE_LINK_HOSTNAME --device-id device_001 --view history
```

Undelivered messages for the authenticated device:

```bash
python scripts/get_messages.py --base-url https://YOUR_LOVE_LINK_HOSTNAME --device-id device_002 --view pending
```

Mark a received message as read (use the server `message_id`, not the client ID):

```bash
python scripts/mark_read.py MESSAGE_UUID \
  --base-url https://YOUR_LOVE_LINK_HOSTNAME \
  --device-id device_002
```

The sender receives a `delivery_update` with `status: read` if it is currently connected.

## WebSocket message submission (v0.4.0)

A device may submit a message over the authenticated WebSocket without creating a new HTTPS connection:

```json
{
  "type": "send_message",
  "recipient_id": "device_002",
  "content": "I miss you ❤️",
  "client_message_id": "CLIENT_GENERATED_UUID"
}
```

The server validates the payload and routing, commits the message to SQLite, then replies to the sender with `message_accepted`:

```json
{
  "type": "message_accepted",
  "message_id": "SERVER_GENERATED_UUID",
  "client_message_id": "CLIENT_GENERATED_UUID",
  "recipient_id": "device_002",
  "status": "queued",
  "created": true,
  "delivery_acknowledged": false,
  "read": false
}
```

`message_accepted` means durable server acceptance, not recipient delivery. Delivery still requires the recipient's `ack` frame. Invalid content, unknown recipients, self-messaging, or an idempotency conflict returns `message_rejected` with `client_message_id`, `status_code`, and `detail`. On timeout or reconnect, the device retries the same `client_message_id`. The server persists before acknowledging, so a crash after the acceptance can be recovered by the recipient's reconnect/pending-message dispatch.

The HTTP `POST /api/v1/messages` endpoint is unchanged and remains available to the Python CLI scripts.

## API summary

All endpoints except `/healthz` require `Authorization: Bearer DEVICE_TOKEN`.

| Method | Endpoint | Purpose |
|---|---|---|
| GET | `/healthz` | Liveness and SQLite health |
| GET | `/api/v1/presence` | Online status and last heartbeat |
| POST | `/api/v1/messages` | Persist and send/queue a message |
| GET | `/api/v1/messages/pending` | List messages not yet delivery-ACKed for this device |
| GET | `/api/v1/messages/history` | Conversation history for this device |
| POST | `/api/v1/messages/{id}/ack` | Record delivery acknowledgement |
| POST | `/api/v1/messages/{id}/read` | Record read receipt |
| WS | `/ws/{device_id}` | Persistent authenticated connection |

### Send request

```json
{
  "recipient_id": "device_002",
  "content": "I miss you ❤️",
  "client_message_id": "d69c1d5b-8ce7-44e2-8d8d-01a67ad3a155"
}
```

### WebSocket frames

Recipient acknowledges application receipt:

```json
{"type":"ack","message_id":"SERVER_MESSAGE_UUID"}
```

Recipient marks the message read:

```json
{"type":"read","message_id":"SERVER_MESSAGE_UUID"}
```

The sender receives:

```json
{
  "type": "delivery_update",
  "message_id": "SERVER_MESSAGE_UUID",
  "recipient_id": "device_002",
  "status": "delivered",
  "updated_at": "..."
}
```

For a read receipt, `status` is `read`.

## Backups

The SQLite file is in the Docker named volume. Use SQLite's online backup API rather than copying a live database file while the WAL may be changing:

```bash
docker compose exec -T lovelink python -c '
import sqlite3
source = sqlite3.connect("/data/lovelink.sqlite3")
target = sqlite3.connect("/tmp/lovelink-backup.sqlite3")
source.backup(target)
target.close()
source.close()
'
docker cp lovelink-server:/tmp/lovelink-backup.sqlite3 ./lovelink-backup.sqlite3
```

Store backups somewhere private; they contain message contents and conversation history.

## Operational notes and limitations

- Run exactly one Uvicorn worker/container replica. The SQLite file is durable, but active WebSocket and presence state is in process memory; multiple workers would have separate connection maps.
- Delivery is at-least-once, not exactly-once. The server intentionally retries unacknowledged messages. Clients should de-duplicate using `message_id`.
- The included listener remembers deduplication IDs only until that listener process exits. A real ESP32 firmware should persist message IDs or its message store locally.
- The REST API's client-generated idempotency key prevents duplicate database records when a sender retries the same request.
- Messages are stored in plaintext in SQLite. Device-to-server traffic should always use HTTPS/WSS through NPM, and the host/volume/backups should be access-controlled. Database encryption at rest is not included.
- `read` means the client application has chosen to mark the message read; the server cannot independently know whether a human has seen it.
- A sender receives live delivery/read updates only while it has an active WebSocket connection. The status remains persisted in history and can be retrieved later.

## Protocol and ESP32 client documentation

- [`docs/PROTOCOL.md`](docs/PROTOCOL.md) — Love Link Protocol 1.1, aligned with server v0.4.0.
- [`docs/DEVICE-IMPLEMENTATION-CHECKLIST.md`](docs/DEVICE-IMPLEMENTATION-CHECKLIST.md) — ESP32 firmware implementation checklist.

## Device activity statuses (v0.5.0)

Authenticated WebSocket clients may set a persistent activity using `{"type":"set_status","status":"work"}`. Supported values are `work`, `university`, `break`, `sleeping`, and `clear`. The server stores the latest value per device in SQLite. The sender receives `status_accepted`; other connected devices receive `status_update`. Every authenticated connection receives the current status list in its initial `connected` frame, so a device that was offline catches up without polling. Statuses remain active until explicitly changed or cleared.
