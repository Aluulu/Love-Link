# Love Link FNK0114S firmware v0.5.0

The v0.5.0 firmware adds persistent partner activity status support using the v0.5.0 server protocol. Choose **Activity** from the message menu to set At Work, At Uni, On a Break, Sleeping, or Clear Status. The other device receives the update live; it is also included in the server's authenticated connection snapshot after reconnect.

The existing v0.4.x WebSocket messaging protocol, durable outbox, chibi eyes, in-eye connection glyphs, heart-eye unread reaction, 10-second message reader and partial/sprite rendering remain in place. The sender now shows a brief "They read your message!" acknowledgement when a read receipt arrives.

See `FLASHING-v0.5.0.md` for installation. Keep each device's own `include/secrets.h` unchanged.

# Love Link Firmware — FREENOVE FNK0114S 4.0-inch

Love Link firmware v0.4.3 for the classic ESP32-based FREENOVE FNK0114S (4.0-inch 320x480 ST7796 display, XPT2046 resistive touch).

The home screen is a small animated chibi face. During Wi-Fi connection the normal chibi eyes remain visible with a compact Wi-Fi symbol over each iris; server connection uses tiny server-rack symbols in the irises. Failed connection states tint the eye outline and iris red. When a message arrives, the eyes glow pink with hearts; the first tap opens and marks it read, immediately restoring the normal blue eyes. A second tap opens the four-choice send menu.

This is a PlatformIO / Arduino project. It connects to the Love Link v0.4.0 server over verified TLS, authenticates over WebSocket, sends application heartbeats, sends four preset messages over its existing authenticated WebSocket, receives messages, and persists the inbox to LittleFS before acknowledging delivery.

## Message submission in v0.4.0

The ESP32 sends `send_message` JSON frames over the WebSocket it already uses for presence, heartbeats and incoming messages. The server validates the sender from the authenticated socket, commits the message to SQLite, and returns `message_accepted` with the matching `client_message_id`. Only then does the device remove that message from its Preferences outbox. If the acceptance is lost, the device retries the same UUID; the server's `(sender_id, client_message_id)` unique constraint makes the retry idempotent.

The REST `POST /api/v1/messages` endpoint remains available for the Python scripts and other administrative clients. The device no longer opens a new HTTPS connection for each preset message.

## Board assumptions

This project is specifically for **FNK0114S 4.0-inch (classic ESP32-WROOM)**. It is not for the FNK0104S ESP32-S3 version.

- Panel: ST7796, 320x480 portrait; this project rotates it to 480x320 landscape.
- Touch: XPT2046 resistive controller.
- Display SPI: SCLK GPIO14, MOSI GPIO13, MISO GPIO12, CS GPIO15, DC GPIO2.
- Touch chip-select: GPIO33, shared SPI bus.
- Backlight: GPIO27, active HIGH.
- Display reset: not separately wired (`TFT_RST = -1`).

These values are based on the FNK0114S-specific FREENOVE setup configuration and examples. If your physical board revision differs, check the silkscreen and FREENOVE tutorial before changing pins.

## 1. Install PlatformIO

On CachyOS / Arch Linux, one convenient route is a Python virtual environment:

```fish
python -m venv .venv
source .venv/bin/activate.fish
pip install platformio
```

Alternatively use the PlatformIO IDE extension in VS Code.

## 2. Configure this device

Copy the example secrets file:

```fish
cp include/secrets.example.h include/secrets.h
```

Edit `include/secrets.h` and set:

