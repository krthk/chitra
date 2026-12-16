"""Upload queue (F3.7, #236): production code against a mocked iCloud upload boundary."""

import datetime as dt
import inspect
import io
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest

import requests
from pyicloud.services.photos.client import PhotosCloudKitClient
from pyicloud.services.photos.exceptions import PhotosApiError, PhotosAuthError
from pyicloud.services.photos.models import PhotosPutAssetResult
from pyicloud.services.photos.service import PhotoLibrary

from chitra_sync.server import SyncServer
from test_server import _FakeAsset, _parse_events


class FakeUploads:
    """Stands in for pyicloud's PhotosClient.upload_file and the library's read-back."""

    def __init__(self):
        self.calls = []
        self.failures = []  # raised by the next uploads, in order
        self.duplicates = set()  # file stems iCloud already holds
        self.zone_id = {"zoneName": "PrimarySync", "ownerRecordName": "owner"}
        self._client = self

    def upload_file(self, path, *, zone_name, import_group=None):
        self.calls.append((path, zone_name))
        if self.failures:
            raise self.failures.pop(0)
        stem = Path(path).stem
        return SimpleNamespace(cplAsset=f"A_{stem}", cplMaster=f"M_{stem}", is_duplicate=stem in self.duplicates,
                               filename=Path(path).name)

    def _hydrate_uploaded_asset(self, result):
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

    def upload(self, *paths, hold=False, **meta):
        self.server.handle_command({"cmd": "upload", "id": 7, "hold": hold,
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
        # The bytes just uploaded become the cached original (the video's playback copy),
        # so nothing downloads again.
        with self.server.db._lock:
            cached = {(r[0], r[1]) for r in self.server.db._conn.execute("SELECT tier, rel_path FROM cache_entries")}
        self.assertEqual({tier for tier, _ in cached}, {"original", "video"})
        jpeg = next(rel for tier, rel in cached if rel.endswith(".jpg"))
        self.assertEqual((self.root / "cache" / jpeg).read_bytes(), b"jpeg bytes")
        self.assertEqual(Path(paths[0]).read_bytes(), b"jpeg bytes")  # the user's file is untouched

    def test_nothing_is_queued_without_the_capability_or_for_bad_paths(self):
        good = self.file("a.jpg")
        for files in ([], [{"path": "relative.jpg"}], [{"path": str(self.files / "missing.jpg")}],
                      [{"path": self.file("notes.txt")}], [{"path": good}, {"path": str(self.files)}],
                      [{"path": good, "capture_ms": "2025"}], [good], "a.jpg"):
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


class PyiCloudUploadContractTests(unittest.TestCase):
    """The uploader calls pyicloud internals; pin them so a pyicloud update can't silently break it."""

    def test_upload_and_read_back_signatures(self):
        params = inspect.signature(PhotosCloudKitClient.upload_file).parameters
        self.assertIn("zone_name", params)
        self.assertTrue(callable(getattr(PhotoLibrary, "_hydrate_uploaded_asset", None)))
        result = PhotosPutAssetResult(cplAsset="A", cplMaster="M")
        self.assertFalse(result.is_duplicate)


if __name__ == "__main__":
    unittest.main()
