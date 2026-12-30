"""Gives real `chitra-sync` processes a fake iCloud: test_shared_server.py puts this folder on
their PYTHONPATH, where Python imports a module of this name at start-up.

In $FAKE_ICLOUD, `journal` gets a line for each thing the server does, and these files steer it:
  hold     while it exists, downloads and links don't end (a download notices being cancelled)
  images/<asset id>  if it exists, what a download of that photo holds; else "the file"
  hang     while it exists, iCloud answers no request about the session
  down     if it exists, iCloud can't be reached with one
  expired  if it exists, iCloud refuses the saved session
  stuck    if it exists, SyncServer.shutdown() never returns
  no_sockets  if it exists, the server can't bind one
  zone     JSON: "new" photos were added to the library since it was synced, "gone" ones deleted
  hold_sync  while it exists, a sync's requests of the kinds it names (query, changes, lookup) don't end
  refuse   if it exists, iCloud refuses a sync's requests and uploads, as of an expired session
  break_sync  if it exists, a sync's requests fail
  break_command  if it exists, a guest's sync_start fails in the server
  hold_command  while it exists, the command `busy` doesn't end
  refuse_downloads  the same, of downloads only
  album    if it exists, the account has an album AL, without photos
  shared_albums  if it exists, the account has a Shared Album FRIENDS, which takes posts
  hold_post  while it exists, a post to it doesn't end
  hold_upload  while it exists, uploads don't end
  hold_write  while it exists, a change to photos, albums or a Shared Album's posts doesn't end
  break_write  if it exists, those changes fail
  signals_elsewhere  if it exists, the kernel gives SIGTERM to another thread than the main one
  build    if it exists, the build of chitra-sync's files on disk as a server sees it: write
           another one for an update
$FAKE_HUB, as JSON, replaces constants of hub.py, $FAKE_DB those of db.py.
"""

import json
import os
import signal
import sys
import threading
import time
from pathlib import Path
from types import SimpleNamespace

