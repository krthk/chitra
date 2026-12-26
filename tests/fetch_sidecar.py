#!/usr/bin/env python3
"""Stand-in for chitra-sync where the app and commands use one library at once (#500, #619).

Who shares what is the real thing: chitra_sync's starter, hub and download queue. Only the session and
iCloud are made up here. $CHITRA_TEST_SIDECAR is the script that starts this with sync's Python. In $XDG_DATA_HOME, `journal` gets one
line for each step ("PID step ..."), and these files steer it:
  auth     the answer to auth_resume, instead of "authenticated"; "crash" ends the server, and
           "not_lockable" stands for a file system without locks
  hold     while it exists, downloads of photos named "held..." and links to them don't end
  images   JSON: what the image of a photo whose id starts with the key holds
  work     while it exists, the server has work that goes on without the app
  outdated  if it exists, the server knows no "status" and "stop", as before #620
  room     how many images it keeps of each size, as a full cache would: the newest downloads
  starting  while it exists, a server that has started waits before it opens the library, as a slow one
           does: the app that started it gives up on it and leaves it to end by itself (#666)
Nothing ever comes of "slow", and "bad" can't be had.
"""

import argparse
import contextlib
import json
import os
from pathlib import Path
import sys
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "sync/src"))
from chitra_sync import starter  # noqa: E402
if "server" in sys.argv:
    from chitra_sync.db import SyncDatabase  # noqa: E402
    from chitra_sync.downloader import (PRIO_BACKGROUND, PRIO_EAGER_NEWEST, PRIO_EXPORT,  # noqa: E402
                                        PRIO_VIEWER_OR_EXPORT, Downloader)
    from chitra_sync.hub import Hub  # noqa: E402

home = Path(os.environ["XDG_DATA_HOME"])
auth = home / "auth"
LINKS = {"huge": {"size": 6000000000, "expires": 1798062180}, "held-link": {"size": 7000000000},
         "big": {"size": 7000000000}, "clip": {"size": 16}, "mid": {"size": 2097152}, "raw": {"size": 52428801}}


def log(*words):
    with (home / "journal").open("a") as f:
        f.write(" ".join([str(os.getpid()), *words]) + "\n")


def wait_for_release(asset_id, given_up=lambda: False):
    while asset_id == "slow" or (asset_id.startswith("held") and (home / "hold").exists()):
        if given_up():
            return
        time.sleep(0.02)


