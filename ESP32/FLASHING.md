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
