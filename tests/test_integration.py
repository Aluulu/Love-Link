"""End-to-end API/WebSocket test for queue, reconnect, ACK, read and idempotency."""

import importlib
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from fastapi.testclient import TestClient


def test_offline_queue_delivery_receipts_and_idempotency(tmp_path, monkeypatch):
    token_1 = "device-001-test-token-" + "a" * 40
    token_2 = "device-002-test-token-" + "b" * 40
    monkeypatch.setenv(
        "DEVICE_TOKENS_JSON",
        json.dumps({"device_001": token_1, "device_002": token_2}),
    )
    monkeypatch.setenv("DATABASE_PATH", str(tmp_path / "lovelink-test.sqlite3"))
    monkeypatch.setenv("HEARTBEAT_INTERVAL_SECONDS", "2")
    monkeypatch.setenv("HEARTBEAT_TIMEOUT_SECONDS", "8")
    monkeypatch.setenv("HEARTBEAT_CHECK_INTERVAL_SECONDS", "1")

    from app import main

    importlib.reload(main)

    with TestClient(main.app) as client:
        health = client.get("/healthz")
        assert health.status_code == 200
        assert health.json()["database"] == "ok"

        auth_1 = {"Authorization": f"Bearer {token_1}"}
        auth_2 = {"Authorization": f"Bearer {token_2}"}
        client_message_id = "d69c1d5b-8ce7-44e2-8d8d-01a67ad3a155"

        # Recipient is offline: message must be committed to SQLite and queued.
        first = client.post(
            "/api/v1/messages",
            headers=auth_1,
            json={
                "recipient_id": "device_002",
                "content": "I miss you ❤️",
                "client_message_id": client_message_id,
            },
        )
        assert first.status_code == 200
        first_body = first.json()
        assert first_body["status"] == "queued"
        assert first_body["created"] is True
        message_id = first_body["message_id"]

        pending = client.get("/api/v1/messages/pending", headers=auth_2)
        assert pending.status_code == 200
        assert pending.json()["count"] == 1
        assert pending.json()["messages"][0]["message_id"] == message_id

        # A duplicate submission reuses the original database record.
        duplicate = client.post(
            "/api/v1/messages",
            headers=auth_1,
            json={
                "recipient_id": "device_002",
                "content": "I miss you ❤️",
                "client_message_id": client_message_id,
            },
        )
        assert duplicate.status_code == 200
        assert duplicate.json()["message_id"] == message_id
        assert duplicate.json()["created"] is False

        # When recipient connects, the pending message is pushed over WSS.
        with client.websocket_connect("/ws/device_001") as ws_1:
            ws_1.send_json({"type": "authenticate", "token": token_1})
            assert ws_1.receive_json()["type"] == "connected"

            with client.websocket_connect("/ws/device_002") as ws_2:
                ws_2.send_json({"type": "authenticate", "token": token_2})
                assert ws_2.receive_json()["type"] == "connected"
                # Sender sees recipient presence transition before message receipt.
                presence_event = ws_1.receive_json()
                assert presence_event["type"] == "presence"
                assert presence_event["device_id"] == "device_002"
                received = ws_2.receive_json()
                assert received["type"] == "message"
                assert received["message_id"] == message_id
                assert received["content"] == "I miss you ❤️"

                ws_2.send_json({"type": "ack", "message_id": message_id})
                delivered_update = ws_1.receive_json()
                assert delivered_update["type"] == "delivery_update"
                assert delivered_update["status"] == "delivered"

                ws_2.send_json({"type": "read", "message_id": message_id})
                read_update = ws_1.receive_json()
                assert read_update["type"] == "delivery_update"
                assert read_update["status"] == "read"

                # Online send: the REST API persists first, then pushes immediately.
                live_client_id = "a6eac055-96d2-42d4-a13b-c53b8aaf0db7"
                live_send = client.post(
                    "/api/v1/messages",
                    headers=auth_1,
                    json={
                        "recipient_id": "device_002",
                        "content": "Hello from the live path",
                        "client_message_id": live_client_id,
                    },
                )
                assert live_send.status_code == 200
                live_message_id = live_send.json()["message_id"]
                live_received = ws_2.receive_json()
                assert live_received["type"] == "message"
                assert live_received["message_id"] == live_message_id
                ws_2.send_json({"type": "ack", "message_id": live_message_id})
                live_delivery_update = ws_1.receive_json()
                assert live_delivery_update["type"] == "delivery_update"
                assert live_delivery_update["message_id"] == live_message_id
                assert live_delivery_update["status"] == "delivered"

                # Repeating the same client ID must not create a duplicate row.
                live_duplicate = client.post(
                    "/api/v1/messages",
                    headers=auth_1,
                    json={
                        "recipient_id": "device_002",
                        "content": "Hello from the live path",
                        "client_message_id": live_client_id,
                    },
                )
                assert live_duplicate.status_code == 200
                assert live_duplicate.json()["message_id"] == live_message_id
                assert live_duplicate.json()["created"] is False

                history = client.get("/api/v1/messages/history", headers=auth_1)
                assert history.status_code == 200
                stored = next(
                    item for item in history.json()["messages"]
                    if item["message_id"] == message_id
                )
                assert stored["status"] == "read"
                assert stored["delivered_at"] is not None
                assert stored["read_at"] is not None

            # Recipient has disconnected. Another message should queue.
            second = client.post(
                "/api/v1/messages",
                headers=auth_1,
                json={
                    "recipient_id": "device_002",
                    "content": "Message for when you're back",
                    "client_message_id": "64451fc6-087a-40b9-8829-1d54c6889ef8",
                },
            )
            assert second.status_code == 200
            assert second.json()["status"] == "queued"
            second_id = second.json()["message_id"]

            # Reconnect and ensure the queued message is delivered.
            with client.websocket_connect("/ws/device_002") as ws_2_again:
                ws_2_again.send_json({"type": "authenticate", "token": token_2})
                assert ws_2_again.receive_json()["type"] == "connected"
                received_again = ws_2_again.receive_json()
                assert received_again["type"] == "message"
                assert received_again["message_id"] == second_id
                ws_2_again.send_json({"type": "ack", "message_id": second_id})

        # Wrong device cannot acknowledge another device's message.
        wrong_ack = client.post(
            f"/api/v1/messages/{second_id}/ack", headers=auth_1, json={}
        )
        assert wrong_ack.status_code == 404

        mismatched_retry = client.post(
            "/api/v1/messages",
            headers=auth_1,
            json={
                "recipient_id": "device_002",
                "content": "This is not the original content",
                "client_message_id": client_message_id,
            },
        )
        assert mismatched_retry.status_code == 409

        # After reconnect and explicit ACK, the recipient's pending queue is empty.
        pending_after = client.get("/api/v1/messages/pending", headers=auth_2)
        assert pending_after.status_code == 200
        assert pending_after.json()["count"] == 0

    # Re-open the same on-disk DB with a fresh store object to check persistence.
    reopened_store = main.MessageStore(str(tmp_path / "lovelink-test.sqlite3"))
    reopened_store.initialize()
    persisted = reopened_store.history("device_001")
    assert any(item["message_id"] == message_id and item["status"] == "read" for item in persisted)
    assert any(item["message_id"] == second_id and item["status"] == "delivered" for item in persisted)
