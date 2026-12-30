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

                # Online send over the sender's already-authenticated WebSocket.
                ws_client_id = "3c1f6e12-0b6e-4f8d-8c5a-25f13c3a7110"
                ws_1.send_json(
                    {
                        "type": "send_message",
                        "recipient_id": "device_002",
                        "content": "Hello over the existing WebSocket",
                        "client_message_id": ws_client_id,
                    }
                )
                ws_accepted = ws_1.receive_json()
                assert ws_accepted["type"] == "message_accepted"
                assert ws_accepted["client_message_id"] == ws_client_id
                assert ws_accepted["created"] is True
                ws_message_id = ws_accepted["message_id"]

                ws_received = ws_2.receive_json()
                assert ws_received["type"] == "message"
                assert ws_received["message_id"] == ws_message_id
                assert ws_received["content"] == "Hello over the existing WebSocket"
                ws_2.send_json({"type": "ack", "message_id": ws_message_id})
                ws_delivered_update = ws_1.receive_json()
                assert ws_delivered_update["type"] == "delivery_update"
                assert ws_delivered_update["message_id"] == ws_message_id
                assert ws_delivered_update["status"] == "delivered"

                # Duplicate WS submissions reuse the same stored message and do not redeliver.
                ws_1.send_json(
                    {
                        "type": "send_message",
                        "recipient_id": "device_002",
                        "content": "Hello over the existing WebSocket",
                        "client_message_id": ws_client_id,
                    }
                )
                ws_duplicate = ws_1.receive_json()
                assert ws_duplicate["type"] == "message_accepted"
                assert ws_duplicate["message_id"] == ws_message_id
                assert ws_duplicate["created"] is False

                # Reusing a client ID for different content is rejected over WebSocket.
                ws_1.send_json(
                    {
                        "type": "send_message",
                        "recipient_id": "device_002",
                        "content": "This content is different",
                        "client_message_id": ws_client_id,
                    }
                )
                ws_rejected = ws_1.receive_json()
                assert ws_rejected["type"] == "message_rejected"
                assert ws_rejected["status_code"] == 409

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

            # Consume the presence update caused by device_002 disconnecting.
            offline_presence = ws_1.receive_json()
            assert offline_presence["type"] == "presence"
            assert offline_presence["device_id"] == "device_002"
            assert offline_presence["online"] is False

            # WebSocket-originated send is durably queued while recipient is offline.
            offline_ws_client_id = "4be8c3f2-3f0e-4c82-b58d-8b6ed5a9d006"
            ws_1.send_json(
                {
                    "type": "send_message",
                    "recipient_id": "device_002",
                    "content": "Queued over WebSocket while you're away",
                    "client_message_id": offline_ws_client_id,
                }
            )
            offline_ws_accepted = ws_1.receive_json()
            assert offline_ws_accepted["type"] == "message_accepted"
            assert offline_ws_accepted["status"] == "queued"
            offline_ws_message_id = offline_ws_accepted["message_id"]

            # Reconnecting the recipient dispatches the WebSocket-queued message.
            with client.websocket_connect("/ws/device_002") as ws_2_reconnected:
                ws_2_reconnected.send_json({"type": "authenticate", "token": token_2})
                assert ws_2_reconnected.receive_json()["type"] == "connected"
                offline_ws_received = ws_2_reconnected.receive_json()
                assert offline_ws_received["type"] == "message"
                assert offline_ws_received["message_id"] == offline_ws_message_id
                reconnect_presence = ws_1.receive_json()
                assert reconnect_presence["type"] == "presence"
                assert reconnect_presence["online"] is True
                ws_2_reconnected.send_json({"type": "ack", "message_id": offline_ws_message_id})
                offline_ws_delivery = ws_1.receive_json()
                assert offline_ws_delivery["type"] == "delivery_update"
                assert offline_ws_delivery["message_id"] == offline_ws_message_id
                assert offline_ws_delivery["status"] == "delivered"

            # Recipient has disconnected. Another message sent via REST should queue too.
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


def test_persistent_activity_status_live_broadcast_clear_and_reconnect(tmp_path, monkeypatch):
    token_1 = "device-001-status-test-" + "c" * 40
    token_2 = "device-002-status-test-" + "d" * 40
    database_path = str(tmp_path / "lovelink-status-test.sqlite3")
    monkeypatch.setenv(
        "DEVICE_TOKENS_JSON",
        json.dumps({"device_001": token_1, "device_002": token_2}),
    )
    monkeypatch.setenv("DATABASE_PATH", database_path)
    monkeypatch.setenv("HEARTBEAT_INTERVAL_SECONDS", "2")
    monkeypatch.setenv("HEARTBEAT_TIMEOUT_SECONDS", "8")
    monkeypatch.setenv("HEARTBEAT_CHECK_INTERVAL_SECONDS", "1")

    from app import main

    importlib.reload(main)

    with TestClient(main.app) as client:
        with client.websocket_connect("/ws/device_001") as ws_1:
            ws_1.send_json({"type": "authenticate", "token": token_1})
            assert ws_1.receive_json()["type"] == "connected"

            with client.websocket_connect("/ws/device_002") as ws_2:
                ws_2.send_json({"type": "authenticate", "token": token_2})
                assert ws_2.receive_json()["type"] == "connected"
                assert ws_1.receive_json()["type"] == "presence"

                ws_1.send_json({"type": "set_status", "status": "work"})
                accepted = ws_1.receive_json()
                assert accepted["type"] == "status_accepted"
                assert accepted["device_id"] == "device_001"
                assert accepted["status"] == "work"

                update = ws_2.receive_json()
                assert update["type"] == "status_update"
                assert update["device_id"] == "device_001"
                assert update["status"] == "work"

                # Invalid statuses must not replace the last valid status.
                ws_1.send_json({"type": "set_status", "status": "on_the_moon"})
                rejected = ws_1.receive_json()
                assert rejected["type"] == "status_rejected"

            assert ws_1.receive_json()["type"] == "presence"

            # Update while the partner is offline; the value is still durable.
            ws_1.send_json({"type": "set_status", "status": "university"})
            accepted = ws_1.receive_json()
            assert accepted["type"] == "status_accepted"
            assert accepted["status"] == "university"
            persisted_status = main.MessageStore(database_path).all_device_statuses()
            assert len(persisted_status) == 1
            assert persisted_status[0]["status"] == "university"

            with client.websocket_connect("/ws/device_002") as ws_2_reconnected:
                ws_2_reconnected.send_json({"type": "authenticate", "token": token_2})
                snapshot = ws_2_reconnected.receive_json()
                assert snapshot["type"] == "connected"
                assert snapshot["statuses"][0]["device_id"] == "device_001"
                assert snapshot["statuses"][0]["status"] == "university"
                assert ws_1.receive_json()["type"] == "presence"

                ws_1.send_json({"type": "set_status", "status": "clear"})
                clear_accepted = ws_1.receive_json()
                assert clear_accepted["type"] == "status_accepted"
                assert clear_accepted["status"] is None
                clear_update = ws_2_reconnected.receive_json()
                assert clear_update["type"] == "status_update"
                assert clear_update["status"] is None

        reopened = main.MessageStore(database_path)
        reopened.initialize()
        assert reopened.all_device_statuses() == []
