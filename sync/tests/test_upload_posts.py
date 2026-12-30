"""Files dropped on a Shared Album (#670, Q74): they upload to the Personal library first, and each
photo is posted to the album once iCloud holds it, through the same posts as `shared_album_add`. The
real upload queue and posting code run against fake hosts; only pyicloud's upload call is stood in for."""

import datetime as dt
import sqlite3
import threading
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from typing import Any
from unittest.mock import patch

import requests
from pyicloud.services.photos.exceptions import PhotosApiError

from chitra_sync import server as server_mod
from chitra_sync import writing as writing_mod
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
        self.copies: dict[str, str] = {}  # file stem: the stem of the file it is a copy of
        self.before: dict[str, Any] = {}  # file name: called before its upload
        self.read_back_fails = False
        self.unnamed = False  # iCloud's answer names no photo

    def upload_file(self, path: str, *, zone_name: str, import_group: Any = None) -> Any:
        name = Path(path).name
        self.calls.append(name)
        if name in self.before:
            self.before[name]()
        if self.failures:
            raise self.failures.pop(0)
        stem = self.copies.get(Path(path).stem, Path(path).stem)
        asset_id = f"A_{stem}"
        self.rig.photo(asset_id, f"{stem}.JPG", catalog=False, cached=False)
        return SimpleNamespace(cplAsset=None if self.unnamed else asset_id, cplMaster=f"M_{asset_id}", filename=name,
                               is_duplicate=stem in self.duplicates or Path(path).stem in self.copies)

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
            self.syncs_asked = patcher.start()  # the last: the syncs asked for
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
                                           "failed": [], "waiting": [], "last": True}])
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

    def test_a_held_upload_discarded_lets_the_posts_it_kept_waiting_go(self) -> None:
        """With sync paused and the window left open, nothing else would start the pass."""
        with patch.object(self.srv, "_start_post_waiting"):
            self.upload("IMG1.JPG")
        reply = self.upload("IMG2.JPG", hold=True)  # another drop, in its Undo window
        self.assertEqual((self.hosts.posts(), self.waiting()), ([], [("MINE", "A_IMG1")]))
        self.srv.handle_command({"cmd": "upload_discard", "upload_ids": [reply["uploads"][0]["upload_id"]]})
        self.settle()
        self.assertEqual(self.sent_names(), ["IMG1.jpg"])
        self.assertEqual(self.uploads.calls, ["IMG1.JPG"])

    def test_uploads_that_stop_on_a_failure_still_let_the_posts_they_owe_go(self) -> None:
        """A later upload's failure stops the uploads: one done before it owes a post that nothing else would start."""
        with patch.object(self.srv, "_start_post_waiting"):
            self.upload("IMG1.JPG")
        self.assertEqual(self.waiting(), [("MINE", "A_IMG1")])
        self.uploads.failures = [requests.ConnectionError("down")]
        path = self.files / "IMG2.JPG"  # to the library only: one for the same album would hold its posts back
        path.write_bytes(JPEG + b"IMG2")
        self.srv.handle_command({"cmd": "upload", "id": 9, "hold": False, "files": [{"path": str(path)}]})
        self.settle()
        self.assertEqual(self.sql("SELECT state FROM upload_queue"), [("queued",)])
        self.assertEqual(self.sent_names(), ["IMG1.jpg"])

    def test_an_upload_icloud_names_no_photo_for_says_its_post_wasnt_made(self) -> None:
        """Neither the upload's answer nor the read-back gives the photo: the user hears it wasn't posted."""
        self.uploads.unnamed = self.uploads.read_back_fails = True
        self.upload("IMG1.JPG")
        state = self.events("upload_state")[-1]
        self.assertEqual((state["state"], state.get("code")), ("done", "album_failed"))
        self.assertEqual((self.hosts.posts(), self.waiting(), self.sql("SELECT * FROM upload_queue")), ([], [], []))

    def test_an_upload_icloud_names_no_photo_for_after_the_app_closed_is_kept_to_retry(self) -> None:
        self.srv._app_here, self.srv._app_work_goes_on = False, True  # it closed, and its uploads go on
        self.uploads.unnamed = self.uploads.read_back_fails = True
        reply = self.upload("IMG1.JPG")
        self.assertEqual(self.sql("SELECT state, error_code, post_album_id FROM upload_queue"),
                         [("failed", "album_failed", "MINE")])
        self.assertEqual((self.hosts.posts(), self.waiting()), ([], []))
        self.uploads.unnamed = self.uploads.read_back_fails = False
        self.uploads.duplicates = {"IMG1"}  # iCloud has it by now
        self.srv._app_here = True  # the app is back, and the user retries it
        self.srv.handle_command({"cmd": "upload_retry", "upload_ids": [reply["uploads"][0]["upload_id"]]})
        self.settle()
        self.assertEqual(self.sent_names(), ["IMG1.jpg"])
        self.assertEqual((self.waiting(), self.sql("SELECT * FROM upload_queue")), ([], []))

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

    def test_a_post_stopped_before_its_request_waits_again(self) -> None:
        def leaving(_: Any) -> None:
            self.srv._app_here = False  # the app leaves, with nothing to go on, while the upload URL is asked for
        self.hosts.on["webgetuploadurl"] = leaving
        self.upload("IMG1.JPG", "IMG2.JPG")
        self.assertEqual(self.hosts.endpoints("webgetuploadurl", "webputasset"), ["webgetuploadurl"])
        self.assertEqual(self.waiting(), [("MINE", "A_IMG1"), ("MINE", "A_IMG2")])
        self.assertEqual(self.answers()[0]["failed"], [])  # nothing to tell: they are posted later
        del self.hosts.on["webgetuploadurl"]
        self.srv._app_here = True
        self.again()
        self.assertEqual(self.sent_names(), ["IMG1.jpg", "IMG2.jpg"])

    def test_a_failure_before_the_post_request_leaves_the_photo_waiting(self) -> None:
        """Asking for the upload URL or sending the bytes makes no post: the photo is posted by the next pass.
        Nothing may be in the album, so it isn't read again and no sync starts, whose own pass would fail
        the same way for as long as the upload host is down."""
        for endpoint, failure in (("webgetuploadurl", requests.ConnectionError("down")),
                                  ("webgetuploadurl", (503, {})),
                                  ("upload", (500, {})),
                                  ("upload", requests.ReadTimeout("no answer"))):
            with self.subTest(endpoint, failure=failure):
                self.doCleanups()
                self.setUp()
                self.hosts.on[endpoint] = self.nth(1, failure)
                self.upload("IMG1.JPG", "IMG2.JPG")
                self.assertEqual(self.hosts.posts(), [])
                self.assertEqual(self.waiting(), [("MINE", "A_IMG1"), ("MINE", "A_IMG2")])
                (answer,) = self.answers()
                # Not failures, but not posted either: the app says that they will be.
                self.assertEqual((answer["ok"], answer["added"], answer["failed"]), (True, [], []))
                self.assertEqual((answer["waiting"], answer["last"]), (["A_IMG1", "A_IMG2"], True))
                self.assertEqual(self.syncs_asked.call_count, 0)
                self.assertEqual(self.hosts.endpoints("webgetalbumslist"), ["webgetalbumslist"])  # not read again
                self.forget()
                self.again()
                self.again()
                self.assertEqual(self.sent_names(), ["IMG1.jpg", "IMG2.jpg"])  # each once
                self.assertEqual(self.waiting(), [])

    def test_a_pass_that_may_not_post_any_more_once_its_photo_is_taken_puts_it_back(self) -> None:
        """Taking a photo off the list may wait for the catalog: if the app left meanwhile and its work
        is not to go on, the post isn't sent, and the photo waits where it was."""
        take = self.srv.db.take_waiting_posts

        def app_leaves(album_id: str, asset_ids: Any) -> set[str]:
            got = take(album_id, asset_ids)
            self.srv._app_here = False  # as the app's close with work after close off
            return got
        with patch.object(self.srv, "_start_post_waiting"):
            self.upload("IMG1.JPG", "IMG2.JPG")
        before = self.srv.db.waiting_posts()
        with patch.object(self.srv.db, "take_waiting_posts", side_effect=app_leaves):
            self.again(read_since_ms=1)
        self.assertEqual(self.hosts.endpoints("webputasset"), [])
        self.assertEqual(self.srv.db.waiting_posts(), before)  # in their order, queued when they were
        self.assertEqual(self.answers()[0]["failed"], [])  # nothing to tell: they are posted later
        self.srv._app_here = True
        self.again()
        self.again()
        # Each once; two queued in the same millisecond may swap.
        self.assertEqual(sorted(self.sent_names()), ["IMG1.jpg", "IMG2.jpg"])
        self.assertEqual(self.waiting(), [])

    def test_a_failure_of_the_post_request_drops_the_photo_for_good(self) -> None:
        for failure in (requests.ConnectionError("down"), requests.ReadTimeout("no answer"), (500, {})):
            with self.subTest(failure=failure):
                self.doCleanups()
                self.setUp()
                self.hosts.on["webputasset"] = self.nth(1, failure)
                self.upload("IMG1.JPG", "IMG2.JPG")
                (answer,) = self.answers()
                self.assertEqual(self.codes(answer), {"A_IMG1": "not_confirmed"})
                self.assertEqual(self.waiting(), [("MINE", "A_IMG2")])
                self.again()
                self.again()
                self.assertEqual(self.sent_names(), ["IMG1.jpg", "IMG2.jpg"])  # IMG1 never again

    def test_a_post_icloud_refuses_names_its_file_and_the_rest_go(self) -> None:
        """#670: the user dropped files, so the answer names the file whose post iCloud refused."""
        self.hosts.on["webputasset"] = self.nth(2, (415, {}))  # unsupported
        self.upload("IMG1.JPG", "IMG2.JPG", "IMG3.JPG")
        (answer,) = self.answers()
        self.assertEqual(answer["added"], ["A_IMG1", "A_IMG3"])
        self.assertEqual(answer["failed"], [{"asset_id": "A_IMG2", "code": "refused", "filename": "IMG2.JPG"}])
        self.assertEqual(self.waiting(), [])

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


    # --- Copies of one photo, and rows that came back --------------------------------------------

    def test_two_copies_of_a_photo_in_one_drop_post_it_once(self) -> None:
        """A sync's pass while the drop still uploads waits for it: the copies are then one post."""
        self.uploads.copies = {"IMG1copy": "IMG1"}
        uploading, go_on = threading.Event(), threading.Event()
        self.uploads.before["IMG1copy.JPG"] = lambda: uploading.set() or go_on.wait(20)
        self.send_upload("IMG1.JPG", "IMG1copy.JPG")
        self.assertTrue(uploading.wait(20))
        self.srv._start_post_waiting(read_since_ms=1)  # as at the end of a sync
        deadline = time.monotonic() + 20
        while any(t.name == "chitra-post-waiting" for t in threading.enumerate()):
            self.assertLess(time.monotonic(), deadline)
            time.sleep(0.005)
        self.assertEqual((self.hosts.posts(), self.waiting()), ([], [("MINE", "A_IMG1")]))
        go_on.set()
        self.settle()
        self.again()
        (answer,) = self.answers()
        self.assertEqual((answer["added"], len(self.hosts.posts())), (["A_IMG1"], 1))
        self.assertEqual(self.waiting(), [])

    def test_a_held_drop_keeps_its_album_waiting(self) -> None:
        with patch.object(self.srv, "_start_post_waiting"):
            self.upload("IMG1.JPG")
        self.upload("IMG2.JPG", hold=True)  # another drop, in its Undo window
        self.again()
        self.assertEqual(self.hosts.posts(), [])
        self.srv.handle_command({"cmd": "upload_release", "upload_ids": [r[0] for r in self.sql(
            "SELECT upload_id FROM upload_queue")]})
        self.settle()
        self.assertEqual(self.sent_names(), ["IMG1.jpg", "IMG2.jpg"])

    def test_a_copy_uploaded_while_its_photo_is_posted_keeps_its_own_post(self) -> None:
        """A later drop's row, made while the pass posts the same photo, is neither lost nor taken for it."""
        drops = iter([(int(time.time() * 1000),)])

        def later_drop(_: Any) -> None:  # as finish_upload records a later drop of the same file, once
            with self.srv.db._write() as cur:
                cur.executemany("INSERT INTO shared_posts_waiting VALUES ('MINE', 'A_IMG1', ?)", drops)
        self.hosts.on["webputasset"] = later_drop
        # The upload may start a second pass, right after the first: it posts the later drop then.
        self.upload("IMG1.JPG")
        self.again()
        self.again()
        self.assertEqual(self.sent_names(), ["IMG1.jpg", "IMG1.jpg"])  # once for each drop
        self.assertEqual(self.waiting(), [])

    # --- Albums that take no more -------------------------------------------------------------

    def test_photos_dropped_for_an_album_that_takes_no_posts_are_reported(self) -> None:
        with patch.object(self.srv, "_start_post_waiting"):
            self.upload("IMG1.JPG", "IMG2.JPG")
        self.srv.db.stop_posts("MINE")  # a listing said that it takes none any more
        self.again()
        self.assertEqual(self.answers(), [{
            "event": "shared_album_added", "id": None, "album_id": "MINE", "from_upload": True, "ok": False,
            "code": "album_unavailable", "added": [],
            "failed": [{"asset_id": "A_IMG1", "code": "not_sent", "filename": "IMG1.JPG"},
                       {"asset_id": "A_IMG2", "code": "not_sent", "filename": "IMG2.JPG"}],
            "waiting": [], "last": True}])
        self.assertEqual((self.hosts.posts(), self.waiting()), ([], []))

    def test_a_closed_album_reports_the_photos_beyond_the_batch_too(self) -> None:
        with patch.object(self.srv, "_start_post_waiting"):
            self.upload("IMG1.JPG", "IMG2.JPG", "IMG3.JPG")
        self.hosts.stream("MINE", "subscribed", "0")
        with patch.object(writing_mod, "SHARED_ALBUM_ADD_MAX", 2):
            self.again()
        (answer,) = self.answers()
        self.assertEqual((answer["code"], self.codes(answer)), (
            "album_unavailable", {"A_IMG1": "not_sent", "A_IMG2": "not_sent", "A_IMG3": "not_sent"}))
        self.assertEqual((self.hosts.posts(), self.waiting()), ([], []))

    def test_a_full_album_ends_the_posts_of_every_batch(self) -> None:
        with patch.object(self.srv, "_start_post_waiting"):
            self.upload("IMG1.JPG", "IMG2.JPG", "IMG3.JPG", "IMG4.JPG")
        self.hosts.on["webputasset"] = self.nth(2, (403, {"code": 4036}))
        with patch.object(writing_mod, "SHARED_ALBUM_ADD_MAX", 2):
            self.again()
        self.assertEqual(self.sent_names(), ["IMG1.jpg", "IMG2.jpg"])
        (answer,) = self.answers()
        self.assertEqual(answer["added"], ["A_IMG1"])
        self.assertEqual(self.codes(answer), {"A_IMG2": "album_full", "A_IMG3": "album_full", "A_IMG4": "album_full"})
        self.assertEqual(self.waiting(), [])
        self.again()
        self.assertEqual(len(self.hosts.posts()), 2)

    def test_an_unclear_answer_ends_the_pass_before_the_next_batch(self) -> None:
        with patch.object(self.srv, "_start_post_waiting"):
            self.upload("IMG1.JPG", "IMG2.JPG")
        self.hosts.on["webputasset"] = self.nth(1, (503, {}))  # busy: may be in the album
        with patch.object(writing_mod, "SHARED_ALBUM_ADD_MAX", 1):
            self.again()
            self.assertEqual(self.sent_names(), ["IMG1.jpg"])
            (answer,) = self.answers()
            self.assertEqual(self.codes(answer), {"A_IMG1": "not_confirmed"})
            self.assertEqual((answer["waiting"], answer["last"]), (["A_IMG2"], True))  # the album's last this pass
            self.assertEqual(self.waiting(), [("MINE", "A_IMG2")])
            self.again()
        self.assertEqual(self.sent_names(), ["IMG1.jpg", "IMG2.jpg"])

    def test_only_an_albums_last_answer_in_a_pass_says_so(self) -> None:
        """The app adds up an album's answers until the one marked last: then a later pass's are its own."""
        with patch.object(self.srv, "_start_post_waiting"):
            self.upload("IMG1.JPG", "IMG2.JPG", "IMG3.JPG")
        with patch.object(writing_mod, "SHARED_ALBUM_ADD_MAX", 2):
            self.again()
        self.assertEqual([(a["added"], a["waiting"], a["last"]) for a in self.answers()],
                         [(["A_IMG1", "A_IMG2"], [], False), (["A_IMG3"], [], True)])

    def test_an_album_whose_pass_stops_between_batches_ends_with_a_last_answer(self) -> None:
        """The pass may stop before an album's next batch (the app left, or more files dropped on it are
        to be uploaded): one more answer ends the album's part, with the photos it didn't get to."""
        def app_leaves(_: Any) -> None:
            self.srv._app_here = False  # with nothing to go on: the next batch isn't posted
        for name, stop in (("app left", lambda: self.hosts.on.update(webputasset=app_leaves)),
                           ("uploads to come", lambda: self.hosts.on.update(
                               webputasset=lambda _: self.send_upload("IMG9.JPG", hold=True)))):
            with self.subTest(name):
                self.doCleanups()
                self.setUp()
                with patch.object(self.srv, "_start_post_waiting"):
                    self.upload("IMG1.JPG", "IMG2.JPG")
                stop()
                with patch.object(writing_mod, "SHARED_ALBUM_ADD_MAX", 1):
                    self.again()
                self.assertEqual(self.sent_names(), ["IMG1.jpg"])
                self.assertEqual([(a["added"], a["failed"], a["waiting"], a["last"]) for a in self.answers()],
                                 [(["A_IMG1"], [], [], False), ([], [], ["A_IMG2"], True)])

    # --- What ends a pass ---------------------------------------------------------------------------

    def test_a_pass_that_fails_after_its_posts_still_ends_the_apps_posting(self) -> None:
        self.hosts.on["webputasset"] = self.nth(2, requests.ConnectionError("down"))
        with patch.object(self.srv.db, "in_catalog", side_effect=sqlite3.OperationalError("disk I/O error")):
            self.upload("IMG1.JPG", "IMG2.JPG", "IMG3.JPG")
        self.assertEqual(self.answers(), [{  # IMG3 waits: it was never taken
            "event": "shared_album_added", "id": None, "album_id": "MINE", "from_upload": True, "ok": False,
            "code": "shared_album_add_failed", "added": ["A_IMG1"],
            "failed": [{"asset_id": "A_IMG2", "code": "not_confirmed", "filename": "IMG2.JPG"}],
            "waiting": ["A_IMG3"], "last": True}])
        self.assertEqual(self.waiting(), [("MINE", "A_IMG3")])

    def test_a_sync_that_could_not_list_every_library_drops_no_photo_the_catalog_lacks(self) -> None:
        self.uploads.read_back_fails = True
        with patch.object(self.srv, "_start_post_waiting"):
            self.upload("IMG1.JPG")
        del self.hosts.assets_in["PrimarySync"]["A_IMG1"]  # not listed yet
        asked: list[int] = []
        self.hosts.zones_list_failing = {"shared"}
        with patch.object(self.srv, "_start_post_waiting", side_effect=lambda read_since_ms=0: asked.append(
                read_since_ms)):
            self.srv._run_sync("incremental")
            self.hosts.zones_list_failing = set()
            self.srv._run_sync("incremental")
        self.assertEqual(asked[0], 0)
        self.assertGreater(asked[-1], 0)  # the one that listed every library

    def test_waiting_posts_after_a_restart_with_sync_paused_go_out_on_sign_in(self) -> None:
        with patch.object(self.srv, "_start_post_waiting"):
            self.upload("IMG1.JPG")
        self.srv.shutdown()
        self.srv = srv = server_mod.SyncServer(
            db_path=self.root / "catalog.db", cache_dir=self.root / "cache", session_dir=self.root / "session",
            out_stream=self.out, err_stream=self.err)
        self.addCleanup(srv.shutdown)
        srv.handle_command({"cmd": "hello", "id": 1, "icloud_writes": True, "sync_paused": True})
        srv._api = SimpleNamespace(photos=self.hosts.photos)
        srv._auth_ready.set()
        srv._uploader.kick()  # as a sign-in does, before the libraries open
        self.settle()
        self.assertEqual(self.hosts.posts(), [])
        srv._ensure_libraries()  # the discovery after the sign-in; no sync
        self.settle()
        self.assertEqual(self.sent_names(), ["IMG1.jpg"])
        self.assertEqual(self.waiting(), [])

if __name__ == "__main__":
    unittest.main()
