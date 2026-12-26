#!/usr/bin/env python3
"""Disposable test sidecar for uploads (F3.7). Only ever point it at a synthetic catalog.

It speaks the v8 upload commands and keeps the queue and placeholders with the real
sidecar's SyncDatabase methods (CHITRA_TEST_SYNC_SRC names sync/src), so the UI sees the
rows chitra-sync would write. Nothing reaches iCloud: a released file "uploads" by becoming
an ordinary iCloud asset, or fails when <script>.mode says "fail" ("create_fails" fails album_create; see
sync_start for the rest).
"""

import json
import os
from pathlib import Path
import sys

sys.path.insert(0, os.environ["CHITRA_TEST_SYNC_SRC"])
from chitra_sync.db import SyncDatabase, compute_local_day  # noqa: E402

script = Path(sys.argv[0])
db = SyncDatabase(Path(sys.argv[sys.argv.index("--db") + 1]))
enabled = False


def emit(event):
    print(json.dumps(event), flush=True)


def log(message):
    with script.with_suffix(".commands").open("a") as f:
        f.write(json.dumps(message) + "\n")


def state(row, value, **extra):
    emit({"event": "upload_state", "upload_id": row["upload_id"], "path": row["path"], "state": value, **extra})


def run_queue():
    mode_file = script.with_suffix(".mode")
    mode = mode_file.read_text().strip() if mode_file.exists() else "success"
    while (row := db.next_queued_upload()) is not None:
        state(row, "uploading")
        if mode == "fail":
            db.set_upload_state(row["upload_id"], "failed", "upload_failed")
            state(row, "failed", code="upload_failed")
            continue
        asset_id = f"A_{Path(row['path']).stem}"
        # Placeholder out before the photo goes in (the real sidecar does the reverse): the
        # photo can then reuse the placeholder's rowid, which a delta read alone would miss.
        db.remove_uploads([row["upload_id"]])
        # Each photo has its own day in September 2025, a day earlier per letter of its name.
        capture_ms = 1757678400000 - (ord(asset_id[2].lower()) - ord("a")) * 86_400_000
        with db._write() as cur:
            cur.execute("INSERT OR REPLACE INTO assets (source_id, asset_id, master_id, capture_epoch_ms, local_day)"
                        " VALUES ('icloud', ?, ?, ?, ?)",
                        (asset_id, asset_id, capture_ms, compute_local_day(capture_ms, 0)))
        if row["album_id"]:
            db.add_album_member(row["album_id"], asset_id)
        emit({"event": "catalog_batch", "inserted": 1, "updated": 0, "deleted": 1})
        state(row, "done", asset_id=asset_id)


