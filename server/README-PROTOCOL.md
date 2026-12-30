# Protocol documentation

The wire-level contract for Python clients and future ESP32 firmware lives in:

- [`docs/PROTOCOL.md`](docs/PROTOCOL.md) — Love Link Protocol 1.1, aligned with server v0.4.0.
- [`docs/DEVICE-IMPLEMENTATION-CHECKLIST.md`](docs/DEVICE-IMPLEMENTATION-CHECKLIST.md) — practical ESP32 implementation checklist.

The protocol document describes the HTTPS API, authenticated WebSocket message submission, acceptance/rejection frames, message lifecycle, retry/idempotency rules, delivery/read acknowledgements, heartbeat/presence behaviour, and client security requirements.


## Activity status frames (v0.5.0)

Set a persistent activity on the authenticated WebSocket:

```json
{"type":"set_status","status":"work"}
```

Allowed status values are `work`, `university`, `break`, `sleeping`, and `clear`. A successful change is committed to SQLite before the sender receives `status_accepted`. Other connected devices receive `status_update`. A status is retained until replaced or cleared. The initial `connected` frame includes `statuses`, an array of `{device_id, status, updated_at}` records; an empty array means no active statuses.
