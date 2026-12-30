#!/usr/bin/env python3
"""Retrieve pending messages or conversation history over the REST API."""

import argparse
import getpass
import json
import urllib.error
import urllib.request


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base-url", default="http://127.0.0.1:8000")
    parser.add_argument("--device-id", default="device_001")
    parser.add_argument("--view", choices=("pending", "history"), default="history")
    parser.add_argument("--limit", type=int, default=50)
    args = parser.parse_args()
    if not 1 <= args.limit <= 500:
        parser.error("--limit must be between 1 and 500")

    token = getpass.getpass(f"Token for {args.device_id}: ")
    url = (
        args.base_url.rstrip("/")
        + f"/api/v1/messages/{args.view}?limit={args.limit}"
    )
    request = urllib.request.Request(
        url,
        headers={"Authorization": f"Bearer {token}"},
        method="GET",
    )
    try:
        with urllib.request.urlopen(request, timeout=10) as response:
            print(f"HTTP {response.status}")
            print(json.dumps(json.loads(response.read()), indent=2, ensure_ascii=False))
    except urllib.error.HTTPError as exc:
        print(f"HTTP {exc.code}")
        print(exc.read().decode("utf-8", errors="replace"))
        raise SystemExit(1)
    except urllib.error.URLError as exc:
        print(f"Could not reach server: {exc.reason}")
        raise SystemExit(1)


if __name__ == "__main__":
    main()
