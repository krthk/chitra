#!/usr/bin/env python3
"""Disposable test sidecar for uploads (F3.7). Only ever point it at a synthetic catalog.

It speaks the v8 upload commands and keeps the queue and placeholders with the real
sidecar's SyncDatabase methods (CHITRA_TEST_SYNC_SRC names sync/src), so the UI sees the
rows chitra-sync would write. Nothing reaches iCloud: a released file "uploads" by becoming
an ordinary iCloud asset, or fails when <script>.mode says "fail" ("create_fails" fails album_create; see
sync_start for the rest). One dropped on a Shared Album is then posted to it (v30), as run_queue says.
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
held_post = None  # "add_holds": the shared_album_add that waits for its shared_album_cancel
held_cancelled = False
held_removal = None  # "remove_holds"
waiting = {}  # "add_waits": photos waiting to be added, by album (v27)
held_upload_post = None  # "post_holds": the posts of uploaded photos, waiting for a sync_start (v30)
posts_later = None  # "post_waits", "post_again": photos a pass left waiting, which a sync_start posts
held_done = []  # "hold_done": upload_state done held until sync_start so reload finishes first (#795)


def emit(event):
    print(json.dumps(event), flush=True)


def log(message):
    with script.with_suffix(".commands").open("a") as f:
        f.write(json.dumps(message) + "\n")


def state(row, value, **extra):
    emit({"event": "upload_state", "upload_id": row["upload_id"], "path": row["path"], "state": value, **extra})


def end_post(message, added, codes, code="shared_album_add_failed"):
    """Answer a shared_album_add: `codes` for the photos after those `added`, one each."""
    ids = message["asset_ids"]
    if added:
        emit({"event": "albums_updated"})
    emit({"event": "shared_album_added", "id": message["id"], "album_id": message["album_id"], "ok": added == ids,
          **({} if added == ids else {"code": code}), "added": added,
          "failed": [{"asset_id": i, "code": c} for i, c in zip(ids[len(added):], codes)]})


def remove_from_album(message, mode):
    ids = message["asset_ids"]
    reply = {"event": "shared_album_removed" if message["cmd"] == "shared_album_remove" else "album_removed",
             "id": message["id"], "album_id": message["album_id"]}
    if mode.startswith("remove_turned_down:"):
        emit({**reply, "ok": False, "code": mode.partition(":")[2], "removed": [], "failed": []})
        return
    codes = mode.partition(":")[2].split(",") if mode.startswith("remove_fails:") else []
    removed = ids[:len(ids) - len(codes)]
    source = "icloud_shared" if message["cmd"] == "shared_album_remove" else "icloud"
    with db._write() as cur:
        cur.executemany("DELETE FROM album_assets WHERE source_id = ? AND album_id = ? AND asset_id = ?",
                        [(source, message["album_id"], i) for i in removed])
    db.refresh_album_summaries(source, [message["album_id"]])
    if removed:
        emit({"event": "albums_updated"})
    emit({**reply, "ok": not codes, **({"code": message["cmd"] + "_failed"} if codes else {}), "removed": removed,
          "failed": [{"asset_id": i, "code": c} for i, c in zip(ids[len(removed):], codes)]})


def announce_waiting():
    emit({"event": "album_waiting", "count": sum(len(ids) for ids in waiting.values()),
          "albums": [{"album_id": album, "count": len(ids)} for album, ids in waiting.items()]})


def end_held_post():
    """Its first photo was posted; the mode's codes are for the last ones, and the others are cancelled."""
    global held_post, held_cancelled
    codes = [c for c in script.with_suffix(".mode").read_text().strip().partition(":")[2].split(",") if c]
    rest = len(held_post["asset_ids"]) - 1 - len(codes)
    end_post(held_post, held_post["asset_ids"][:1], ["cancelled"] * rest + codes)
    held_post, held_cancelled = None, False


def end_upload_post(album_id, ids, codes, names, *, waiting=(), last=True):
    """Answer the posts of uploaded photos: `codes` for the last ones, one each, with their file `names`;
    `waiting` go on waiting."""
    ids = [i for i in ids if i not in waiting]
    added = ids[:len(ids) - len(codes)]
    emit({"event": "shared_album_added", "id": None, "album_id": album_id, "from_upload": True, "ok": not codes,
          **({"code": "shared_album_add_failed"} if codes else {}), "added": added,
          "failed": [{"asset_id": i, "code": c, "filename": names[i]} for i, c in zip(ids[len(added):], codes)],
          "waiting": list(waiting), "last": last})


