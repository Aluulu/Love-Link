# LoveLink — server

This directory contains the LoveLink backend. It provides the relay that allows the two ESP32 devices to exchange messages and presence information while connected to separate networks.

The devices connect to the server using WebSockets, with each device connecting under its own device ID. The server also exposes a health-check endpoint and uses SQLite to persist message data. It is intended to run as a Docker service and sit behind a reverse proxy for HTTPS/WSS access.

## Configuration

Install docker if you have not already.

Copy and rename the `.env.example` file to `.env`.
Edit the device token secrets with random generated ones. You may generate 32 character secrets with this python command:

```python
python3 -c 'import secrets; print(secrets.token_urlsafe(32))'
```

Once saved, run the following to build the server as a docker container

```bash
docker compose config
docker compose up -d --build --force-recreate
docker compose ps
docker compose logs -f lovelink
```

[Back to the LoveLink project overview](../README.md) · [ESP32 firmware](../ESP32/README.md)
