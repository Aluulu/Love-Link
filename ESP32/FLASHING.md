# Flashing Love Link FNK0114S v0.5.0

## Server first

The firmware uses the v0.5.0 activity-status frames. Update the server to v0.5.0 before flashing the devices. Existing SQLite data and `.env` are retained; the server creates the `device_statuses` table automatically. Do not remove the Docker data volume.

## Device firmware

1. Extract the firmware ZIP.
2. Copy the new `src/main.cpp` into each existing FNK0114S project.
3. Keep each project's own `include/secrets.h` unchanged.
4. In each project run `pio run` and then `pio run -t upload --upload-port /dev/ttyUSBx`.
5. On CachyOS, use `newgrp uucp` in the flashing terminal if serial permissions have not refreshed since login. Check `pio device list` before each upload because ttyUSB numbers can swap.

## Status behaviour

Open the message menu and tap **STATUS**. Choose At Work, At Uni, On a Break, or Sleeping. The partner device shifts the mascot eyes left and displays the matching computer, book, coffee or moon illustration and a persistent footer label. Clear Status removes the activity and restores the centred face. The server replays the current status list in the WebSocket `connected` frame after reconnect.
