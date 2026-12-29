"""Upload queue (F3.7, #236): production code against a mocked iCloud upload boundary."""

import base64
import datetime as dt
import inspect
import io
import json
from pathlib import Path
import tempfile
import threading
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import requests
from pyicloud.common.cloudkit.models import CKRecord
from pyicloud.services.photos.client import PhotosCloudKitClient
from pyicloud.services.photos.constants import PRIMARY_ZONE
from pyicloud.services.photos.exceptions import PhotosApiError, PhotosAuthError
from pyicloud.services.photos.models import PhotosPutAssetResult
from pyicloud.services.photos.service import PhotoLibrary

from chitra_sync import uploads as uploads_mod
from chitra_sync.downloader import PRIO_BACKGROUND, PRIO_VIEWER_OR_EXPORT
from chitra_sync.server import SyncServer
from test_server import _FakeAsset, _parse_events


class FakeUploads:
    """Stands in for pyicloud's PhotosClient.upload_file and the library's read-back."""

    def __init__(self):
        self.calls = []
        self.failures = []  # raised by the next uploads, in order
        self.duplicates = set()  # file stems iCloud already holds
        self.zone_id = dict(PRIMARY_ZONE)
        # pyicloud's own answer for the real library is pinned in test_libraries.py.
        self.correlated_album_creation_available = True
        self._client = self
        self.during_upload = None  # called while a file uploads
        self.read_back_fails = False
        self.all = SimpleNamespace(_client=self)  # CloudKit writes (album relations) go here
        self.relations = []
        self.modify_failures = []
        self.created_albums = []  # titles, in order
        self.create_failures = []

    def next_album_id(self):
        return f"ALBUM{len(self.created_albums) + 1}"

    def modify(self, *, operations, zone_id, atomic):
        (op,) = operations
        if op.record.recordType == "CPLAlbum":  # a new album, acknowledged in full
            if self.create_failures:
                raise self.create_failures.pop(0)
            sent = op.record.model_dump(mode="json")
            self.created_albums.append(base64.b64decode(sent["fields"]["albumNameEnc"]["value"]).decode())
            return SimpleNamespace(records=[CKRecord(recordName=sent["recordName"], recordType="CPLAlbum",
                                                     recordChangeTag="1", fields=sent["fields"])])
        if self.modify_failures:
            raise self.modify_failures.pop(0)
        self.relations.append((op.record.recordType, op.record.recordName, zone_id.zoneName))
        return SimpleNamespace(records=[SimpleNamespace(recordName=op.record.recordName)])

    def upload_file(self, path, *, zone_name, import_group=None):
        self.calls.append((path, zone_name))
        if self.during_upload:
            self.during_upload(path)
        if self.failures:
            raise self.failures.pop(0)
        stem = Path(path).stem
        return SimpleNamespace(cplAsset=f"A_{stem}", cplMaster=f"M_{stem}", is_duplicate=stem in self.duplicates,
                               filename=Path(path).name)

    def _hydrate_uploaded_asset(self, result):
        if self.read_back_fails:
            raise PhotosApiError("not indexed yet") if self.read_back_fails is True else self.read_back_fails
        video = result.filename.lower().endswith((".mov", ".mp4"))
        return _FakeAsset(result.cplAsset, result.filename, dt.datetime(2025, 9, 12, tzinfo=dt.timezone.utc),
                          item_type="movie" if video else "image")


def _offline():
    exc = PhotosApiError("no answer")
    exc.__cause__ = requests.ConnectionError()
    return exc


class UploadQueueTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.files = self.root / "files"
        self.files.mkdir()
        self.icloud = FakeUploads()
        album_ids = patch("chitra_sync.writes._new_album_id", self.icloud.next_album_id)
        album_ids.start()
        self.addCleanup(album_ids.stop)
        self.server = self.start_server()

    def tearDown(self):
        self.server.shutdown()
        self.tmp.cleanup()

    def start_server(self, *, signed_in=True):
        self.out = io.StringIO()
        server = SyncServer(db_path=self.root / "catalog.db", cache_dir=self.root / "cache",
                            session_dir=self.root / "session", out_stream=self.out, err_stream=io.StringIO())
        server.db.claim_library("", "synthetic")
        server._libraries = {"primary": self.icloud}
        if signed_in:
            server._auth_ready.set()
        server.handle_command({"cmd": "hello", "id": 1, "icloud_writes": True})
        self.drain(server)
        return server

    def file(self, name, data=b"synthetic"):
        path = self.files / name
        path.write_bytes(data)
        return str(path)

    def drain(self, server=None):
        uploader = (server or self.server)._uploader
        for _ in range(20):
            thread = uploader._thread
            if thread is None:
                return
            thread.join(timeout=5)
        self.fail("upload worker did not finish")

    def upload(self, *paths, hold=False, album_id=None, **meta):
        target = {} if album_id is None else {"album_id": album_id}
        self.server.handle_command({"cmd": "upload", "id": 7, "hold": hold, **target,
                                    "files": [{"path": p, **meta} for p in paths]})
        self.drain()
        return [e for e in self.events() if e.get("event") == "upload_queued"][-1]

    def placeholders(self):
        with self.server.db._lock:
            return [tuple(r) for r in self.server.db._conn.execute(
                "SELECT a.asset_id, m.filename, m.item_type, a.capture_epoch_ms, a.local_day, m.width,"
                " a.media_kinds FROM assets a JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id"
                " WHERE a.source_id = 'upload' ORDER BY a.asset_id")]

    def events(self, kind=None):
        events = _parse_events(self.out)
        return [e for e in events if e.get("event") == kind] if kind else events

    def states(self):
        return [(e["path"].rsplit("/", 1)[-1], e["state"], e.get("code", "")) for e in self.events("upload_state")]

    def catalog_ids(self):
        with self.server.db._lock:
            return {r[0] for r in self.server.db._conn.execute("SELECT asset_id FROM assets")}

    def test_files_upload_in_order_into_the_catalog_and_cache(self):
        paths = [self.file("DSC04812.JPG", b"jpeg bytes"), self.file("IMG_2231.HEIC"), self.file("MVI_0098.MOV", b"movie")]
        reply = self.upload(*paths)
        self.assertTrue(reply["ok"])
        self.assertEqual([u["path"] for u in reply["uploads"]], paths)
        self.assertEqual([c for c in self.icloud.calls], [(p, "PrimarySync") for p in paths])
        self.assertEqual([s for s in self.states() if s[1] != "uploading"],
                         [("DSC04812.JPG", "done", ""), ("IMG_2231.HEIC", "done", ""), ("MVI_0098.MOV", "done", "")])
        done = [e for e in self.events("upload_state") if e["state"] == "done"]
        self.assertEqual([e["asset_id"] for e in done], ["A_DSC04812", "A_IMG_2231", "A_MVI_0098"])
        self.assertEqual(self.catalog_ids(), {"A_DSC04812", "A_IMG_2231", "A_MVI_0098"})
        self.assertEqual(self.server.db.pending_uploads(), [])
        self.assertTrue(self.events("catalog_batch"))
        # Each completion's upload_state must precede its placeholder-removing catalog_batch (#795)
        # so the UI updates focus/viewer/selection keys before starting the reload.
        all_events = self.events()
        done_indices = [i for i, e in enumerate(all_events)
                        if e.get("event") == "upload_state" and e.get("state") == "done"]
        delete_batch_indices = [i for i, e in enumerate(all_events)
                                if e.get("event") == "catalog_batch" and e.get("deleted", 0) > 0]
        self.assertEqual(len(done_indices), 3)
        self.assertEqual(len(delete_batch_indices), 3)
        for d_idx, b_idx in zip(done_indices, delete_batch_indices):
            self.assertLess(d_idx, b_idx)
        # The bytes just uploaded become the cached original (for a video too: playback and
        # export both find it there), so nothing downloads again.
        with self.server.db._lock:
            cached = {(r[0], r[1]) for r in self.server.db._conn.execute("SELECT tier, rel_path FROM cache_entries")}
        self.assertEqual({tier for tier, _ in cached}, {"original"})
        self.assertEqual(len(cached), 3)
        jpeg = next(rel for tier, rel in cached if rel.endswith(".jpg"))
        self.assertEqual((self.root / "cache" / jpeg).read_bytes(), b"jpeg bytes")
        self.assertEqual(Path(paths[0]).read_bytes(), b"jpeg bytes")  # the user's file is untouched
        # Each copy is announced like a download, so the UI keeps the cache within its budget,
        # and no temporary file is left behind.
        self.assertEqual({e["rel_path"] for e in self.events("asset_ready")}, {rel for _, rel in cached})
        self.assertEqual([p.name for p in (self.root / "cache").rglob("*") if p.name.startswith(".")], [])

    def test_nothing_is_queued_without_the_capability_or_for_bad_paths(self):
        good = self.file("a.jpg")
        for files in ([], [{"path": "relative.jpg"}], [{"path": str(self.files / "missing.jpg")}],
                      [{"path": self.file("notes.txt")}], [{"path": good}, {"path": str(self.files)}],
                      # iCloud's putAsset refuses these with 415 (live probe, #235)
                      [{"path": self.file("anim.gif")}], [{"path": self.file("scan.tif")}],
                      [{"path": self.file("scan.TIFF")}],
                      [{"path": good, "capture_ms": "2025"}], [{"path": good, "tz_offset_sec": 86400}],
                      [{"path": good, "width": 2**63}], [{"path": good, "capture_ms": 10**18}], [good], "a.jpg"):
            with self.subTest(files=files):
                self.server.handle_command({"cmd": "upload", "id": 3, "files": files})
                self.assertEqual(self.events("upload_queued")[-1]["code"], "invalid_request")
        self.server.handle_command({"cmd": "upload", "id": 3, "files": [{"path": good}], "hold": "yes"})
        self.assertEqual(self.events("upload_queued")[-1]["code"], "invalid_request")
        self.server.handle_command({"cmd": "hello", "id": 4, "icloud_writes": False})
        self.server.handle_command({"cmd": "upload", "id": 5, "files": [{"path": good}]})
        self.assertEqual(self.events("upload_queued")[-1]["code"], "writes_unavailable")
        self.assertEqual(self.server.db.pending_uploads(), [])
        self.assertEqual(self.placeholders(), [])
        self.assertEqual(self.icloud.calls, [])

    def test_held_files_show_as_placeholders_and_wait_for_release_or_undo(self):
        keep, undo = self.file("IMG_1.HEIC"), self.file("MVI_2.MOV")
        capture = int(dt.datetime(2025, 9, 12, 14, 30, tzinfo=dt.timezone.utc).timestamp() * 1000)
        reply = self.upload(keep, undo, hold=True, capture_ms=capture, tz_offset_sec=7200, width=4032,
                            height=3024)
        ids = [u["upload_id"] for u in reply["uploads"]]
        # Placeholders appear at once, at their capture date and size.
        self.assertEqual(self.placeholders(), [
            (f"u{ids[0]}", "IMG_1.HEIC", "image", capture, 20250912, 4032, 0),
            (f"u{ids[1]}", "MVI_2.MOV", "video", capture, 20250912, 4032, 1)])
        self.assertTrue(self.events("catalog_batch"))
        self.assertEqual(self.icloud.calls, [])  # nothing leaves while the Undo window is open

        self.server.handle_command({"cmd": "upload_discard", "upload_ids": [ids[1]]})
        self.server.handle_command({"cmd": "upload_release", "upload_ids": [ids[0], ids[1]]})
        self.drain()
        self.assertEqual(self.icloud.calls, [(keep, "PrimarySync")])
        self.assertEqual(self.placeholders(), [])  # replaced by the iCloud asset
        self.assertEqual(self.catalog_ids(), {"A_IMG_1"})
        self.assertTrue(Path(undo).is_file())

    def test_a_hold_left_by_a_crashed_ui_is_released_on_the_next_hello(self):
        self.upload(self.file("a.jpg"), hold=True)
        self.server.shutdown()
        self.server = self.start_server()
        self.assertEqual(self.catalog_ids(), {"A_a"})

    def test_an_offline_queue_waits_survives_a_restart_and_resumes(self):
        self.icloud.failures = [_offline()]
        a, b = self.file("a.jpg"), self.file("b.jpg")
        self.upload(a, b)
        # It waits rather than failing, and nothing retries on a timer.
        self.assertEqual(self.states()[-1], ("a.jpg", "queued", "network"))
        self.assertEqual(len(self.icloud.calls), 1)
        self.assertEqual([r["state"] for r in self.server.db.pending_uploads()], ["queued", "queued"])

        self.server.shutdown()
        self.server = self.start_server(signed_in=False)
        # A reconnecting UI hears what is still waiting, and nothing moves while signed out.
        self.assertEqual(self.states(), [("a.jpg", "queued", ""), ("b.jpg", "queued", "")])
        self.assertEqual(len(self.icloud.calls), 1)

        self.server._auth_ready.set()
        self.server.handle_command({"cmd": "sync_start", "mode": "incremental"})
        self.drain()
        self.assertEqual(self.catalog_ids(), {"A_a", "A_b"})
        self.assertEqual(self.server.db.pending_uploads(), [])
        self.assertEqual(self.placeholders(), [])

    def test_a_failed_file_waits_for_retry_or_discard(self):
        self.icloud.failures = [PhotosApiError("rejected"), PhotosApiError("rejected")]
        a, b, c = self.file("a.jpg"), self.file("b.jpg"), self.file("c.jpg")
        reply = self.upload(a, b, c)
        ids = {Path(u["path"]).name: u["upload_id"] for u in reply["uploads"]}
        failed = [s for s in self.states() if s[1] == "failed"]
        self.assertEqual(failed, [("a.jpg", "failed", "upload_failed"), ("b.jpg", "failed", "upload_failed")])
        self.assertEqual(self.catalog_ids(), {"A_c", f"u{ids['a.jpg']}", f"u{ids['b.jpg']}"})  # the rest carries on

        self.server.handle_command({"cmd": "upload_retry", "upload_ids": [ids["a.jpg"], 999]})
        self.drain()
        self.server.handle_command({"cmd": "upload_discard", "upload_ids": [ids["b.jpg"]]})
        self.assertEqual(self.catalog_ids(), {"A_a", "A_c"})
        self.assertEqual(self.states()[-1], ("b.jpg", "discarded", ""))
        self.assertEqual(self.server.db.pending_uploads(), [])
        self.assertTrue(Path(b).is_file())

    def test_a_duplicate_is_reported_with_the_photo_icloud_already_has(self):
        self.icloud.duplicates = {"dup"}
        self.upload(self.file("dup.jpg"))
        self.assertEqual(self.states()[-1], ("dup.jpg", "duplicate", ""))
        self.assertEqual(self.events("upload_state")[-1]["asset_id"], "A_dup")
        with self.server.db._lock:
            self.assertEqual(self.server.db._conn.execute("SELECT COUNT(*) FROM cache_entries").fetchone()[0], 0)

    def test_an_expired_session_keeps_the_file_queued_and_takes_the_capability_away(self):
        self.icloud.failures = [PhotosAuthError("401")]
        self.upload(self.file("a.jpg"))
        self.assertEqual(self.states()[-1], ("a.jpg", "queued", ""))
        self.assertEqual(self.events("auth_state")[-1]["state"], "session_expired")
        self.assertFalse(self.events("capabilities")[-1]["canUpload"])
        self.assertEqual(len(self.server.db.pending_uploads()), 1)

    def test_shutdown_while_the_worker_is_being_started_waits_for_it(self):
        uploader = self.server._uploader
        starting, go_on = threading.Event(), threading.Event()
        self.addCleanup(go_on.set)

        class SlowToStart(threading.Thread):
            def start(self):
                starting.set()
                go_on.wait(timeout=10)
                super().start()

        failed = []

        def join():
            try:
                uploader.join(timeout=10)
            except RuntimeError as exc:
                failed.append(exc)

        kicker, joiner = threading.Thread(target=uploader.kick), threading.Thread(target=join)
        with patch.object(uploads_mod, "threading", SimpleNamespace(Thread=SlowToStart)):
            kicker.start()
            self.assertTrue(starting.wait(timeout=5))
            joiner.start()
            joiner.join(timeout=0.2)
            self.assertEqual(failed, [])
            self.assertTrue(joiner.is_alive(), "join() returned before the worker had started")
            go_on.set()
            kicker.join(timeout=5)
        joiner.join(timeout=5)
        self.assertFalse(joiner.is_alive())
        self.assertEqual(failed, [])
        self.assertIsNone(uploader._thread)

    def test_a_discard_that_lands_as_the_worker_picks_the_file_is_never_ignored(self):
        a = self.file("a.jpg")
        reply = self.upload(a, hold=True)
        upload_id = reply["uploads"][0]["upload_id"]
        pick = self.server.db.next_queued_upload

        def pick_then_discard():
            row = pick()
            # The user's Discard arrives just after the worker read the queue.
            racer = threading.Thread(target=self.server.handle_command,
                                     args=({"cmd": "upload_discard", "upload_ids": [upload_id]},))
            racer.start()
            racer.join(timeout=0.5)
            return row

        self.server.db.next_queued_upload = pick_then_discard
        self.server.handle_command({"cmd": "upload_release", "upload_ids": [upload_id]})
        self.drain()
        del self.server.db.next_queued_upload
        uploaded = bool(self.icloud.calls)
        discarded = ("a.jpg", "discarded", "") in self.states()
        self.assertNotEqual(uploaded, discarded, self.states())

    def test_an_expired_session_while_finding_the_library_takes_the_capability_away(self):
        def expired(**_):
            raise PhotosAuthError("401")
        self.server._ensure_libraries = expired
        self.upload(self.file("a.jpg"))
        self.assertEqual(self.states()[-1], ("a.jpg", "queued", ""))
        self.assertEqual(self.events("auth_state")[-1]["state"], "session_expired")

    def test_an_auth_error_from_a_replaced_session_leaves_the_new_one_alone(self):
        new_session = object()

        def sign_in_meanwhile(_path):
            self.server._api = new_session
        self.icloud.during_upload = sign_in_meanwhile
        self.icloud.failures = [PhotosAuthError("401")]
        self.upload(self.file("a.jpg"))
        self.server._api = None
        self.assertEqual(self.states()[-1], ("a.jpg", "queued", ""))
        self.assertEqual(self.events("auth_state"), [])
        self.assertTrue(self.server._auth_ready.is_set())

    def test_a_file_that_cannot_be_read_fails_without_blaming_the_session(self):
        self.icloud.failures = [FileNotFoundError(2, "No such file", "/x/IMG_401.jpg")]
        self.upload(self.file("IMG_401.jpg"), self.file("b.jpg"))
        self.assertIn(("IMG_401.jpg", "failed", "file_missing"), self.states())
        self.assertEqual(self.events("auth_state"), [])
        self.assertIn("A_b", self.catalog_ids())  # the queue carries on

    def test_a_photo_that_cannot_be_read_back_yet_is_fetched_by_a_sync(self):
        self.icloud.read_back_fails = True
        syncs = []
        self.server._start_sync = lambda *, mode, **_: syncs.append(mode)
        self.server._api = object()
        self.upload(self.file("a.jpg"))
        self.assertEqual(self.states()[-1], ("a.jpg", "done", ""))
        self.assertEqual(syncs, ["incremental"])
        self.assertEqual(self.placeholders(), [])

        # A sync already running gets an incremental pass queued after it, not dropped.
        self.server._sync_running = True
        self.upload(self.file("b.jpg"))
        self.assertEqual(self.server._sync_next_mode, "incremental")
        self.server._sync_running, self.server._sync_next_mode = False, None

        # Syncing that was paused stays so.
        self.server.handle_command({"cmd": "sync_stop"})
        self.upload(self.file("c.jpg"))
        self.assertEqual(syncs, ["incremental"])
        self.server._api = None

    def test_an_app_that_starts_paused_gets_no_sync_from_an_upload(self):
        self.icloud.read_back_fails = True
        syncs = []

        def upload(name):
            self.server._start_sync = lambda *, mode, **_: syncs.append(mode)
            self.server._api = object()
            self.upload(self.file(name))
            self.assertEqual(self.states()[-1], (name, "done", ""))
            self.server._api = None

        self.server.handle_command({"cmd": "hello", "id": 2, "icloud_writes": True, "sync_paused": True})
        upload("a.jpg")
        self.server.handle_command({"cmd": "hello", "id": 1, "sync_paused": False}, "a guest")
        upload("b.jpg")
        self.assertEqual(syncs, [])

        # The server that takes over after a sign-out hears no other hello.
        self.server = self.server.handle_command({"cmd": "sign_out", "id": 3})
        self.server.db.claim_library("", "synthetic")
        self.server._libraries = {"primary": self.icloud}
        self.server._auth_ready.set()
        upload("c.jpg")
        self.assertEqual(syncs, [])

        self.server.handle_command({"cmd": "sync_start", "mode": "incremental"})  # resumed
        upload("d.jpg")
        self.assertEqual(syncs, ["incremental"] * 2)

    def test_a_duplicate_keeps_the_photos_details(self):
        # pyicloud reads an upload back without the fields asset_details comes from.
        self.icloud.duplicates = {"dup"}
        path = self.file("dup.jpg")
        self.upload(path)
        db = self.server.db
        with db._write() as cur:  # as a sync stores them
            cur.execute("INSERT INTO asset_details (source_id, asset_id, camera_model) VALUES ('icloud', 'A_dup', 'M')")
        self.upload(path)
        self.assertEqual(self.states()[-1], ("dup.jpg", "duplicate", ""))
        with db._lock:
            rows = db._conn.execute("SELECT asset_id, camera_model FROM asset_details").fetchall()
        self.assertEqual([tuple(r) for r in rows], [("A_dup", "M")])

    def test_a_duplicate_keeps_a_delete_confirmed_meanwhile(self):
        self.icloud.duplicates = {"dup"}
        self.server._deleted_overrides.add(("PrimarySync", "A_dup"))
        self.upload(self.file("dup.jpg"))
        with self.server.db._lock:
            deleted = self.server.db._conn.execute(
                "SELECT is_deleted FROM assets WHERE asset_id = 'A_dup'").fetchone()[0]
        self.assertEqual(deleted, 1)

    def test_a_file_changed_while_uploading_is_not_cached_as_the_uploaded_photo(self):
        self.icloud.during_upload = lambda path: Path(path).write_bytes(b"edited, and longer")
        self.upload(self.file("a.jpg", b"sent"))
        self.assertEqual(self.states()[-1], ("a.jpg", "done", ""))
        with self.server.db._lock:
            self.assertEqual(self.server.db._conn.execute("SELECT COUNT(*) FROM cache_entries").fetchone()[0], 0)

    def test_ids_sqlite_cant_hold_are_ignored(self):
        self.upload(self.file("a.jpg"), hold=True)
        for cmd in ("upload_discard", "upload_release", "upload_retry"):
            self.server.handle_command({"cmd": cmd, "upload_ids": [2**63, -1, 0]})
        self.assertEqual(len(self.server.db.pending_uploads()), 1)

    def test_a_dropped_connection_leaves_the_file_queued(self):
        for exc in (requests.ConnectionError("reset"), requests.Timeout("slow")):
            with self.subTest(exc=exc):
                self.icloud.failures = [exc]
                self.upload(self.file("a.jpg"))
                self.assertEqual(self.states()[-1], ("a.jpg", "queued", "network"))
                self.server.handle_command({"cmd": "upload_discard",
                                            "upload_ids": [r["upload_id"] for r in self.server.db.pending_uploads()]})

    def test_a_failed_file_can_be_discarded_as_soon_as_it_is_reported(self):
        self.icloud.failures = [PhotosApiError("rejected")]
        seen = []
        emit = self.server._emit

        def discard_on_failure(event):
            emit(event)
            if event.get("event") == "upload_state" and event["state"] == "failed":
                seen.append(self.server._uploader.current)
        self.server._emit = discard_on_failure
        self.upload(self.file("a.jpg"))
        self.assertEqual(seen, [None])

    def test_signing_out_during_the_cache_copy_leaves_nothing_behind(self):
        real_copy = uploads_mod.shutil.copyfile

        def copy_then_retire(src, dst):
            real_copy(src, dst)
            self.server._retired = True
        uploads_mod.shutil.copyfile = copy_then_retire
        try:
            self.upload(self.file("a.jpg"))
        finally:
            uploads_mod.shutil.copyfile = real_copy
            self.server._retired = False
        self.assertEqual([p for p in (self.root / "cache").rglob("*") if p.is_file()], [])
        with self.server.db._lock:
            self.assertEqual(self.server.db._conn.execute("SELECT COUNT(*) FROM cache_entries").fetchone()[0], 0)
        self.assertEqual(self.events("asset_ready"), [])

    def test_more_ids_than_sqlite_takes_in_one_statement(self):
        reply = self.upload(self.file("a.jpg"), hold=True)
        # Past 250k, the most any SQLite build takes in one statement by default.
        ids = list(range(100_000, 360_000)) + [reply["uploads"][0]["upload_id"]]
        self.server.handle_command({"cmd": "upload_retry", "upload_ids": ids})
        self.server.handle_command({"cmd": "upload_discard", "upload_ids": ids})
        self.assertEqual(self.states()[-1], ("a.jpg", "discarded", ""))
        self.assertEqual(self.server.db.pending_uploads(), [])

    def album(self, album_id, kind="album", zone="PrimarySync", source="icloud"):
        with self.server.db._write() as cur:
            cur.execute("INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES (?, ?, ?, ?, ?)",
                        (source, album_id, zone, kind, album_id))

    def members(self, album_id):
        with self.server.db._lock:
            return sorted(tuple(r) for r in self.server.db._conn.execute(
                "SELECT source_id, asset_id FROM album_assets WHERE album_id = ?", (album_id,)))

    def test_files_dropped_on_an_album_join_it_in_icloud(self):
        self.album("TRIP")
        reply = self.upload(self.file("a.jpg"), hold=True, album_id="TRIP")
        self.assertTrue(reply["ok"])
        upload_id = reply["uploads"][0]["upload_id"]
        # The placeholder shows in the album at once.
        self.assertEqual(self.members("TRIP"), [("upload", f"u{upload_id}")])
        self.server.handle_command({"cmd": "upload_release", "upload_ids": [upload_id]})
        self.drain()
        self.assertEqual(self.icloud.relations, [("CPLContainerRelation", "A_a-IN-TRIP", "PrimarySync")])
        self.assertEqual(self.members("TRIP"), [("icloud", "A_a")])
        self.assertEqual(self.states()[-1], ("a.jpg", "done", ""))
        self.assertTrue(self.events("albums_updated"))

    def test_the_upload_running_as_the_app_leaves_finishes_and_the_next_waits(self):
        """With a guest still connected, the server goes on without the app (#617)."""
        self.album("TRIP")
        self.icloud.during_upload = lambda _path: self.server.client_left(None)
        for name in ("a.jpg", "b.jpg"):
            self.server.db.enqueue_uploads([{"path": self.file(name)}], album_id="TRIP")
        self.server._uploader.kick()
        self.drain()
        self.assertEqual(self.icloud.relations, [("CPLContainerRelation", "A_a-IN-TRIP", "PrimarySync")])
        self.assertEqual(self.states()[-1], ("a.jpg", "done", ""))
        self.assertEqual([Path(r["path"]).name for r in self.server.db.pending_uploads()], ["b.jpg"])

        self.icloud.during_upload = None
        self.server.handle_command({"cmd": "hello", "id": 2, "icloud_writes": True})
        self.drain()
        self.assertEqual(self.states()[-1], ("b.jpg", "done", ""))

    def test_an_upload_that_ends_after_the_app_left_starts_no_sync(self):
        self.icloud.read_back_fails = True  # or it would ask for one
        self.icloud.during_upload = lambda _path: self.server.client_left(None)
        self.server._api = object()
        with patch.object(self.server, "_run_sync") as run_sync:
            self.server.db.enqueue_uploads([{"path": self.file("a.jpg")}])
            self.server._uploader.kick()
            self.drain()
            self.assertEqual(self.states()[-1][:2], ("a.jpg", "done"))
            if self.server._sync_thread is not None:
                self.server._sync_thread.join(timeout=5)
            run_sync.assert_not_called()

    def test_a_duplicate_dropped_on_an_album_adds_the_photo_icloud_has(self):
        self.album("TRIP")
        self.icloud.duplicates = {"dup"}
        self.upload(self.file("dup.jpg"), album_id="TRIP")
        self.assertEqual(self.states()[-1], ("dup.jpg", "duplicate", ""))
        self.assertEqual(self.icloud.relations, [("CPLContainerRelation", "A_dup-IN-TRIP", "PrimarySync")])
        self.assertEqual(self.members("TRIP"), [("icloud", "A_dup")])

    def test_an_album_that_cant_take_photos_refuses_the_whole_batch(self):
        self.album("FOLDER", kind="folder")
        self.album("SHARED", zone="", source="icloud-shared")
        self.album("GONE")
        with self.server.db._write() as cur:
            cur.execute("UPDATE albums SET is_deleted = 1 WHERE album_id = 'GONE'")
        for album_id in ("FOLDER", "SHARED", "GONE", "NOPE"):
            with self.subTest(album_id=album_id):
                self.assertEqual(self.upload(self.file("a.jpg"), album_id=album_id)["code"], "album_unavailable")
        self.assertEqual(self.upload(self.file("a.jpg"), album_id=3)["code"], "invalid_request")
        self.assertEqual(self.server.db.pending_uploads(), [])
        self.assertEqual(self.icloud.calls, [])

    def create_album(self, title):
        self.server.handle_command({"cmd": "album_create", "id": 9, "title": title})
        deadline = time.monotonic() + 5
        while not self.events("album_created") and time.monotonic() < deadline:
            time.sleep(0.01)
        (reply,) = self.events("album_created")
        self.out.seek(0)
        self.out.truncate()
        return reply

    def test_a_new_album_is_created_in_icloud_and_takes_the_files_at_once(self):
        reply = self.create_album("Trip to the coast")
        self.assertEqual(reply, {"event": "album_created", "id": 9, "title": "Trip to the coast",
                                 "ok": True, "album_id": "ALBUM1"})
        self.assertEqual(self.icloud.created_albums, ["Trip to the coast"])
        with self.server.db._lock:
            row = self.server.db._conn.execute(
                "SELECT source_id, zone_name, kind, title, is_deleted FROM albums WHERE album_id = 'ALBUM1'").fetchone()
            relations_cursor = self.server.db._conn.execute("SELECT COUNT(*) FROM sync_zones").fetchone()[0]
        self.assertEqual(tuple(row), ("icloud", "PrimarySync", "album", "Trip to the coast", 0))
        self.upload(self.file("a.jpg"), album_id="ALBUM1")
        self.assertEqual(self.states()[-1], ("a.jpg", "done", ""))
        self.assertEqual(self.members("ALBUM1"), [("icloud", "A_a")])
        # Nothing a sync had fetched is fetched again for it.
        with self.server.db._lock:
            self.assertEqual(self.server.db._conn.execute("SELECT COUNT(*) FROM sync_zones").fetchone()[0],
                             relations_cursor)

    def test_an_album_that_cant_be_created_says_so_and_leaves_nothing(self):
        for title in ("", "   ", "a\nb", "x" * 4097, 7, None):
            with self.subTest(title=title):
                self.assertEqual(self.create_album(title)["code"], "invalid_request")
        self.icloud.create_failures = [PhotosApiError("CloudKit rejected 1 record(s) -- ALBUM1: BAD_REQUEST")]
        reply = self.create_album("Trip")
        self.assertEqual((reply["ok"], reply["code"]), (False, "album_create_failed"))
        with self.server.db._lock:
            self.assertEqual(self.server.db._conn.execute("SELECT COUNT(*) FROM albums").fetchone()[0], 0)
        self.assertEqual(self.icloud.created_albums, [])

        self.server.handle_command({"cmd": "hello", "id": 2, "icloud_writes": False})
        self.drain()
        self.assertEqual(self.create_album("Trip")["code"], "writes_unavailable")
        self.assertEqual(self.icloud.created_albums, [])

    def test_a_photo_that_cant_join_its_album_is_still_uploaded(self):
        self.album("TRIP")
        self.icloud.modify_failures = [PhotosApiError("rejected")]
        self.upload(self.file("a.jpg"), album_id="TRIP")
        self.assertEqual(self.states()[-1], ("a.jpg", "done", "album_failed"))
        self.assertIn("A_a", self.catalog_ids())
        self.assertEqual(self.members("TRIP"), [])

    def close_app(self):
        """It closed, and its uploads go on (#620)."""
        self.server._app_here, self.server._app_work_goes_on = False, True

    def test_a_photo_that_cant_join_its_album_after_the_app_closed_is_kept_to_retry(self):
        self.album("TRIP")
        path = self.file("a.jpg")
        self.close_app()
        self.icloud.modify_failures = [PhotosApiError("rejected")]
        self.server.db.enqueue_uploads([{"path": path}], album_id="TRIP")
        self.server._uploader.kick()
        self.drain()
        self.assertIn("A_a", self.catalog_ids())
        (row,) = self.server.db.pending_uploads()
        self.assertEqual((row["state"], row["error_code"]), ("failed", "album_failed"))

        self.icloud.duplicates.add("a")  # iCloud has it by now
        self.server.handle_command({"cmd": "hello", "id": 2, "icloud_writes": True})
        self.assertEqual(self.states()[-1], ("a.jpg", "failed", "album_failed"))
        self.server.handle_command({"cmd": "upload_retry", "upload_ids": [row["upload_id"]]})
        self.drain()
        self.assertEqual(self.states()[-1], ("a.jpg", "duplicate", ""))
        self.assertEqual(self.members("TRIP"), [("icloud", "A_a")])
        self.assertEqual(self.server.db.pending_uploads(), [])

    def test_a_session_refused_at_the_album_sends_no_further_file(self):
        self.album("TRIP")
        first, second = self.file("a.jpg"), self.file("b.jpg")
        self.close_app()
        self.icloud.modify_failures = [PhotosAuthError("401")]
        self.server.db.enqueue_uploads([{"path": first}, {"path": second}], album_id="TRIP")
        self.server._uploader.kick()
        self.drain()
        self.assertEqual(self.events("auth_state")[-1]["state"], "session_expired")
        self.assertEqual([(Path(row["path"]).name, row["state"], row["error_code"])
                          for row in self.server.db.pending_uploads()],
                         [("a.jpg", "failed", "album_failed"), ("b.jpg", "queued", "")])
        self.assertIn("A_a", self.catalog_ids())
        self.assertNotIn("A_b", self.catalog_ids())
        self.assertFalse(self.server.works_alone())

    def test_a_session_refused_at_the_read_back_sends_no_further_file(self):
        first, second = self.file("a.jpg"), self.file("b.jpg")
        self.close_app()
        self.icloud.read_back_fails = PhotosAuthError("401")
        self.server.db.enqueue_uploads([{"path": first}, {"path": second}])
        self.server._uploader.kick()
        self.drain()
        self.assertEqual(self.events("auth_state")[-1]["state"], "session_expired")
        self.assertEqual([call[0] for call in self.icloud.calls], [first])  # the first is in iCloud, and done
        self.assertEqual([(Path(row["path"]).name, row["state"]) for row in self.server.db.pending_uploads()],
                         [("b.jpg", "queued")])
        self.assertFalse(self.server.works_alone())

    def test_a_pasted_image_uploaded_after_the_app_closed_is_removed(self):
        pasted = self.root / "pasted"
        (pasted / "sub").mkdir(parents=True)
        mine, below, link = pasted / "a.png", pasted / "sub" / "b.png", pasted / "c.png"
        other = Path(self.file("d.png"))
        for path in (mine, below):
            path.write_bytes(b"png")
        link.symlink_to(other)
        self.upload(str(mine))
        self.assertTrue(mine.exists())  # the app's to remove while it is there
        self.close_app()
        self.server.db.enqueue_uploads([{"path": str(p)} for p in (mine, below, link, other)])
        self.server._uploader.kick()
        self.drain()
        self.assertEqual(self.server.db.pending_uploads(), [])
        self.assertEqual([p.exists() for p in (mine, below, link, other)], [False, True, True, True])

    def test_a_file_gone_before_its_turn_fails_without_calling_icloud(self):
        path = self.file("a.jpg")
        self.server._auth_ready.clear()  # hold the queue
        self.server._auth_ready.set()
        self.server.db.enqueue_uploads([{"path": path}])
        Path(path).unlink()
        self.server._uploader.kick()
        self.drain()
        self.assertEqual(self.states()[-1], ("a.jpg", "failed", "file_missing"))
        self.assertEqual(self.icloud.calls, [])

    def test_replacing_the_library_forgets_uploads_meant_for_the_old_account(self):
        self.server.db.enqueue_uploads([{"path": self.file("a.jpg")}])
        self.server.db.clear_icloud_library()
        self.assertEqual(self.server.db.pending_uploads(), [])
        self.assertEqual(self.placeholders(), [])

    def test_capabilities_offer_upload_only_with_writes_and_a_session(self):
        self.assertTrue(self.events("capabilities")[-1]["canUpload"])
        self.server._auth_ready.clear()
        self.assertFalse(self.server.capabilities()["canUpload"])

    # --- Yielding to downloads the user waits for (#243) ----------------------------------

    def hold_downloads(self):
        """Downloads hang until the returned event is set; `running` lists those started."""
        gate = threading.Event()
        running = []

        def held(asset_id, *args, **kwargs):
            running.append(asset_id)
            gate.wait(timeout=30)
            return 0  # no data: the fetch ends with asset_failed, like any finished download
        self.server._download_to_path_with_retry = held
        self.addCleanup(gate.set)
        return gate, running

    def fetch(self, ids, *, tier="thumb", priority="high"):
        self.server.handle_command({"cmd": "fetch_assets", "tier": tier, "asset_ids": ids, "priority": priority})

    def wait_until(self, predicate, what):
        deadline = time.monotonic() + 10  # a guard against a hang, not a timing assertion
        while not predicate():
            if time.monotonic() > deadline:
                self.fail(f"timed out waiting for {what}")
            time.sleep(0.01)

    def uploader_yields(self):
        """Set once the worker waits for downloads: from then on it moves only when they change."""
        waiting = threading.Event()
        real = self.server._downloader.wait_for_onscreen_fetches

        def wait():
            waiting.set()
            real()
        self.server._downloader.wait_for_onscreen_fetches = wait
        return waiting

    def send_upload(self, *paths):
        self.server.handle_command({"cmd": "upload", "id": 7, "files": [{"path": p} for p in paths]})
        return [u["upload_id"] for u in self.events("upload_queued")[-1]["uploads"]]

    def test_the_next_file_waits_while_photos_on_screen_download(self):
        gate, running = self.hold_downloads()
        waiting = self.uploader_yields()
        # Visible thumbnails (more than the workers take at once, so some wait in the queue)
        # and the photo open in the viewer.
        self.fetch([f"V{i}" for i in range(8)])
        self.fetch(["OPEN"], tier="display")
        self.wait_until(lambda: len(running) == 7, "the downloads to start")
        started_with_downloads = []
        self.icloud.during_upload = lambda path: started_with_downloads.append(self.server._downloader.onscreen_fetches_pending())
        path = self.file("a.jpg")
        self.send_upload(path)
        self.assertTrue(waiting.wait(timeout=10))
        self.assertEqual(self.icloud.calls, [])
        self.assertEqual([s for s in self.states() if s[1] == "uploading"], [])
        # Pause Sync and resuming (window focus, R) still answer while the file waits.
        self.server.handle_command({"cmd": "sync_stop"})
        self.server.handle_command({"cmd": "sync_start"})
        self.assertEqual(self.icloud.calls, [])

        gate.set()  # the on-screen photos arrive; nothing else has to wake the queue
        self.drain()
        self.assertEqual(self.icloud.calls, [(path, "PrimarySync")])
        self.assertEqual(started_with_downloads, [False])
        self.assertEqual(self.states()[-1], ("a.jpg", "done", ""))

    def test_background_downloads_dont_hold_uploads(self):
        _gate, running = self.hold_downloads()
        self.fetch(["B1", "B2"], priority="normal")
        self.fetch(["P1"], tier="preview_source", priority="normal")
        self.wait_until(lambda: len(running) == 3, "the downloads to start")
        path = self.file("a.jpg")
        self.upload(path)
        self.assertEqual(self.icloud.calls, [(path, "PrimarySync")])
        self.assertEqual(self.server._downloader.fetches_pending(), 3)  # still downloading

    def test_viewer_read_ahead_doesnt_hold_uploads(self):
        _gate, running = self.hold_downloads()
        # The viewer's neighbours (F1.2): display images asked for at normal priority.
        self.fetch(["N1"], tier="display", priority="normal")
        self.wait_until(lambda: running == ["N1"], "the read-ahead to start")
        self.assertFalse(self.server._downloader.onscreen_fetches_pending())
        path = self.file("a.jpg")
        self.upload(path)
        self.assertEqual(self.icloud.calls, [(path, "PrimarySync")])

    def test_viewer_read_ahead_leaves_a_worker_for_the_photo_on_screen(self):
        _gate, running = self.hold_downloads()
        self.fetch(["N1", "N2", "N3", "N4"], tier="display", priority="normal")
        self.wait_until(lambda: running == ["N1"], "the read-ahead to start")
        # The user steps somewhere else: that photo starts at once, beside the one neighbour.
        self.fetch(["OPEN"], tier="display")
        self.wait_until(lambda: "OPEN" in running, "the photo on screen to start")
        self.assertEqual(running, ["N1", "OPEN"])

    def test_cli_exports_wait_behind_the_viewer(self):
        gate, running = self.hold_downloads()
        exports = [f"E{i}" for i in range(8)]
        self.fetch(exports, tier="original", priority="export")
        self.wait_until(lambda: len(running) == 1, "the first export to start")
        self.assertFalse(self.server._downloader.onscreen_fetches_pending())  # nor do they hold uploads
        # A photo opened meanwhile starts at once, and its neighbour comes before the other exports.
        self.fetch(["N1"], tier="display", priority="normal")
        self.fetch(["OPEN"], tier="display")
        self.wait_until(lambda: "OPEN" in running, "the photo on screen to start")
        self.assertEqual(len(running), 2)
        gate.set()
        self.wait_until(lambda: len(running) == 10, "the rest to download")
        self.assertEqual(running[2], "N1")
        self.assertEqual(sorted(running[:1] + running[3:]), exports)

    def test_cli_exports_of_display_images_are_not_dropped_like_guesses(self):
        gate, running = self.hold_downloads()
        self.fetch(["A", "B", "C", "D"], tier="display", priority="export")
        self.wait_until(lambda: len(running) == 1, "the first export to start")
        self.fetch(["N1", "N2"], tier="display", priority="normal")  # nor do they use up the guesses
        self.fetch(["E"], tier="display", priority="export")  # asked for while two guesses wait
        gate.set()
        self.wait_until(lambda: len(running) == 7, "all to download")
        self.assertEqual(sorted(running), ["A", "B", "C", "D", "E", "N1", "N2"])

    def test_cli_exports_a_download_the_viewer_just_cancelled(self):
        gate, running = self.hold_downloads()
        self.fetch(["X"], tier="original")
        self.wait_until(lambda: running == ["X"], "the download to start")
        self.server.handle_command({"cmd": "cancel_fetches", "tier": "original", "asset_ids": ["X"]})
        self.fetch(["X"], tier="original", priority="export")
        gate.set()
        self.wait_until(lambda: running == ["X", "X"], "it to download again")

    def test_cli_export_thumbnails_wait_only_for_those_on_screen(self):
        gate, running = self.hold_downloads()
        self.fetch([f"B{i}" for i in range(6)])
        self.wait_until(lambda: len(running) == 6, "the downloads to start")
        self.fetch(["P1", "P2"], tier="thumb", priority="normal")
        self.fetch(["E1"], tier="thumb", priority="export")
        self.fetch(["V1"], tier="thumb")
        with self.server._downloader._cond:
            order = [entry[3] for entry in sorted(self.server._downloader._dl_heap)]
        self.assertEqual(order[:2], ["V1", "E1"])

    def test_stepping_onto_a_neighbour_being_read_ahead_holds_uploads(self):
        _gate, running = self.hold_downloads()
        self.fetch(["N1"], tier="display", priority="normal")
        self.wait_until(lambda: running == ["N1"], "the read-ahead to start")
        self.fetch(["N1"], tier="display")  # now on screen
        self.assertTrue(self.server._downloader.onscreen_fetches_pending())
        self.assertEqual(running, ["N1"])  # the download already running carries on

    def test_reading_ahead_the_photo_just_left_lets_its_worker_go(self):
        _gate, running = self.hold_downloads()
        self.fetch(["X"], tier="display")  # on screen
        self.wait_until(lambda: running == ["X"], "the download to start")
        # The user steps on, and X is now the previous photo. Its cancelled download is
        # abandoned, not kept for the read-ahead, so it frees its worker.
        self.server.handle_command({"cmd": "cancel_fetches", "tier": "display", "asset_ids": ["X"]})
        self.fetch(["X"], tier="display", priority="normal")
        self.assertTrue(self.server._downloader._fetch_state[("X", "display")].cancelled)

    def test_stepping_back_onto_the_photo_just_left_keeps_it_first(self):
        _gate, running = self.hold_downloads()
        self.fetch(["X"], tier="display")
        self.wait_until(lambda: running == ["X"], "the download to start")
        self.server.handle_command({"cmd": "cancel_fetches", "tier": "display", "asset_ids": ["X"]})
        self.fetch(["X"], tier="display", priority="normal")  # read ahead: left to be abandoned
        self.fetch(["X"], tier="display")  # and back on screen before that run ends
        self.assertTrue(self.server._downloader.onscreen_fetches_pending())
        self.assertEqual(self.server._downloader._fetch_state[("X", "display")].requeue_prio, PRIO_VIEWER_OR_EXPORT)

    def test_stepping_onto_a_neighbour_queued_again_keeps_it_first(self):
        _gate, running = self.hold_downloads()
        self.fetch(["X"], tier="display", priority="normal")  # read ahead
        self.wait_until(lambda: running == ["X"], "the download to start")
        # iCloud refused the session mid-download: X is queued again once it ends.
        st = self.server._downloader._fetch_state[("X", "display")]
        self.assertTrue(self.server._downloader.requeue_fetch(("X", "display"), st.gen))
        self.assertEqual(st.requeue_prio, PRIO_BACKGROUND)
        self.fetch(["X"], tier="display")  # the user steps onto it before that run ends
        self.assertTrue(self.server._downloader.onscreen_fetches_pending())
        self.assertEqual(st.requeue_prio, PRIO_VIEWER_OR_EXPORT)

    def test_read_ahead_never_has_more_than_two_downloads_waiting(self):
        gate, running = self.hold_downloads()

        def display_fetches():
            return sorted(aid for aid, tier in self.server._downloader._fetch_state if tier == "display")

        # Stepping quickly past photos that aren't on disk: guesses don't pile up.
        self.fetch(["A", "B"], tier="display", priority="normal")
        self.fetch(["C", "D"], tier="display", priority="normal")
        self.assertEqual(display_fetches(), ["A", "B"])
        # The photo on screen is never held back.
        self.fetch(["E"], tier="display")
        self.wait_until(lambda: "E" in running, "the photo on screen to download")
        # Once the guesses are done, the next one goes.
        gate.set()
        self.wait_until(lambda: not display_fetches(), "the downloads to end")
        self.fetch(["C"], tier="display", priority="normal")
        self.wait_until(lambda: "C" in running, "the next read-ahead to download")

    def test_cancelled_on_screen_downloads_let_the_upload_go(self):
        _gate, running = self.hold_downloads()
        # Background thumbnails take every thumbnail worker, so the visible one stays queued.
        self.fetch([f"B{i}" for i in range(6)], priority="normal")
        self.wait_until(lambda: len(running) == 6, "the downloads to start")
        self.fetch(["V"])
        waiting = self.uploader_yields()
        path = self.file("a.jpg")
        self.send_upload(path)
        self.assertTrue(waiting.wait(timeout=10))
        self.assertEqual(self.icloud.calls, [])
        # The user scrolled away: the cancel itself wakes the queue.
        self.server.handle_command({"cmd": "cancel_fetches", "tier": "thumb", "asset_ids": ["V"]})
        self.drain()
        self.assertEqual(self.icloud.calls, [(path, "PrimarySync")])
        self.assertEqual(self.server._downloader.fetches_pending(), 6)  # without waiting for the background ones

    def test_discard_and_sign_out_work_while_the_upload_waits(self):
        _gate, running = self.hold_downloads()
        self.fetch(["V"])
        self.wait_until(lambda: len(running) == 1, "the download to start")
        waiting = self.uploader_yields()
        discard, keep = self.file("a.jpg"), self.file("b.jpg")
        ids = self.send_upload(discard, keep)
        self.assertTrue(waiting.wait(timeout=10))
        # Neither file is uploading yet, so Discard takes the one asked for at once.
        self.server.handle_command({"cmd": "upload_discard", "upload_ids": [ids[0]]})
        self.assertEqual(self.states()[-1], ("a.jpg", "discarded", ""))

        # Signing out ends the wait (the download is still running) without uploading.
        thread = self.server._uploader._thread
        self.server._retire()
        thread.join(timeout=10)
        self.assertFalse(thread.is_alive())
        self.assertEqual(self.icloud.calls, [])

        # The file still waiting survives, and goes once nothing on screen is downloading.
        self.server.shutdown()
        self.server = self.start_server()
        self.assertEqual(self.icloud.calls, [(keep, "PrimarySync")])