if "server" in sys.orig_argv:
    from fake_apple import FakeApple, _Service
    from fake_cloudkit import FACE_OF_PERSON, FakeLibrary, FakeZone, _FakeClient

    from pyicloud.common.cloudkit.models import CKRecord, CKTombstoneRecord
    from pyicloud.services.photos.exceptions import PhotosAuthError

    from chitra_sync import db, hub, server, uploads, writing

    home = Path(os.environ["FAKE_ICLOUD"])

    def journal(*words: str) -> None:
        with (home / "journal").open("a") as f:
            f.write(" ".join(words) + "\n")

    class Apple(FakeApple):
        def answer(self, api, request):
            journal("session", str(request.url).rsplit("/", 1)[-1].split("?")[0])
            while (home / "hang").exists():
                time.sleep(0.01)
            self.down, self.rejects_session = (home / "down").exists(), (home / "expired").exists()
            return super().answer(api, request)

    class SharedAlbum:  # without photos
        id, name, sharing_type, service, _album_location = "FRIENDS", "Friends", "owned", None, ""
        is_web_upload_supported = True

        def _get_photos_at(self, *_):
            return []

    def photos(service, opened=_Service.photos.fget):
        journal("libraries", "opened")
        found = opened(service)
        if (home / "shared_albums").exists():
            found._shared_library = SimpleNamespace(refresh_albums=lambda: [SharedAlbum()])
        return found

    def post_file(_service, _location, _album, path, *, filename, **_):
        journal("post", filename)
        while (home / "hold_post").exists():
            time.sleep(0.01)
        return SimpleNamespace(job_id=filename)

    def wait_for_jobs(_service, _location, jobs, **_):
        return {job: SimpleNamespace(status="COMPLETED") for job in jobs}

    def write(what: str, count: int) -> None:
        journal("write", what, str(count))
        while (home / "hold_write").exists():
            time.sleep(0.01)
        if (home / "break_write").exists():
            raise RuntimeError("out of order")

    def modify(_client, *, operations, **_):
        """Takes every change to photos and albums, and forgets it."""
        write(operations[0].record.recordType, len(operations))
        return SimpleNamespace(records=[
            CKTombstoneRecord(recordName=op.record.recordName, deleted=True) if op.operationType == "forceDelete"
            else CKRecord.model_validate(op.record.model_dump(exclude_none=True) | {"recordChangeTag": "tag"})
            for op in operations])

    def lookup(self, really=_FakeClient.lookup, **request):
        found = really(self, **request)
        for record in found.records:
            record.recordChangeTag = "tag"  # which a change sends back
        return found

    def delete_assets(_service, _location, _album, posts):
        write("post", len(posts))
        return dict.fromkeys(posts, True)

    class Download:
        def __init__(self, asset_id: str) -> None:
            self.asset_id = asset_id

        def iter_content(self, _size: int):
            journal("download", self.asset_id)
            image = home / "images" / self.asset_id
            if image.exists():
                yield image.read_bytes()
                return
            yield b"the "
            while (home / "hold").exists():
                yield b"."
                time.sleep(0.01)
            yield b"file"

    def link(asset) -> dict:
        journal("link", asset.asset_id)
        while (home / "hold").exists():
            time.sleep(0.01)
        return {"url": f"https://links.example/{asset.asset_id}", "size": 1}

    class Uploads:
        """The library uploads go to. It takes every file but one named "bad", and can't read them back. A
        file named after a photo of the library is that photo, which the catalog has: it can be posted."""

        def __init__(self) -> None:
            self._client = self
            self.zone_id, self.lookup, self.modify = library.zone_id, library._client.lookup, library._client.modify

        def upload_file(self, path: str, **_):
            journal("upload", Path(path).stem)
            while (home / "hold_upload").exists():
                time.sleep(0.01)
            if (home / "refuse").exists():
                raise PhotosAuthError("401 Unauthorized")
            if Path(path).stem == "bad":
                raise RuntimeError("not a photo")
            stem = Path(path).stem
            return SimpleNamespace(cplAsset=stem if stem.startswith("alice-") else f"A_{stem}", is_duplicate=False)

        def _hydrate_uploaded_asset(self, _result):
            raise RuntimeError("not indexed yet")

    def run_sync(self, mode: str, really=server.SyncServer._run_sync) -> None:
        journal("sync", mode)
        really(self, mode)

    def sync_for_guest(self, *args, really=server.SyncServer._sync_for_guest) -> None:
        if (home / "break_command").exists():
            raise RuntimeError("out of order")
        really(self, *args)
        journal("guest_sync", "asked")

    def start_write(self, name, change, *args, really=server.SyncServer._start_write):
        def run(*args) -> None:
            try:
                change(*args)
            finally:
                journal("change", "ended")
        return really(self, name, run, *args)

    def handle_command(self, msg, client=None, really=server.SyncServer.handle_command):
        if msg.get("cmd") != "busy":
            return really(self, msg, client)
        journal("busy", "now")
        while (home / "hold_command").exists():
            time.sleep(0.01)

    def shutdown(self, really=server.SyncServer.shutdown) -> None:
        if (home / "stuck").exists():
            journal("shutdown", "stuck")
            while True:
                time.sleep(60)
        really(self)

    def run(self, sync_server, really=hub.Hub.run) -> None:
        if (home / "signals_elsewhere").exists():
            threading.Thread(target=threading.Event().wait, daemon=True).start()
            signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGTERM})  # and in the threads to come
        really(self, sync_server)

    hub.Hub.run = run
    if (home / "no_sockets").exists():
        def socket_path(_dir_fd: int) -> str:
            raise PermissionError(1, "Operation not permitted")

        hub.socket_path = socket_path

    def sync_request(kind: str, offset: int) -> None:
        journal("request", kind, str(offset))
        held = home / "hold_sync"
        while True:
            try:
                if kind not in held.read_text():
                    break
            except FileNotFoundError:
                break
            time.sleep(0.01)
        if (home / "refuse").exists():
            raise PhotosAuthError("401 Unauthorized")
        if (home / "break_sync").exists():
            raise RuntimeError("out of order")

    vars(hub).update(json.loads(os.environ.get("FAKE_HUB", "{}")))
    hub.build_id = lambda built=hub.build_id: (home / "build").read_text() if (home / "build").exists() else built()
    vars(db).update(json.loads(os.environ.get("FAKE_DB", "{}")))
    server.SyncServer.shutdown = shutdown
    server.SyncServer.handle_command = handle_command
    server.SyncServer._start_write = start_write
    _FakeClient.lookup, _FakeClient.modify = lookup, modify
    FakeLibrary._client = property(lambda self: self.all._client)
    FakeLibrary.correlated_album_creation_available = Uploads.correlated_album_creation_available = True
    zone = FakeZone(count=120, prefix="alice-")
    if (home / "zone").exists():  # with the changes the catalog's sync token is after
        zone.set_person("alice-person", "alice-name")
        zone.set_crop("alice-crop", "alice-person")
        zone.set_faces(7, FACE_OF_PERSON)  # as test_accounts.py's zones have
        since = json.loads((home / "zone").read_text())
        zone.add_new(since.get("new", 0))
        zone.remove_permanently(list(range(since.get("gone", 0))))
    if (home / "album").exists():
        zone.add_album("AL", [])
    zone.fault_hook = sync_request
    library = FakeLibrary(zone)
    apple = Apple({"alice@example.com": ("1001", zone)})
    _Service.photos = property(photos)
    server.PyiCloudService = apple.service
    server._original_link = link
    writing.post_file, writing.wait_for_jobs, writing.delete_assets = post_file, wait_for_jobs, delete_assets
    writing._files_to_post = lambda _asset, _video: [("", ".jpg")]
    server.SyncServer._open_url_download = lambda self, asset, _url: Download(asset.asset_id)
    server.SyncServer._run_sync = run_sync
    server.SyncServer._sync_for_guest = sync_for_guest
    uploads.Uploader._personal_library = lambda self: Uploads()

    def open_download(self, asset, version: str) -> Download:
        if (home / "refuse_downloads").exists():
            raise PhotosAuthError("401 Unauthorized")
        return Download(asset.asset_id)

    server.SyncServer._open_asset_download = open_download
    journal("server", str(os.getpid()))
