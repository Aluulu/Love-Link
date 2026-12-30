# LoveLink — ESP32 firmware

This directory contains the firmware for the two LoveLink devices.

The hardware is **two FREENOVE FNK0114S 4-inch ESP32 touchscreen boards**, one assigned to each person. The firmware connects to the LoveLink server over Wi-Fi and uses a WebSocket connection to send and receive messages and presence updates.

The firmware project is built with **PlatformIO** using the Arduino framework. The project uses TFT_eSPI for the display, WebSockets for the connection and ArduinoJson for message data.

## Build and flash

1. Install PlatformIO and the required USB-serial drivers/permissions for your system.
2. Open this directory as the PlatformIO project.
3. Configure the device's private Wi-Fi and server settings using the local secrets file. Do not commit credentials or device secrets.
4. Build and upload the firmware to the appropriate board.

See [`FLASHING.md`](FLASHING.md) for the project-specific flashing steps.

[Back to the LoveLink project overview](../README.md) · [Server component](../server/README.md)
