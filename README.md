# LoveLink

LoveLink is a small personal messaging project that connects two ESP32 touchscreen devices over the internet. Each device can send and receive short messages and show the other device's presence, so two people can stay connected even when they are on different Wi-Fi networks.

## Hardware

The project currently uses two **FREENOVE FNK0114S 4-inch ESP32 touchscreen boards** — one for each person. The devices connect to the LoveLink server over Wi-Fi.

## How it works

The devices maintain a WebSocket connection to a lightweight server. The server relays messages and presence information between them and stores message data in SQLite. The server is designed to be hosted separately from the devices, so neither device needs to accept incoming connections from the public internet.

## Repository layout

- [`ESP32/`](ESP32/README.md) — device firmware, PlatformIO configuration and flashing documentation.
- [`server/`](server/README.md) — the message relay server and its deployment files.

## Project status

LoveLink is an ongoing personal project. The two devices have connected simultaneously and successfully exchanged messages; the firmware and server are still being developed.