def post_uploads(posts, names, mode):
    """Once the queue is empty, the photos dropped on a Shared Album are posted to it (v30). Modes:
    "post_fails:<code>,...": the last ones fail with these codes; "post_holds": the first is posted,
    and the answer waits for a sync_start; "post_batches": two batches, the first's last photo refused;
    "post_waits": the last photo goes on waiting, and a sync_start posts it; "post_again": the same, with
    the first photo refused; "post_full": all but the first wait, then a later batch posts one of them and
    finds the album full for the rest."""
    global held_upload_post, posts_later
    for album_id, ids in posts.items():
        if mode == "post_full":
            end_upload_post(album_id, ids, [], names, waiting=ids[1:], last=False)
            end_upload_post(album_id, ids[1:], ["album_full"] * (len(ids) - 2), names)
            continue
        if mode == "post_batches":
            for batch, codes, last in ((ids[:-1], ["refused"], False), (ids[-1:], [], True)):
                emit({"event": "shared_album_progress", "id": None, "album_id": album_id, "total": len(batch),
                      "done": len(batch), "from_upload": True})
                end_upload_post(album_id, batch, codes, names, last=last)
            continue
        if mode in ("post_waits", "post_again"):
            emit({"event": "shared_album_progress", "id": None, "album_id": album_id, "total": len(ids),
                  "done": len(ids), "from_upload": True})
            end_upload_post(album_id, ids, ["refused"] if mode == "post_again" else [], names, waiting=ids[-1:])
            posts_later = (album_id, ids[-1:])
            continue
        codes = [c for c in mode.partition(":")[2].split(",") if c] if mode.startswith("post_fails:") else []
        progress = {"event": "shared_album_progress", "id": None, "album_id": album_id, "total": len(ids),
                    "from_upload": True}
        emit({**progress, "done": 0})
        if mode == "post_holds":
            emit({**progress, "done": 1})
            held_upload_post = (album_id, ids)
            continue
        for done in range(1, len(ids) + 1):
            emit({**progress, "done": done})
        end_upload_post(album_id, ids, codes, names)


def run_queue():
    mode_file = script.with_suffix(".mode")
    mode = mode_file.read_text().strip() if mode_file.exists() else "success"
    posts, names = {}, {}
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
        if row["post_album_id"]:
            posts.setdefault(row["post_album_id"], []).append(asset_id)
            names[asset_id] = Path(row["path"]).name
        if mode == "hold_done":
            emit({"event": "catalog_batch", "inserted": 1, "updated": 0, "deleted": 1})
            held_done.append((row, asset_id))
        else:
            state(row, "done", asset_id=asset_id)
            emit({"event": "catalog_batch", "inserted": 1, "updated": 0, "deleted": 1})
    post_uploads(posts, names, mode)


