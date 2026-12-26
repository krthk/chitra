"""Files dropped on a Shared Album (#670, Q73): they upload to the Personal library first, and each
photo is posted to the album once iCloud holds it, through the same posts as `shared_album_add`. The
real upload queue and posting code run against fake hosts; only pyicloud's upload call is stood in for."""

import datetime as dt
import threading
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from typing import Any
from unittest.mock import patch

from pyicloud.services.photos.exceptions import PhotosApiError

from test_server import _FakeAsset
from test_shared_album_add import JPEG, SharedAlbumRig


class Uploads:
    """The Personal library's upload: the hosts have each file's photo once it is uploaded."""

    def __init__(self, rig: SharedAlbumRig) -> None:
        self.rig = rig
        self.zone_id = {"zoneName": "PrimarySync"}
        self._client = self
        self.calls: list[str] = []
        self.failures: list[Exception] = []
        self.duplicates: set[str] = set()  # file stems iCloud already holds
        self.read_back_fails = False

    def upload_file(self, path: str, *, zone_name: str, import_group: Any = None) -> Any:
        name = Path(path).name
        self.calls.append(name)
        if self.failures:
            raise self.failures.pop(0)
        asset_id = f"A_{Path(path).stem}"
        self.rig.photo(asset_id, name, catalog=False, cached=False)
        return SimpleNamespace(cplAsset=asset_id, cplMaster=f"M_{asset_id}", filename=name,
                               is_duplicate=Path(path).stem in self.duplicates)

    def _hydrate_uploaded_asset(self, result: Any) -> Any:
        if self.read_back_fails:
            raise PhotosApiError("not indexed yet")
        return _FakeAsset(result.cplAsset, result.filename, dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc))