class FakeUploadHosts:
    """Apple's upload hosts at the HTTP level, under pyicloud's real upload client."""

    def __init__(self, *, duplicate=False):
        self.duplicate = duplicate
        self.sent = []  # bytes that reached the content host
        self.registered = []  # putAsset bodies

    def post(self, url, json=None, data=None, timeout=None, **_):
        if "createUploadUrl" in url:
            (client_uuid,) = json["assets"]
            return _Response({"uploadUrls": {client_uuid: "https://content.example/slot"}})
        if url.startswith("https://content.example/"):
            self.sent.append(data.read())
            return _Response({"singleFile": {"fileChecksum": "c", "size": len(self.sent[-1]), "receipt": "r"}})
        if "putAsset" in url:
            self.registered.append(json)
            status = {"status": 409, "errorMessage": "duplicate"} if self.duplicate else {"status": 200}
            return _Response([{"cplAsset": "A_real", "cplMaster": "M_real", "response": status}])
        raise AssertionError(f"unexpected request to {url}")


class _Response:
    def __init__(self, body, status=200):
        self.status_code = status
        self._body = body
        self.text = json.dumps(body)

    def json(self):
        return self._body


class PyiCloudUploadContractTests(unittest.TestCase):
    """The uploader calls pyicloud internals; pin them so a pyicloud update can't silently break it."""

    def test_upload_and_read_back_signatures(self):
        params = inspect.signature(PhotosCloudKitClient.upload_file).parameters
        self.assertIn("zone_name", params)
        self.assertTrue(callable(getattr(PhotoLibrary, "_hydrate_uploaded_asset", None)))
        result = PhotosPutAssetResult(cplAsset="A", cplMaster="M")
        self.assertFalse(result.is_duplicate)

    def test_the_queue_uploads_through_pyiclouds_real_client(self):
        for duplicate in (False, True):
            with self.subTest(duplicate=duplicate), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                hosts = FakeUploadHosts(duplicate=duplicate)
                library = FakeUploads()
                library._client = PhotosCloudKitClient(base_url="https://ck.example", session=hosts,
                                                       base_params={}, photos_upload_url="https://upload.example")
                out = io.StringIO()
                server = SyncServer(db_path=root / "catalog.db", cache_dir=root / "cache",
                                    session_dir=root / "session", out_stream=out, err_stream=io.StringIO())
                try:
                    server.db.claim_library("", "synthetic")
                    server._libraries = {"primary": library}
                    server._auth_ready.set()
                    server.handle_command({"cmd": "hello", "id": 1, "icloud_writes": True})
                    photo = root / "DSC04812.JPG"
                    photo.write_bytes(b"synthetic jpeg bytes")
                    server.handle_command({"cmd": "upload", "id": 2, "files": [{"path": str(photo)}]})
                    thread = server._uploader._thread
                    if thread is not None:
                        thread.join(timeout=5)
                    states = [e for e in _parse_events(out) if e.get("event") == "upload_state"]
                    self.assertEqual(states[-1]["state"], "duplicate" if duplicate else "done")
                    self.assertEqual(states[-1]["asset_id"], "A_real")
                    self.assertEqual(hosts.sent, [b"synthetic jpeg bytes"])
                    (body,) = hosts.registered
                    self.assertEqual(body["zoneName"], "PrimarySync")
                    self.assertEqual([f["fileName"] for f in body["files"]], ["DSC04812.JPG"])
                finally:
                    server.shutdown()


if __name__ == "__main__":
    unittest.main()
