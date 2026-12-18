#!/usr/bin/env python3
"""UI-test sidecar that holds deletions (F2.14). Only ever point it at a synthetic catalog.

Reports the rows of pending_deletions as held, applies them on request, and on sync_start
sends the events of the script's .events file once, as a sync that changed the held set would.
A held set's revision is simply its size plus 100.
"""

import json
from pathlib import Path
import sqlite3
import sys

script = Path(sys.argv[0])
db = sys.argv[sys.argv.index("--db") + 1]


def emit(event, **fields):
    print(json.dumps({"event": event, **fields}), flush=True)


def held():
    with sqlite3.connect(db) as catalog:
        return catalog.execute("SELECT COUNT(*) FROM pending_deletions WHERE held = 1").fetchone()[0]


def announce(notify):
    emit("deletions_held", count=held(), revision=held() + 100, notify=notify)


for line in sys.stdin:
    message = json.loads(line)
    command = message.get("cmd")
    with script.with_suffix(".commands").open("a") as log:
        log.write(json.dumps(message) + "\n")
    if command == "hello":
        emit("hello", id=message["id"], protocol=10, ok=True)
        if held():
            announce(notify=True)
    elif command == "auth_resume":
        emit("auth_state", state="authenticated", apple_id="test@example.com")
    elif command == "sync_start":
        events = script.with_suffix(".events")
        if events.exists():
            for event in json.loads(events.read_text()):
                emit("deletions_held", revision=event["count"] + 100, **event)
            events.unlink()
        emit("sync_progress", zone="", synced=0, total=0, phase="idle")
    elif command == "deletions_apply":
        count = held()
        if message["revision"] != count + 100:
            announce(notify=True)
            continue
        with sqlite3.connect(db) as catalog:
            catalog.execute("UPDATE assets SET is_deleted = 1 WHERE (source_id, asset_id) IN "
                            "(SELECT source_id, asset_id FROM pending_deletions WHERE held = 1)")
            catalog.execute("DELETE FROM pending_deletions WHERE held = 1")
        emit("catalog_batch", inserted=0, updated=0, deleted=count)
        announce(notify=False)
    elif command == "shutdown":
        break