class UploadPostTests(SharedAlbumRig):
    def setUp(self) -> None:
        super().setUp()
        self.uploads = Uploads(self)
        self.files = self.root / "files"
        self.files.mkdir()
        self.stand_in()

    def stand_in(self) -> None:
        """The upload call, and no sync after an upload the read-back missed, for the server now running."""
        for patcher in (patch.object(self.srv._uploader, "_personal_library", return_value=self.uploads),
                        patch.object(self.srv, "_sync_after_upload")):
            patcher.start()
            self.addCleanup(patcher.stop)

    def restart(self) -> None:
        self.srv.shutdown()
        self.srv = self.start_server()
        self.stand_in()

    def send_upload(self, *names: str, hold: bool = False, **target: Any) -> None:
        paths = []
        for name in names:
            path = self.files / name
            path.write_bytes(JPEG + name.encode())
            paths.append(str(path))
        self.srv.handle_command({"cmd": "upload", "id": 9, "hold": hold, **(target or {"post_album_id": "MINE"}),
                                 "files": [{"path": p} for p in paths]})

    def upload(self, *names: str, hold: bool = False, **target: Any) -> dict[str, Any]:
        self.send_upload(*names, hold=hold, **target)
        self.settle()
        return self.events("upload_queued")[-1]

    def settle(self) -> None:
        """Wait for the uploads and the posts that follow them."""
        deadline = time.monotonic() + 20  # a guard against a hang, not a timing assertion
        while self.srv._uploader.busy() or any(
                t.name in ("chitra-post-waiting", "chitra-shared-album-add") for t in threading.enumerate()):
            self.assertLess(time.monotonic(), deadline, "the uploads or posts never ended")
            time.sleep(0.005)

    def again(self, read_since_ms: int = 0) -> None:
        """Another moment that posts what waits: the queue emptied, or a sync ended."""
        if read_since_ms:
            self.srv._start_post_waiting(read_since_ms=read_since_ms)
        else:
            self.srv._uploader.kick()  # as window focus does
        self.settle()

    def waiting(self) -> list[tuple]:
        return self.sql("SELECT album_id, asset_id FROM shared_posts_waiting ORDER BY rowid")

    def answers(self) -> list[dict[str, Any]]:
        return self.events("shared_album_added")

    # --- Uploaded, then posted -----------------------------------------------------------------

    def test_files_dropped_on_a_shared_album_are_uploaded_then_each_posted_once(self) -> None:
        reply = self.upload("IMG1.JPG", "IMG2.JPG")
        self.assertTrue(reply["ok"])
        self.assertEqual(self.uploads.calls, ["IMG1.JPG", "IMG2.JPG"])  # to the library first
        self.assertEqual(self.sent_names(), ["IMG1.jpg", "IMG2.jpg"])
        self.assertEqual({p["albumguid"] for p in self.hosts.posts()}, {"MINE"})
        self.assertEqual(self.answers(), [{"event": "shared_album_added", "id": None, "album_id": "MINE",
                                           "from_upload": True, "ok": True, "added": ["A_IMG1", "A_IMG2"],
                                           "failed": []}])
        self.assertEqual(self.events("shared_album_progress"), [
            {"event": "shared_album_progress", "id": None, "album_id": "MINE", "total": 2, "done": n,
             "from_upload": True} for n in range(3)])
        names = [e["event"] for e in self.events()]
        self.assertLess(max(i for i, n in enumerate(names) if n == "upload_state"), names.index("shared_album_progress"))
        self.assertEqual(self.sql("SELECT asset_id FROM album_assets WHERE source_id = 'icloud_shared'"),
                         [("S_IMG1.jpg",), ("S_IMG2.jpg",)])  # read back, as after the app's posts
        self.assertEqual((self.waiting(), self.sql("SELECT * FROM upload_queue")), ([], []))
        self.assertFalse(self.srv.report()["posting"])

        self.again()
        self.again(read_since_ms=int(time.time() * 1000) + 60_000)
        self.assertEqual(len(self.hosts.posts()), 2)  # never again
        self.assertNotIn("SECRET", self.err.getvalue())

    def test_a_file_icloud_already_holds_is_posted_too(self) -> None:
        self.uploads.duplicates = {"IMG1"}
        self.upload("IMG1.JPG")
        self.assertEqual([e["state"] for e in self.events("upload_state")][-1], "duplicate")
        self.assertEqual(self.sent_names(), ["IMG1.jpg"])

    def test_a_held_upload_keeps_its_album_and_an_undone_one_posts_nothing(self) -> None:
        reply = self.upload("IMG1.JPG", hold=True)
        self.assertEqual(self.sql("SELECT state, album_id, post_album_id FROM upload_queue"), [("held", None, "MINE")])
        self.srv.handle_command({"cmd": "upload_discard", "upload_ids": [reply["uploads"][0]["upload_id"]]})
        self.again()
        self.assertEqual((self.uploads.calls, self.hosts.posts(), self.waiting()), ([], [], []))

    def test_a_failed_upload_posts_nothing_until_it_is_retried(self) -> None:
        self.uploads.failures = [PhotosApiError("rejected")]
        reply = self.upload("IMG1.JPG")
        self.assertEqual([e["state"] for e in self.events("upload_state")][-1], "failed")
        self.assertEqual((self.hosts.posts(), self.waiting()), ([], []))
        self.srv.handle_command({"cmd": "upload_retry", "upload_ids": [reply["uploads"][0]["upload_id"]]})
        self.settle()
        self.assertEqual(self.sent_names(), ["IMG1.jpg"])

    def test_a_failed_upload_that_is_discarded_posts_nothing(self) -> None:
        self.uploads.failures = [PhotosApiError("rejected")]
        reply = self.upload("IMG1.JPG")
        self.srv.handle_command({"cmd": "upload_discard", "upload_ids": [reply["uploads"][0]["upload_id"]]})
        self.again()
        self.assertEqual((self.hosts.posts(), self.waiting(), self.sql("SELECT * FROM upload_queue")), ([], [], []))

    def test_a_bad_target_refuses_the_whole_command(self) -> None:
        for target, code in (({"post_album_id": "MINE", "album_id": "TRIP"}, "invalid_request"),
                             ({"post_album_id": ""}, "invalid_request"),
                             ({"post_album_id": 5}, "invalid_request"),
                             ({"post_album_id": "NOT_A_SHARED_ALBUM"}, "album_unavailable")):
            with self.subTest(target):
                self.forget()
                reply = self.upload("IMG1.JPG", **target)
                self.assertEqual((reply["ok"], reply["code"]), (False, code))
        self.srv.db.stop_posts("MINE")  # a listing said that it takes none any more
        self.forget()
        self.assertEqual(self.upload("IMG1.JPG")["code"], "album_unavailable")
        self.list_albums()
        with patch.object(self.srv, "_shared_stream_lib", None):  # an account without Shared Albums
            self.forget()
            self.assertEqual(self.upload("IMG1.JPG")["code"], "writes_unavailable")
        self.assertEqual((self.uploads.calls, self.sql("SELECT * FROM upload_queue")), ([], []))
        self.assertEqual(self.sql("SELECT COUNT(*) FROM assets WHERE source_id = 'upload'"), [(0,)])

    # --- Waiting, and never twice ------------------------------------------------------------------

    def test_a_post_that_waited_across_a_restart_is_sent_once(self) -> None:
        with patch.object(self.srv, "_start_post_waiting"):  # the sidecar ends before its pass
            self.upload("IMG1.JPG")
        self.assertEqual((self.waiting(), self.hosts.posts()), ([("MINE", "A_IMG1")], []))
        self.restart()
        self.again()
        self.again()
        self.assertEqual(self.sent_names(), ["IMG1.jpg"])
        self.assertEqual(self.waiting(), [])

    def test_a_photo_leaves_the_list_before_its_post_is_sent(self) -> None:
        """A crash while its post is out can't send it again."""
        seen: list[list[tuple]] = []
        self.hosts.on["webputasset"] = lambda body: seen.append(self.waiting())
        self.upload("IMG1.JPG", "IMG2.JPG")
        self.assertEqual(seen, [[("MINE", "A_IMG2")], []])

    def test_a_stop_after_a_post_was_sent_never_sends_it_again(self) -> None:
        def stop(_: Any) -> None:
            self.srv._stop_event.set()  # the sidecar ends while the post is processed
        self.hosts.on["webputasset"] = stop
        self.upload("IMG1.JPG", "IMG2.JPG")
        self.assertEqual(self.sent_names(), ["IMG1.jpg"])
        (answer,) = self.answers()
        self.assertEqual(self.codes(answer), {"A_IMG1": "not_confirmed"})  # IMG2 waits: it was never sent
        self.assertEqual(self.waiting(), [("MINE", "A_IMG2")])
        del self.hosts.on["webputasset"]
        self.restart()
        self.again()
        self.assertEqual(self.sent_names(), ["IMG1.jpg", "IMG2.jpg"])

    def test_a_photo_taken_for_a_post_that_never_left_waits_again(self) -> None:
        take = self.srv.db.take_waiting_posts

        def leaving(album_id: str, ids: Any) -> dict[str, int]:
            got = take(album_id, ids)
            self.srv._app_here = False  # the app leaves, with nothing to go on, before the post is asked for
            return got
        with patch.object(self.srv.db, "take_waiting_posts", side_effect=leaving):
            self.upload("IMG1.JPG", "IMG2.JPG")
        self.assertEqual(self.hosts.endpoints("webgetuploadurl", "webputasset"), [])
        self.assertEqual(self.waiting(), [("MINE", "A_IMG1"), ("MINE", "A_IMG2")])
        self.assertEqual(self.answers()[0]["failed"], [])  # nothing to tell: they are posted later
        self.srv._app_here = True
        self.again()
        self.assertEqual(self.sent_names(), ["IMG1.jpg", "IMG2.jpg"])

    def test_a_photo_not_sent_waits_and_is_posted_later(self) -> None:
        self.hosts.on["webputasset"] = self.nth(1, (503, {}))  # busy: may be in the album
        self.upload("IMG1.JPG", "IMG2.JPG")
        (answer,) = self.answers()
        self.assertEqual((answer["added"], self.codes(answer)), ([], {"A_IMG1": "not_confirmed"}))
        self.assertEqual(self.waiting(), [("MINE", "A_IMG2")])
        self.forget()
        self.again()
        self.assertEqual(self.sent_names(), ["IMG2.jpg"])
        self.assertEqual(self.answers()[0]["added"], ["A_IMG2"])

    def test_an_album_that_takes_no_posts_any_more_drops_every_photo_waiting_for_it(self) -> None:
        for name, change in (("refused", lambda: self.hosts.on.update(webputasset=self.nth(1, (403, {})))),
                             ("closed", lambda: self.hosts.stream("MINE", "subscribed", "0"))):
            with self.subTest(name):
                self.doCleanups()
                self.setUp()
                change()
                self.upload("IMG1.JPG", "IMG2.JPG")
                (answer,) = self.answers()
                self.assertEqual((answer["code"], self.codes(answer)),
                                 ("album_unavailable", {"A_IMG1": "not_sent", "A_IMG2": "not_sent"}))
                self.assertEqual(self.waiting(), [])
                self.assertEqual(self.sql("SELECT can_post FROM albums"), [(0,)])
                self.assertEqual(len(self.hosts.posts()), int(name == "refused"))

    def test_a_photo_the_catalog_lacks_waits_until_a_sync_that_read_everything_since(self) -> None:
        self.uploads.read_back_fails = True
        before = int(time.time() * 1000)
        self.upload("IMG1.JPG", "IMG2.JPG")
        self.assertEqual(self.hosts.posts(), [])
        self.assertEqual(self.waiting(), [("MINE", "A_IMG1"), ("MINE", "A_IMG2")])
        self.assertEqual(self.answers()[0]["failed"], [])  # nobody hears of it yet
        self.again(read_since_ms=before)  # a sync that began before the uploads
        self.assertEqual(len(self.waiting()), 2)
        self.photo("A_IMG2", "IMG2.JPG", cached=False)  # the sync brought one
        self.forget()
        self.again(read_since_ms=int(time.time() * 1000) + 1)
        self.assertEqual(self.sent_names(), ["IMG2.jpg"])
        (answer,) = self.answers()
        self.assertEqual((answer["added"], self.codes(answer)), (["A_IMG2"], {"A_IMG1": "not_addable"}))
        self.assertEqual(self.waiting(), [])

    def test_a_hidden_photo_is_never_posted(self) -> None:
        with patch.object(self.srv, "_start_post_waiting"):
            self.upload("IMG1.JPG")
        with self.srv.db._write() as cur:
            cur.execute("UPDATE assets SET is_hidden = 1 WHERE asset_id = 'A_IMG1'")
        self.again()
        self.assertEqual((self.hosts.posts(), self.waiting()), ([], []))
        self.assertEqual(self.codes(self.answers()[0]), {"A_IMG1": "not_addable"})

    # --- Beside the app's own posts -----------------------------------------------------------------

    def test_the_pass_and_the_apps_posts_take_turns(self) -> None:
        self.photo("P1")
        asked, go_on = threading.Event(), threading.Event()
        self.hosts.on["webputasset"] = lambda _: asked.set() or (go_on.wait(20) and None)
        self.send_upload("IMG1.JPG")
        self.assertTrue(asked.wait(20))
        self.send("P1", request_id=8)  # while the pass posts
        (busy,) = self.answers()
        self.assertEqual((busy["id"], busy["code"]), (8, "write_busy"))
        go_on.set()
        self.settle()
        self.assertEqual(self.sent_names(), ["IMG1.jpg"])

        self.forget()
        asked.clear()
        go_on.clear()
        self.send("P1")  # and the other way round: the upload's post waits for the app's run
        self.assertTrue(asked.wait(20))
        self.send_upload("IMG2.JPG")
        deadline = time.monotonic() + 20
        while self.srv._uploader.busy():
            self.assertLess(time.monotonic(), deadline)
            time.sleep(0.005)
        self.assertEqual(self.waiting(), [("MINE", "A_IMG2")])
        go_on.set()
        self.settle()
        self.assertEqual(self.sent_names(), ["P1.jpg", "IMG2.jpg"])
        self.assertEqual([(a["id"], a.get("from_upload")) for a in self.answers()], [(7, None), (None, True)])

    def test_a_stop_of_the_apps_run_leaves_the_pass_alone(self) -> None:
        seen: list[None] = []
        self.hosts.on["webputasset"] = lambda _: seen.append(self.cancel(None))
        self.upload("IMG1.JPG", "IMG2.JPG")
        self.assertEqual(self.sent_names(), ["IMG1.jpg", "IMG2.jpg"])

    def test_removing_the_library_forgets_the_posts_that_wait(self) -> None:
        with patch.object(self.srv, "_start_post_waiting"):
            self.upload("IMG1.JPG")
        self.assertEqual(len(self.waiting()), 1)
        self.srv.db.clear_icloud_library()
        self.assertEqual(self.waiting(), [])

    def test_once_the_app_has_left_posts_go_only_if_its_work_goes_on(self) -> None:
        with patch.object(self.srv, "_start_post_waiting"):
            self.upload("IMG1.JPG")
        self.srv._app_here = False  # gone, with nothing to go on without it
        self.srv._start_post_waiting()
        self.settle()
        self.assertEqual((self.hosts.posts(), self.waiting()), ([], [("MINE", "A_IMG1")]))
        self.srv._app_work_goes_on = True
        self.srv._start_post_waiting()
        self.settle()
        self.assertEqual(self.sent_names(), ["IMG1.jpg"])


if __name__ == "__main__":
    unittest.main()
