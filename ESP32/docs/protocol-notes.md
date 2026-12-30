# Firmware protocol notes

Implementation aligned with Love Link Server v0.4.0.

## WebSocket

- URL: `wss://lovelink.robynlove.xyz/ws/{device_id}`
- On transport connect, send `{"type":"authenticate","token":"..."}`.
- Server replies with `type=connected`, `online_devices`, and heartbeat timing.
- Send `{"type":"heartbeat"}` every 20 seconds.
- Process `pong`, `presence`, `message`, and `delivery_update` events.
- On `message`, persist the content and message ID to LittleFS, then send `{"type":"ack","message_id":"..."}`.
- On user read action, persist local read state and send `{"type":"read","message_id":"..."}`.

## WebSocket message submission

After the `connected` event, submit a new message over the same authenticated socket:

```json
{
  "type": "send_message",
  "recipient_id": "device_002",
  "content": "I miss you ❤️",
  "client_message_id": "UUID-V4-GENERATED-BY-DEVICE"
}
```

The server first commits the message to SQLite, then responds to the sender:

```json
{
  "type": "message_accepted",
  "message_id": "SERVER-GENERATED-UUID",
  "client_message_id": "UUID-V4-GENERATED-BY-DEVICE",
  "recipient_id": "device_002",
  "status": "queued",
  "created": true,
  "delivery_acknowledged": false,
  "read": false
}
```

The device clears its Preferences outbox only when `client_message_id` matches the outstanding message. A validation/routing error returns `message_rejected` with the same client ID, a `status_code`, and a human-readable `detail`. On socket loss or missing acceptance, retry the same client ID; do not create a new UUID for the same logical message.

The HTTP `POST /api/v1/messages` endpoint remains supported for Python scripts and other non-device clients. The physical device uses WebSocket submission so it does not need a new TLS handshake for each message.