- Your Wi-Fi SSID and password.
- `DEVICE_ID` to `device_001` for your board (or `device_002` for your boyfriend's).
- `PARTNER_DEVICE_ID` to the other device ID.
- `DEVICE_TOKEN` to the matching token already configured in the server's `DEVICE_TOKENS_JSON`.

Do not use the same token for both boards. Do not commit `include/secrets.h`.

## 3. Build and flash

Connect the board over USB-C. Check which serial device appears:

```fish
pio device list
```

Build:

```fish
pio run
```

Upload:

```fish
pio run -t upload
```

Upload to specific port
```fish
pio run -t upload --upload-port /dev/ttyUSB0
```

Serial monitor:

```fish
pio device monitor -b 115200
```

Some USB-UART adapters require holding BOOT while upload begins. Release it when the upload starts. Press RESET after flashing if the board does not reboot automatically.

## 4. Expected first boot

The screen should show the Love Link home screen in landscape. The serial monitor should show:

```text
Love Link - FREENOVE FNK0114S 4.0
LittleFS ready.
Wi-Fi connected. IP: ...
Connecting securely to wss://lovelink.robynlove.xyz:443/ws/device_001
WebSocket transport connected.
```

After successful authentication the server status dot turns green. The other top-right dot indicates Wi-Fi connectivity.

The firmware includes:

- Wi-Fi connection and automatic reconnect attempts.
- Verified TLS using the ISRG Root X1 CA certificate.
- Authenticated WebSocket connection and 20-second application heartbeats.
- Two small top-right status dots: Wi-Fi and authenticated server connection.
- Animated chibi eyes with random glances, smooth pupil movement, natural blinks and occasional winks.
- Blue irises when there is no unread message; green irises while the latest stored message is unread.
- A touch-driven four-choice message menu.
- A small human-readable footer for connection state, send acknowledgement and incoming message text.
- A little downward glance while sending and a wink/double-blink when the server accepts a message.
- Persistent single pending outbound request ID, reused when retried.
- Outbound message submission over the existing authenticated WebSocket. The main loop sends a small JSON frame without opening a new TLS connection; it keeps the durable Preferences outbox until `message_accepted` arrives.
- Partial eye/status/footer redraws; ordinary animation never clears the whole screen.
- Incoming messages saved to LittleFS before WebSocket delivery ACK, with duplicate detection by `message_id`.
- Tapping the home screen opens the menu and marks the latest unread message read locally; a WebSocket read receipt is sent when authenticated.

## 5. TLS certificate note

The firmware trusts **ISRG Root X1**, the Let's Encrypt root CA. This is suitable when your Nginx Proxy Manager certificate chains to ISRG Root X1. It intentionally does **not** disable TLS verification.

If the WSS connection fails with a certificate verification error, inspect the certificate served for `lovelink.robynlove.xyz`:

```fish
openssl s_client -connect lovelink.robynlove.xyz:443 \
  -servername lovelink.robynlove.xyz </dev/null 2>/dev/null \
  | openssl x509 -noout -subject -issuer -dates
```

If your NPM certificate is not chaining to Let's Encrypt / ISRG Root X1, replace `include/root_ca.h` with the correct CA root PEM. Do not use `setInsecure()` as a permanent fix.

## 6. Touch calibration

The project starts with FREENOVE's published 4-inch calibration values:

```cpp
uint16_t touchCalibration[5] = {286, 3534, 283, 3600, 6};
```

If touch positions are offset or rotated, run FREENOVE's 3.2/3.5/4.0-inch touch calibration sketch and replace these values. Display rotation is set to `1` (landscape).

## 7. How to use it

- The home screen shows only the animated eyes, two connection dots and a subtle footer.
- Tap anywhere on the home screen to open the message picker.
- Choose one of four messages: `I miss you ❤️`, `Thinking of you ❤️`, `Sending you a hug ❤️`, or `You're my favourite person ❤️`. (The menu uses shorter labels to keep the buttons tidy.)
- After the message is queued, the menu closes and the eyes look down while the background sender works. A successful server acknowledgement triggers a little wink and blink.
- When a message arrives, the irises turn green and the footer shows the message text. They return to blue after the screen is touched and the local read state is saved.
- Tap **BACK** in the message picker to return to the eyes without sending anything.
- The two status dots show Wi-Fi and authenticated server connectivity.

The sender retries a pending outbound message using the same `client_message_id` after a transient failure. It stores one outbound message at a time. The on-device inbox is bounded to 30 messages; when full it only evicts messages already marked read. It refuses to ACK a new message if all 30 are unread, allowing the server to retain the message for retry.

## 8. Current limitations

This is an early hardware integration, not the final polished UI:

- Four fixed preset messages; no custom keyboard yet.
- One outbound pending-message slot (not a full offline outbox queue).
- Inbox history is stored locally, but the screen only displays the newest message.
- The inbox persists through reboot, but the app does not yet sync the full REST history after a factory reset.
- It uses the server's WebSocket pending delivery path; REST polling is not used.
- The background sender currently supports one durable pending outbound message at a time. If a send is pending, a further button press will not overwrite it.
- Read receipts are sent over WebSocket when authenticated. If the device is offline, the local read state is persisted, but a server read receipt is not queued for later sync yet.
- Screen transitions (home to menu and back) paint the full screen; eye movement, blinking, status changes and footer updates only redraw their own small regions.

## Troubleshooting

### Screen stays blank

Check the serial output and USB power. Confirm that `FNK0114S` is the 4-inch classic ESP32 model, not the S3 FNK0104S. The TFT_eSPI configuration is in `include/tft_setup.h`.

### Display works but touch is wrong

Run FREENOVE's touch calibration example for 3.2/3.5/4.0-inch boards and update the calibration array. Touch can be rotated or mirrored depending on orientation.

### Wi-Fi connects but WebSocket does not

Check that `DEVICE_ID` and `DEVICE_TOKEN` match the server configuration. Ensure NPM WebSocket Support remains enabled. Check the serial monitor and `docker compose logs -f lovelink`.

### TLS certificate error

Confirm that the NPM certificate chain is Let's Encrypt / ISRG Root X1. Replace the CA in `include/root_ca.h` if your certificate uses another trust chain. Keep certificate verification enabled.

### Upload fails

Try a USB data cable, check `pio device list`, close other serial monitors, and hold BOOT as upload begins.

## Project structure

```text
love-link-fnk0114s/
├── include/
│   ├── root_ca.h
│   ├── secrets.example.h
│   └── tft_setup.h
├── src/
│   └── main.cpp
├── docs/
│   ├── board-pins.md
│   └── protocol-notes.md
├── .gitignore
└── platformio.ini
```
