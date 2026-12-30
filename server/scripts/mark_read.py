#!/usr/bin/env python3
"""Mark a received message as read using the authenticated REST API."""

import argparse
import getpass
import json
import urllib.error
import urllib.request


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("message_id", help="Server message UUID")
    parser.add_argument("--base-url", default="http://127.0.0.1:8000")
    parser.add_argument("--device-id", default="device_002")
    args = parser.parse_args()

    token = getpass.getpass(f"Token for {args.device_id}: ")
    request = urllib.request.Request(
        args.base_url.rstrip("/") + f"/api/v1/messages/{args.message_id}/read",
        data=b"{}",
        headers={
            "Authorization": f"Bearer {token}",
            "Content-Type": "application/json",
        },
        method="POST",
    )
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
