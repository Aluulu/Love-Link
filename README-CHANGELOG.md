# v0.3.0 changes

- Added SQLite-backed persistent message storage.
- Added offline queueing and automatic pending-message dispatch when a recipient reconnects.
- Added recipient delivery acknowledgements and read receipts over WebSocket and REST.
- Added sender-generated idempotency UUIDs to prevent duplicate message rows on HTTP retries.
- Added pending-message and conversation-history endpoints.
- Added `get_messages.py` and `mark_read.py` helper scripts.
- Added a persistent Docker named volume (`lovelink_data`) for the database.
- Kept heartbeat, timeout, presence, authentication and NPM shared-network behaviour.
