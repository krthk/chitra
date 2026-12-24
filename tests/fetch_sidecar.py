#!/usr/bin/env python3
"""Stand-in for chitra-sync where commands and the app may each start one (#500).

It waits its turn with the real sidecar's lock (CHITRA_TEST_SYNC_SRC names sync/src) and records
downloads with its SyncDatabase. In $XDG_DATA_HOME, `journal` gets one line for each step
("PID step ..."), and these files steer it:
  auth     the answer to auth_resume, instead of "authenticated"; "crash" exits, and
           "not_lockable" stands for a file system without locks
  hold     while it exists, downloads of photos named "held..." don't end
"""

import json
import os
from pathlib import Path
import sys
import threading
import time

sys.path.insert(0, os.environ["CHITRA_TEST_SYNC_SRC"])
from chitra_sync.db import SyncDatabase  # noqa: E402
from chitra_sync.onlyone import wait_for_turn  # noqa: E402

home = Path(os.environ["XDG_DATA_HOME"])
cache = Path(sys.argv[sys.argv.index("--cache-dir") + 1])
catalog = Path(sys.argv[sys.argv.index("--db") + 1])
out = threading.Lock()


def log(*words):
    with (home / "journal").open("a") as f:
        f.write(" ".join([str(os.getpid()), *words]) + "\n")


def emit(**event):
    with out:
        print(json.dumps(event), flush=True)


def download(asset_id, tier):
    asset = {"source_id": "icloud", "asset_id": asset_id, "tier": tier}
    while asset_id.startswith("held") and (home / "hold").exists():
        time.sleep(0.02)
    if asset_id == "bad":
        emit(event="asset_failed", reason="record gone", **asset)
        return
    rel = f"{tier}s/{asset_id}.heic"
    key = ("cs-" if tier == "original" else "icloud|") + asset_id
    (cache / rel).parent.mkdir(parents=True, exist_ok=True)
    (cache / rel).write_bytes(b"original of " + asset_id.encode())
    db.record_cache_entry(key, tier, rel, (cache / rel).stat().st_size)
    log("downloaded", tier, asset_id)
    emit(event="asset_ready", cache_key=key, rel_path=rel, **asset)


log("arrive", "downloads-only" if "--downloads-only" in sys.argv else "app")
auth = home / "auth"
if auth.exists() and auth.read_text() == "not_lockable":
    sys.exit(4)
if wait_for_turn(catalog.parent, sys.stdin.fileno()) is None:
    log("leave")
    sys.exit(0)
log("start")
db = SyncDatabase(catalog)
for line in sys.stdin:
    msg = json.loads(line)
    cmd = msg["cmd"]
    log("command", cmd, *msg.get("asset_ids", [msg["asset_id"]] if "asset_id" in msg else []))
    if cmd == "hello":
        emit(event="hello", id=msg["id"], ok=True, asset_links=True)
    elif cmd == "auth_resume":
        state = auth.read_text() if auth.exists() else "authenticated"
        if state == "crash":
            log("stop")
            os._exit(1)
        emit(event="auth_state", state=state, apple_id="test@example.com", hint="")
    elif cmd == "fetch_assets":
        for asset_id in msg["asset_ids"]:
            threading.Thread(target=download, args=(asset_id, msg["tier"]), daemon=True).start()
    elif cmd == "asset_link":
        emit(event="asset_link", source_id="icloud", asset_id=msg["asset_id"], request_id=msg["request_id"],
             url="https://links.example/" + msg["asset_id"], size=6000000000)
    elif cmd == "shutdown":
        break
log("stop")
os._exit(0)  # not waiting for the threads