class Server:
    """What Hub needs of a SyncServer."""

    _retired = False

    def __init__(self, args, hub):
        self.hub = hub
        self.db = SyncDatabase(args.db)
        self.session = threading.Event()
        self.app_here = False
        self.links = []  # (client, request) that iCloud is still asked for
        self.kept = {}  # tier: the files downloaded, in order
        self.kept_lock = threading.Lock()  # without the app both viewer workers download exports
        self.downloads = Downloader(
            db=self.db, cache_dir=args.cache_dir, stop_event=threading.Event(), auth_ready=self.session,
            emit=hub.send, log=self._log, download=self.download, current_session=lambda: None,
            is_refusal=lambda exc: False, report_refused=lambda session, exc: False, error_text=str,
            on_queue_moved=lambda: None, on_cancel=lambda: None, app_here=lambda: self.app_here)
        self.downloads.start()

    def _log(self, message):
        self.hub.write(message)

    def download(self, asset_id, versions, *, target, tier, gen):
        wait_for_release(asset_id, lambda: self.downloads.is_cancelled(asset_id, tier, gen))
        if self.downloads.is_cancelled(asset_id, tier, gen):
            return 0
        if asset_id == "bad":
            raise RuntimeError("record gone")
        if asset_id == "empty":
            return 0
        images = json.loads((home / "images").read_text()) if (home / "images").exists() else {}
        data = next((text for name, text in images.items() if asset_id.startswith(name)), "original of " + asset_id)
        target.parent.mkdir(parents=True, exist_ok=True)
        with target.open("wb") as f:
            f.write(data.encode())
            if asset_id == "raw":
                f.truncate(50 * 1024 * 1024 + 1)
        if (home / "room").exists():
            room = int((home / "room").read_text())
            with self.kept_lock:
                kept = self.kept.setdefault(tier, [])
                kept.append(target)
                gone, kept[:] = kept[:-room], kept[-room:]
            for old in gone:
                old.unlink(missing_ok=True)
        log("downloaded", tier, asset_id)
        return target.stat().st_size

    def link(self, asked, client):
        wait_for_release(asked["asset_id"])
        try:
            self.links.remove((client, asked))
        except ValueError:
            return  # answered as the session ended
        found = LINKS.get(asked["asset_id"])
        self.hub.send({"event": "asset_link", "source_id": "icloud", **asked,
                       **({"url": "https://links.example/" + asked["asset_id"], **found} if found
                          else {"error": "record gone"})}, (client,))

    def handle_command(self, msg, client):
        cmd, ids, tier = msg["cmd"], msg.get("asset_ids", []), msg.get("tier")
        if cmd in ("fetch_assets", "cancel_fetches"):
            words = [tier, *(["make-way"] if msg.get("make_way") else []), *ids]
        else:
            words = [msg["asset_id"]] if "asset_id" in msg else []
        log("app" if client is None else "command", cmd, *words)
        if cmd == "hello":
            self.app_here = self.app_here or client is None
            self.hub.send({"event": "hello", "id": msg["id"], "ok": True, "asset_links": True}, (client,))
        elif cmd == "auth_resume":
            state = auth.read_text() if auth.exists() else "authenticated"
            if state == "crash":
                log("stop")
                os._exit(1)
            if state == "authenticated":
                self.session.set()
                self.downloads.wake()
            self.hub.send({"event": "auth_state", "state": state, "apple_id": "test@example.com", "hint": ""}, (client,))
        elif cmd == "sign_out":
            self.session.clear()
            self.downloads.fail_guests("offline or signed out of iCloud")
            while self.links:
                asking, asked = self.links.pop()
                self.hub.send({"event": "asset_link", "source_id": "icloud", **asked,
                               "error": "offline or signed out of iCloud"}, (asking,))
            # As chitra-sync: removing the library takes a while, and only then is a sign-in needed. This one
            # removes nothing, so it stays there: a window that closed after needs_login would leave photos to index.
            state = "clearing_library" if msg.get("remove_library") is True else "needs_login"
            self.hub.send({"event": "auth_state", "state": state, "apple_id": "", "hint": ""}, None)
        elif cmd == "fetch_assets":
            priority = {"high": PRIO_VIEWER_OR_EXPORT, "normal": PRIO_BACKGROUND,
                        "export": PRIO_EAGER_NEWEST if tier == "thumb" else PRIO_EXPORT}[msg["priority"]]
            self.downloads.queue_fetches(tier=tier, asset_ids=ids, priority=priority, order_ms={}, client=client,
                                         make_way=bool(msg.get("make_way")))
        elif cmd == "cancel_fetches":
            self.downloads.cancel_fetches(tier=tier, asset_ids=ids, client=client)
        elif cmd == "sync_start" and client is not None:  # nothing to sync with
            self.hub.send({"event": "sync_ended", "id": msg["id"], "ok": False, "reason": "recent"}, (client,))
        elif cmd == "asset_link":
            asked = {"asset_id": msg["asset_id"], "request_id": msg["request_id"]}
            self.links.append((client, asked))
            threading.Thread(target=self.link, args=(asked, client), daemon=True).start()

    def client_left(self, client):
        self.app_here = self.app_here and client is not None
        self.downloads.drop_client(client)

    def works_alone(self):
        return (home / "work").exists() or (home / "posting").exists()

    def stop_syncing(self):
        pass

    def report(self):
        work = (home / "work").exists()
        return {"sync": {"running": work, "phase": "crawl", "done": 20, "total": 80},
                "background": {"phase": "", "done": 0, "total": 0}, "uploading": work,
                "posting": (home / "posting").exists(), "auth": "authenticated"}

    def shutdown(self):
        log("stop")


parser = argparse.ArgumentParser()
parser.add_argument("role", choices=["start", "server"])
for name in ("--db", "--cache-dir", "--session-dir"):
    parser.add_argument(name, type=Path)
parser.add_argument("--lock-fd", type=int)
# `start` starts its server with `sys.executable -P -m chitra_sync.cli server ...`: that is this script.
args = parser.parse_args([a for a in sys.argv[1:] if a not in ("-P", "-m", "chitra_sync.cli")])
paths = {name: os.path.realpath(getattr(args, name)) for name in ("db", "cache_dir", "session_dir")}
if args.role == "start":
    if auth.exists() and auth.read_text() == "not_lockable":
        sys.exit(starter.EXIT_NOT_SHAREABLE)
    sys.executable = os.environ["CHITRA_TEST_SIDECAR"]
    folders = ["--db", str(args.db), "--cache-dir", str(args.cache_dir), "--session-dir", str(args.session_dir)]
    sys.exit(starter.start(args.db.parent, folders))
os.set_inheritable(args.lock_fd, False)
if (home / "outdated").exists():
    Hub._report = lambda self, conn, stop: self._left(conn)


def arrive(hub, conn, msg, introduce=Hub._introduce):
    if isinstance(msg, dict) and msg.get("role") in ("app", "guest"):
        log("arrive", msg["role"])
    introduce(hub, conn, msg)


Hub._introduce = arrive
hub = Hub(args.db.parent, paths)
log("start")
while (home / "starting").exists():
    time.sleep(0.02)
server = Server(args, hub)
with contextlib.suppress(BrokenPipeError):
    print("ready", flush=True)
nowhere = os.open(os.devnull, os.O_WRONLY)
os.dup2(nowhere, 1)
os.dup2(nowhere, 2)
hub.run(server)
hub.say_goodbye(0)
os._exit(0)  # not waiting for the threads
