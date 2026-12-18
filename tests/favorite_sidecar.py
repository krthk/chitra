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
        emit({"event": "capabilities", "canFavorite": enabled, "canDelete": enabled})
    elif command == "set_favorite":
        with script.with_suffix(".commands").open("a") as log:
            log.write(json.dumps(message) + "\n")
        mode_file = script.with_suffix(".mode")
        mode = mode_file.read_text().strip() if mode_file.exists() else "success"
        emit({"event": "favorite_result", "id": message["id"] - 1, "source_id": "icloud",
              "asset_id": message["asset_id"], "favorite": message["favorite"], "ok": True})
        if mode in ("hold", "hold-fail"):
            # A bounded fixture latch lets the UI assert intermediate frames, then release.
            until = time.monotonic() + 10
            while not script.with_suffix(".release").exists() and time.monotonic() < until:
                time.sleep(0.01)
        if mode == "crash":
            sys.exit(1)
        reply = {"event": "favorite_result", **{key: message[key]
                 for key in ("id", "source_id", "asset_id", "favorite")}}
        ok = enabled and mode not in ("fail", "hold-fail")
        if ok:
            with sqlite3.connect(db) as connection:
                connection.execute("UPDATE assets SET is_favorite=? WHERE source_id=? AND asset_id=?",
                                   (int(message["favorite"]), message["source_id"], message["asset_id"]))
        emit({**reply, "ok": ok})
    elif command == "delete_asset":
        with script.with_suffix(".commands").open("a") as log:
            log.write(json.dumps(message) + "\n")
        mode_file = script.with_suffix(".mode")
        mode = mode_file.read_text().strip() if mode_file.exists() else "success"
        # Mismatched id must be ignored by the UI.
        emit({"event": "delete_result", "id": message["id"] - 1, "source_id": "icloud",
              "asset_id": message["asset_id"], "ok": True})
        if mode in ("hold", "hold-fail"):
            until = time.monotonic() + 10
            while not script.with_suffix(".release").exists() and time.monotonic() < until:
                time.sleep(0.01)
        if mode == "crash":
            sys.exit(1)
        reply = {"event": "delete_result", **{key: message[key]
                 for key in ("id", "source_id", "asset_id")}}
        ok = enabled and mode not in ("fail", "hold-fail")
        if ok:
            with sqlite3.connect(db) as connection:
                connection.execute("UPDATE assets SET is_deleted=1, in_recently_deleted=1 "
                                   "WHERE source_id=? AND asset_id=?",
                                   (message["source_id"], message["asset_id"]))
        emit({**reply, "ok": ok})
    elif command == "sign_out":
        enabled = False
        emit({"event": "auth_state", "state": "needs_login"})
        emit({"event": "capabilities", "canFavorite": False, "canDelete": False})
    elif command == "shutdown":
        break
