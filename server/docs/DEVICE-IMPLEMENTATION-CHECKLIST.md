# Love Link ESP32 implementation checklist

This checklist turns `PROTOCOL.md` into a practical first-firmware plan.

## Connectivity

- [ ] Provision Wi-Fi credentials without hard-coding them into source control.
- [ ] Validate the server TLS certificate.
- [ ] Connect to `wss://<host>/ws/<device_id>`.
- [ ] Send `{"type":"authenticate","token":"..."}` as the first WebSocket frame.
- [ ] Parse the `connected` frame and use its heartbeat interval.
- [ ] Reconnect with exponential backoff and jitter after disconnects.
- [ ] Refresh the home-screen presence from `online_devices` and `presence` events.

## Outgoing messages

- [ ] Generate a UUID `client_message_id` when the user creates a new message.
- [ ] Persist the message and UUID locally before attempting the HTTP request.
- [ ] POST to `/api/v1/messages` with the bearer token.
- [ ] On timeout or uncertain result, retry with the exact same UUID, recipient and content.
- [ ] Remove the local send-queue item only after the server returns a definitive successful response.
- [ ] Track `delivery_update` events from the WebSocket.
- [ ] Recover status from `/api/v1/messages/history` after reconnecting.

## Incoming messages

- [ ] Parse each `message` event.
- [ ] Check whether `message_id` already exists in local storage.
- [ ] If new, persist the message locally before sending `ack`.
- [ ] If already known, do not create another inbox item, but send `ack` again.
- [ ] Send `read` only when the message has actually been opened/displayed.
- [ ] Recover missed items from `/api/v1/messages/pending` and conversation history.

## Reliability and UI

- [ ] Distinguish own server connection state from partner presence.
- [ ] Show `queued`, `sent_to_connection`, `delivered`, and `read` accurately.
- [ ] Never display `sent_to_connection` as delivered.
- [ ] Handle malformed JSON and unknown event types without crashing.
- [ ] Handle Wi-Fi loss, server restart, low signal, and full local storage.
- [ ] Avoid blocking the touchscreen UI while networking retries occur.
- [ ] Keep each device's token private and unique.

## Suggested first hardware milestone

1. Boot one CYD and connect it to Wi-Fi and the server.
2. Display its own server connection state and the partner's presence.
3. Add a single `I miss you` button.
4. Send one message and display its delivery state.
5. Receive a message and show it on screen.
6. Power the device off, queue a message from the other device, and verify delivery after reboot.
