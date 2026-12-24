#!/usr/bin/env python3
"""Disposable UI-test/preview sidecar. Only ever point it at a synthetic catalog."""

import json
from pathlib import Path
import sqlite3
import sys
import time


def emit(event):
    print(json.dumps(event), flush=True)


script = Path(sys.argv[0])
db = Path(sys.argv[sys.argv.index("--db") + 1])
enabled = False
for line in sys.stdin:
    message = json.loads(line)
    command = message.get("cmd")
    if command == "hello":
        enabled = message.get("icloud_writes") is True
        emit({"event": "hello", "id": message["id"], "protocol": 8, "ok": True})
    elif command == "auth_resume":
        emit({"event": "auth_state", "state": "authenticated"})
        emit({"event": "capabilities", "canFavorite": enabled, "canDelete": enabled,
              "canAlbums": enabled and script.with_suffix(".albums").exists()})
    elif command in ("set_favorite", "delete_asset"):
        with script.with_suffix(".commands").open("a") as log:
            log.write(json.dumps(message) + "\n")
        mode_file = script.with_suffix(".mode")
        # "partial:ID,ID" refuses those photos and takes the others.
        mode, _, refused = (mode_file.read_text().strip() if mode_file.exists() else "success").partition(":")
        reply = {"event": "favorite_result" if command == "set_favorite" else "delete_result",
                 **{key: message[key] for key in ("id", "source_id", "favorite") if key in message}}
        # A mismatched id must be ignored by the UI.
        emit({**reply, "id": message["id"] - 1, "ok": True, "done": message["asset_ids"], "failed": []})
        if mode in ("hold", "hold-fail"):
            # A bounded fixture latch lets the UI assert intermediate frames, then release.
            until = time.monotonic() + 10
            while not script.with_suffix(".release").exists() and time.monotonic() < until:
                time.sleep(0.01)
        if mode == "crash":
            sys.exit(1)
        failed = message["asset_ids"] if not enabled or mode in ("fail", "hold-fail") else refused.split(",")
        done = [i for i in message["asset_ids"] if i not in failed]
        change = f"is_favorite={int(message['favorite'])}" if "favorite" in message else "is_deleted=1, in_recently_deleted=1"
        with sqlite3.connect(db) as connection:
            connection.executemany(f"UPDATE assets SET {change} WHERE source_id=? AND asset_id=?",
                                   [(message["source_id"], i) for i in done])
        emit({**reply, "ok": len(done) == len(message["asset_ids"]), "done": done,
              "failed": [{"asset_id": i, "code": "refused"} for i in message["asset_ids"] if i not in done]})
    elif command == "sign_out":
        enabled = False
        emit({"event": "auth_state", "state": "needs_login"})
        emit({"event": "capabilities", "canFavorite": False, "canDelete": False})
    elif command == "shutdown":
        break