for line in sys.stdin:
    message = json.loads(line)
    command = message.get("cmd")
    if command == "hello":
        enabled = message.get("icloud_writes") is True
        # "old_server": a sidecar from before v30, which would upload files dropped on a Shared Album
        # and post none of them.
        mode_file = script.with_suffix(".mode")
        old = mode_file.exists() and mode_file.read_text().strip() == "old_server"
        emit({"event": "hello", "id": message["id"], "protocol": 8, "ok": True, **({} if old else {"upload_posts": True})})
    elif command == "auth_resume":
        emit({"event": "auth_state", "state": "authenticated"})
        # As right after signing in, before the libraries are open: "no_albums" stays there. An
        # account without Shared Albums: "no_shared". Posting while the user's own albums can't be
        # written: "only_shared". "can_delete" also lets photos be deleted.
        mode_file = script.with_suffix(".mode")
        mode = mode_file.read_text().strip() if mode_file.exists() else ""
        albums = enabled and mode != "no_albums"
        emit({"event": "capabilities", "canUpload": enabled, "canAlbums": albums and mode != "only_shared",
              "canSharedAlbums": albums and mode != "no_shared", "canDelete": enabled and mode == "can_delete"})
        if mode == "only_shared":
            emit({"event": "libraries_failed"})
    elif command == "sign_out":
        mode_file = script.with_suffix(".mode")
        if mode_file.exists() and mode_file.read_text().strip() == "progress_at_sign_out":
            # A pass's progress, sent before the sign-out was read; the retired pass answers nothing.
            emit({"event": "shared_album_progress", "id": None, "album_id": "PARTY", "total": 2, "done": 1,
                  "from_upload": True})
        emit({"event": "auth_state", "state": "needs_login"})
        emit({"event": "capabilities"})
    elif command in ("fetch_assets", "cancel_fetches"):  # never answered; kept apart from the writes
        with script.with_suffix(".fetches").open("a") as f:
            f.write(json.dumps(message) + "\n")
    elif command == "upload":
        log(message)
        # As uploads._files() marks them: a video by its extension.
        files = [{**f, "video": Path(f["path"]).suffix.lower() in (".mov", ".mp4", ".m4v")} for f in message["files"]]
        album_id, post_album_id = message.get("album_id"), message.get("post_album_id")
        if (album_id and not db.upload_album(album_id)) or (post_album_id and not db.takes_posts(post_album_id)):
            emit({"event": "upload_queued", "id": message["id"], "ok": False, "code": "album_unavailable"})
            continue
        rows = db.enqueue_uploads(files, hold=message.get("hold", False), album_id=album_id,
                                  post_album_id=post_album_id)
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
        if mode_file.exists() and mode_file.read_text().strip() == "create_raises":  # as the hub answers it
            emit({"event": "error", "id": message["id"], "code": "command_failed",
                  "message": "album_create failed: RuntimeError"})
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
        # last photos with these codes, one each; "add_waits:<n>": the last n photos wait (v27).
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
        later = ids[len(ids) - int(mode.partition(":")[2]):] if mode.startswith("add_waits:") else []
        added = ids[:len(ids) - len(codes) - len(later)]
        db.add_album_members(message["album_id"], added)
        db.refresh_album_summaries("icloud", [message["album_id"]])
        emit({"event": "albums_updated"})
        if later:
            waiting.setdefault(message["album_id"], []).extend(later)
            announce_waiting()
        emit({"event": "album_added", "id": message["id"], "album_id": message["album_id"], "ok": not codes,
              "added": added, "waiting": later,
              "failed": [{"asset_id": i, "code": c} for i, c in zip(ids[len(added):], codes)]})
    elif command == "delete_asset":
        log(message)
        with db._write() as cur:
            cur.executemany("UPDATE assets SET is_deleted = 1 WHERE source_id = ? AND asset_id = ?",
                            [(message["source_id"], i) for i in message["asset_ids"]])
        emit({"event": "delete_result", "id": message["id"], "source_id": message["source_id"], "ok": True,
              "done": message["asset_ids"], "failed": []})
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
    elif command == "album_rename":
        # Like the real one: renamed in the catalog (and announced) before the answer. "rename_exits"
        # crashes before it; "rename_fails:<code>" turns it down; "rename_raises" fails as a command;
        # "rename_silent" never answers; "rename_elsewhere:<title>" finds that name in iCloud instead;
        # "rename_unwritten" answers ok with the catalog as it was, as a list read before the rename has it.
        log(message)
        mode_file = script.with_suffix(".mode")
        mode = mode_file.read_text().strip() if mode_file.exists() else ""
        if mode == "rename_exits":
            mode_file.unlink()
            sys.exit(3)
        reply = {"event": "album_renamed", "id": message["id"], "album_id": message["album_id"],
                 "title": message["title"]}
        if mode.startswith("rename_fails:"):
            emit({**reply, "ok": False, "code": mode.partition(":")[2]})
        elif mode == "rename_raises":  # as the hub answers a command that raised before it was sent
            emit({"event": "error", "id": message["id"], "code": "command_failed",
                  "message": "album_rename failed: TypeError"})
        elif mode.startswith("rename_elsewhere:"):
            title = db.rename_album(message["album_id"], mode.partition(":")[2], db.album_title(message["album_id"]), "")
            emit({"event": "albums_updated"})
            emit({**reply, "ok": False, "code": "renamed_elsewhere", "title": title})
        elif mode == "rename_unwritten":
            emit({**reply, "ok": True})
        elif mode != "rename_silent":
            db.rename_album(message["album_id"], message["title"], db.album_title(message["album_id"]), "")
            emit({"event": "albums_updated"})
            emit({**reply, "ok": True})
    elif command in ("album_remove", "shared_album_remove"):
        # Like the real one: out of the catalog's album (and announced) before the answer.
        # "remove_fails:<code>,<code>..." fails the last photos with these codes, one each;
        # "remove_turned_down:<code>" refuses the whole command; "remove_raises" fails as a command;
        # "remove_exits" crashes before the answer; "remove_silent" never answers; "remove_holds" answers at
        # the next sync_start in another mode.
        log(message)
        mode_file = script.with_suffix(".mode")
        mode = mode_file.read_text().strip() if mode_file.exists() else ""
        if mode == "remove_exits":
            mode_file.unlink()
            sys.exit(3)
        elif mode == "remove_raises":  # as the hub answers a command that raised before it was sent
            emit({"event": "error", "id": message["id"], "code": "command_failed",
                  "message": f"{command} failed: RuntimeError"})
        elif mode == "remove_holds":
            held_removal = message
        elif mode != "remove_silent":
            remove_from_album(message, mode)
    elif command == "shared_album_add":
        # The modes of album_add, and "add_holds:<code>,...": posts the first photo, then waits for
        # shared_album_cancel, which fails the last photos with these codes and cancels the others.
        # "add_closed:<code>,...": as add_fails, but because the album turned out gone or closed.
        # "add_raises": the command fails before anything is sent, as the hub answers it.
        log(message)
        mode_file = script.with_suffix(".mode")
        mode = mode_file.read_text().strip() if mode_file.exists() else ""
        if mode == "add_raises":
            emit({"event": "error", "id": message["id"], "code": "command_failed",
                  "message": "shared_album_add failed: RuntimeError"})
            continue
        if mode.startswith("add_turned_down:"):
            emit({"event": "shared_album_added", "id": message["id"], "album_id": message["album_id"], "ok": False,
                  "code": mode.partition(":")[2], "added": [], "failed": []})
            continue
        ids = message["asset_ids"]
        codes = ["refused"] if mode == "add_partly" else []
        if mode.startswith(("add_fails:", "add_closed:")):
            codes = mode.partition(":")[2].split(",")
        progress = {"event": "shared_album_progress", "id": message["id"], "album_id": message["album_id"],
                    "total": len(ids) - codes.count("not_addable")}
        emit({**progress, "done": 0})
        if mode == "add_exits":
            mode_file.unlink()
            sys.exit(3)
        if mode.startswith("add_holds"):
            emit({**progress, "done": 1})
            held_post = message
            continue
        added = ids[:len(ids) - len(codes)]
        for done in range(1, progress["total"] - codes.count("not_sent") + 1):
            emit({**progress, "done": done})
        end_post(message, added, codes,
                 "album_unavailable" if mode.startswith("add_closed:") else "shared_album_add_failed")
    elif command == "album_waiting_cancel":
        log(message)
        waiting.clear()
        announce_waiting()
    elif command == "shared_album_cancel":
        log(message)
        if held_post and message["id"] == held_post["id"]:
            held_cancelled = True
            # "add_settles": iCloud takes its time over the last post, until a sync_start in another mode.
            if script.with_suffix(".mode").read_text().strip() != "add_settles":
                end_held_post()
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
        if held_done and mode != "hold_done":
            for done_row, done_asset_id in held_done:
                state(done_row, "done", asset_id=done_asset_id)
            held_done.clear()
        if held_removal and mode != "remove_holds":
            remove_from_album(held_removal, mode)
            held_removal = None
        if held_cancelled and mode != "add_settles":
            end_held_post()
        if held_upload_post and mode not in ("post_holds", "exit"):  # a crash answers nothing
            end_upload_post(*held_upload_post, [], {})
            held_upload_post = None
        if posts_later:  # the sync's own pass, which no new drop asked for
            end_upload_post(*posts_later, [], {})
            posts_later = None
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
        elif mode == "waiting_added":  # the sync added every photo that waited
            waiting.clear()
            announce_waiting()
        elif mode == "shared_closed":  # canSharedAlbums alone goes off
            emit({"event": "capabilities", "canUpload": enabled, "canAlbums": enabled})
        elif mode == "no_albums":  # canAlbums and canSharedAlbums go off; photos can still be deleted
            emit({"event": "capabilities", "canUpload": enabled, "canDelete": enabled})
        elif mode == "libraries_fail":  # as when discovery times out: still signed in
            emit({"event": "libraries_failed"})
        elif mode == "exit":
            mode_file.unlink()
            sys.exit(3)
    elif command == "shutdown":
        break