for line in sys.stdin:
    message = json.loads(line)
    command = message.get("cmd")
    if command == "hello":
        enabled = message.get("icloud_writes") is True
        emit({"event": "hello", "id": message["id"], "protocol": 8, "ok": True})
    elif command == "auth_resume":
        emit({"event": "auth_state", "state": "authenticated"})
        # As right after signing in, before the libraries are open: "no_albums" stays there.
        mode_file = script.with_suffix(".mode")
        albums = enabled and not (mode_file.exists() and mode_file.read_text().strip() == "no_albums")
        emit({"event": "capabilities", "canUpload": enabled, "canAlbums": albums})
    elif command == "sign_out":
        emit({"event": "auth_state", "state": "needs_login"})
        emit({"event": "capabilities"})
    elif command in ("fetch_assets", "cancel_fetches"):  # never answered; kept apart from the writes
        with script.with_suffix(".fetches").open("a") as f:
            f.write(json.dumps(message) + "\n")
    elif command == "upload":
        log(message)
        # As uploads._files() marks them: a video by its extension.
        files = [{**f, "video": Path(f["path"]).suffix.lower() in (".mov", ".mp4", ".m4v")} for f in message["files"]]
        album_id = message.get("album_id")
        if album_id and not db.upload_album(album_id):
            emit({"event": "upload_queued", "id": message["id"], "ok": False, "code": "album_unavailable"})
            continue
        rows = db.enqueue_uploads(files, hold=message.get("hold", False), album_id=album_id)
        emit({"event": "upload_queued", "id": message["id"], "ok": True,
              "uploads": [{"upload_id": r["upload_id"], "path": r["path"]} for r in rows]})
        emit({"event": "catalog_batch", "inserted": len(rows), "updated": 0, "deleted": 0})
        run_queue()
    elif command == "album_create":
        # Like the real one: the album is in the catalog (and announced) before the answer.
        log(message)
        mode_file = script.with_suffix(".mode")
        if mode_file.exists() and mode_file.read_text().strip() == "create_exits":
            mode_file.unlink()
            sys.exit(3)
        if mode_file.exists() and mode_file.read_text().strip() == "create_busy":  # nothing sent to iCloud
            emit({"event": "album_created", "id": message["id"], "title": message["title"],
                  "ok": False, "code": "write_busy"})
            continue
        if mode_file.exists() and mode_file.read_text().strip() == "create_fails":
            emit({"event": "album_created", "id": message["id"], "title": message["title"],
                  "ok": False, "code": "album_create_failed"})
            continue
        album_id = f"NEW{message['id']}"
        db.add_created_album(album_id, message["title"])
        emit({"event": "albums_updated"})
        emit({"event": "album_created", "id": message["id"], "title": message["title"], "ok": True,
              "album_id": album_id})
    elif command == "album_add":
        # "add_partly" leaves the last photo out; "add_exits" crashes before the answer;
        # "add_turned_down:<code>" refuses the whole command; "add_fails:<code>,<code>..." fails the
        # last photos with these codes, one each.
        log(message)
        mode_file = script.with_suffix(".mode")
        mode = mode_file.read_text().strip() if mode_file.exists() else ""
        if mode == "add_exits":
            mode_file.unlink()
            sys.exit(3)
        if mode.startswith("add_turned_down:"):
            emit({"event": "album_added", "id": message["id"], "album_id": message["album_id"], "ok": False,
                  "code": mode.partition(":")[2], "added": [], "failed": []})
            continue
        ids = message["asset_ids"]
        codes = ["refused"] if mode == "add_partly" else []
        if mode.startswith("add_fails:"):
            codes = mode.partition(":")[2].split(",")
        added = ids[:len(ids) - len(codes)]
        db.add_album_members(message["album_id"], added)
        db.refresh_album_summaries("icloud", [message["album_id"]])
        emit({"event": "albums_updated"})
        emit({"event": "album_added", "id": message["id"], "album_id": message["album_id"], "ok": added == ids,
              "added": added, "failed": [{"asset_id": i, "code": c} for i, c in zip(ids[len(added):], codes)]})
    elif command == "album_delete":
        # Like the real one: gone from the catalog (and announced) before the answer. "delete_exits"
        # crashes before it; "delete_fails:<code>" turns it down; "delete_raises" fails as a command;
        # "delete_silent" never answers.
        log(message)
        mode_file = script.with_suffix(".mode")
        mode = mode_file.read_text().strip() if mode_file.exists() else ""
        if mode == "delete_exits":
            mode_file.unlink()
            sys.exit(3)
        reply = {"event": "album_deleted", "id": message["id"], "album_id": message["album_id"]}
        if mode.startswith("delete_fails:"):
            emit({**reply, "ok": False, "code": mode.partition(":")[2]})
        elif mode == "delete_raises":  # as the hub answers a command that raised before it was sent
            emit({"event": "error", "id": message["id"], "code": "command_failed",
                  "message": "album_delete failed: TypeError"})
        elif mode != "delete_silent":
            db.delete_album(message["album_id"])
            emit({"event": "albums_updated"})
            emit({**reply, "ok": True})
    elif command in ("upload_release", "upload_retry"):
        log(message)
        for row in db.requeue_uploads(message["upload_ids"],
                                      from_state="held" if command == "upload_release" else "failed"):
            state(row, "queued")
        run_queue()
    elif command == "upload_discard":
        log(message)
        gone = db.remove_uploads(message["upload_ids"])
        for row in gone:
            state(row, "discarded")
        emit({"event": "catalog_batch", "inserted": 0, "updated": 0, "deleted": len(gone)})
    elif command == "sync_start":
        # <script>.mode can stand in for what a real sidecar does on its own: "clear" replaces
        # the library (another account), "exit" crashes.
        mode_file = script.with_suffix(".mode")
        mode = mode_file.read_text().strip() if mode_file.exists() else ""
        if mode == "clear":
            mode_file.unlink()
            db.clear_icloud_library()
            emit({"event": "library_cleared"})
        elif mode == "libraries_closed":  # canAlbums goes off, and may come back
            emit({"event": "capabilities", "canUpload": enabled})
        elif mode == "albums_only":
            emit({"event": "capabilities", "canAlbums": enabled})
        elif mode == "albums_updated":  # the test changed them in the catalog
            emit({"event": "albums_updated"})
        elif mode == "libraries_fail":  # as when discovery times out: still signed in
            emit({"event": "libraries_failed"})
        elif mode == "exit":
            mode_file.unlink()
            sys.exit(3)
    elif command == "shutdown":
        break
