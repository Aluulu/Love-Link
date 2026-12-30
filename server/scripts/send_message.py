#!/usr/bin/env python3
"""Send a test message; a client message ID makes retries idempotent."""

import argparse
import getpass
import json
import urllib.error
import urllib.request
from uuid import uuid4


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base-url", default="http://127.0.0.1:8000")
    parser.add_argument("--device-id", default="device_001", help="The sender device ID")
    parser.add_argument("--recipient", default="device_002")
    parser.add_argument("--message", default="I miss you ❤️")
    parser.add_argument(
        "--client-message-id",
        default=None,
        help="Reuse this UUID to safely retry the same logical message.",
    )
    args = parser.parse_args()

    client_message_id = args.client_message_id or str(uuid4())
    token = getpass.getpass(f"Token for {args.device_id}: ")
    body = {
        "recipient_id": args.recipient,
        "content": args.message,
        "client_message_id": client_message_id,
    }
    request = urllib.request.Request(
        args.base_url.rstrip("/") + "/api/v1/messages",
        data=json.dumps(body, ensure_ascii=False).encode("utf-8"),
        headers={
            "Authorization": f"Bearer {token}",
            "Content-Type": "application/json",
        },
        method="POST",
    )

    print(f"Client message ID: {client_message_id}")
    try:
        with urllib.request.urlopen(request, timeout=10) as response:
            print(f"HTTP {response.status}")
            print(json.dumps(json.loads(response.read()), indent=2))
    except urllib.error.HTTPError as exc:
        print(f"HTTP {exc.code}")
        print(exc.read().decode("utf-8", errors="replace"))
        raise SystemExit(1)
    except urllib.error.URLError as exc:
        print(f"Could not reach server: {exc.reason}")
        raise SystemExit(1)


if __name__ == "__main__":
    main()
