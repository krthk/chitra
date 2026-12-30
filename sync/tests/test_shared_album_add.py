"""Posting library photos to a Shared Album (#632): the sidecar's `shared_album_add`, with the real
``shared_album_writes`` and pyicloud under it. Only the hosts are fake."""

import base64
import datetime as dt
import io
import json
import sqlite3
import tempfile
import threading
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from typing import Any, Callable
from unittest.mock import patch
from urllib.parse import urlsplit

import requests
from pyicloud.services.photos.shared_streams import PhotoStreamLibrary

from chitra_sync import records as records_mod
from chitra_sync import server as server_mod
from chitra_sync import writing as writing_mod
from chitra_sync.db import sharded_rel_path
from chitra_sync.server import SyncServer
from test_libraries import CloudKitHosts
from test_server import _FakeAsset, _parse_events

STREAMS = "https://streams.invalid/1/sharedstreams/"
CDN = "https://cvws.icloud-content.com/"
JPEG = b"\xff\xd8\xff\xe0"
MOVIE = b"\0\0\0\x14ftypqt  "
POST = ["webgetuploadurl", "upload", "webputasset", "webuploadstatus"]


class Hosts(CloudKitHosts):
    """CloudKit, its download servers and the Shared Albums host behind one pyicloud session."""

    def __init__(self, cookie_dir: str) -> None:
        super().__init__(cookie_dir)
        self.photos._shared_library = PhotoStreamLibrary(self.photos, f"{STREAMS}webgetalbumslist")
        self.streams: dict[str, dict[str, Any]] = {}  # the Shared Albums, by guid
        self.shared: list[tuple[str, Any]] = []  # each request to their host: endpoint, body
        self.downloads: list[str] = []  # the paths asked of the download servers
        self.files: dict[str, bytes] = {}  # what those have
        # Before an endpoint answers: returns None, or the answer to give instead, (status, body) or an error.
        self.on: dict[str, Callable[[Any], Any]] = {}
        self.jobs: dict[str, list[str]] = {}  # by file name: what the next polls say; then COMPLETED
        self.posted_by = {}  # by file name: who posted it, if the listing is to say; the user is ME

    def stream(self, guid: str, sharing: str = "owned", contributions: str = "0", web: Any = True) -> None:
        self.streams[guid] = {"sharing": sharing, "contributions": contributions, "web": web, "posts": []}

    def endpoints(self, *names: str) -> list[str]:
        return [endpoint for endpoint, _ in self.shared if not names or endpoint in names]

    def posts(self) -> list[dict[str, Any]]:
        """The body of each webputasset, whatever came of it."""
        return [body for endpoint, body in self.shared if endpoint == "webputasset"]

    def answered(self, request: Any) -> tuple:
        if urlsplit(str(request.url)).hostname in ("cvws.icloud-content.com", "streams.invalid"):
            return self.answer(request)  # not CloudKit, which alone tells on_answered
        return super().answered(request)

    def answer(self, request: Any) -> tuple:
        url = urlsplit(str(request.url))
        if url.hostname == "cvws.icloud-content.com":
            self.downloads.append(name := url.path.strip("/"))
            found = self.files.get(name)
            return (200, found) if found is not None else (404, b"")
        if url.hostname != "streams.invalid":
            return super().answer(request)
        endpoint = url.path.rsplit("/", 1)[-1]
        raw = request.body.read() if hasattr(request.body, "read") else request.body
        body = raw if endpoint == "upload" else json.loads(raw)
        self.shared.append((endpoint, body))
        if endpoint in self.on and (instead := self.on[endpoint](body)) is not None:
            if isinstance(instead, Exception):
                return instead
            status, reply = instead
        else:
            status, reply = 200, getattr(self, f"_{endpoint}")(body)
        return status, json.dumps(reply).encode(), {"Content-Type": "application/json"}

    def _webgetalbumslist(self, _: Any) -> Any:
        return {"callerId": "ME", "albums": [{
            "albumguid": guid, "albumctag": f"ctag-{len(a['posts'])}", "albumlocation": f"{STREAMS}{guid}/",
            "ownerdsid": "1", "sharingtype": a["sharing"], "iswebuploadsupported": a["web"],
            "attributes": {"name": f"Album {guid}", "creationDate": "1700000000000", "ispublic": False,
                           "allowcontributions": a["contributions"]}} for guid, a in self.streams.items()]}

    def _webgetuploadurl(self, _: Any) -> Any:
        return {"uploadurl": f"{STREAMS}upload?token=SECRETTOKEN"}

    def _upload(self, _: bytes) -> Any:
        return {"singleFile": {"referenceChecksum": "r", "size": 1, "fileChecksum": "f", "wrappingKey": "w",
                               "receipt": "SECRETRECEIPT"}}

    def _webputasset(self, body: Any) -> Any:
        self.streams[body["albumguid"]]["posts"].append(body["filename"])
        self.posted_by[body["filename"]] = "ME"
        return {"uploadjobid": f"job-{body['filename']}", "assetguid": body["assetguid"]}

    def _webuploadstatus(self, body: Any) -> Any:
        return [{"uploadjobid": job, "status": left.pop(0) if (left := self.jobs.get(job[4:])) else "COMPLETED"}
                for job in body["uploadjobids"]]

    def _deleteassets(self, body: Any) -> Any:
        """iCloud says "deleted" also for posts that are gone or never were (seen live, 2026-12-26)."""
        album = self.streams[body["albumguid"]]
        album["posts"] = [name for name in album["posts"] if f"S_{name}" not in body["assets"]]
        return [{"assetguid": guid, "success": "1"} for guid in body["assets"]]

    def _webgetassetcount(self, body: Any) -> Any:
        return {"albumassetcount": len(self.streams[body["albumguid"]]["posts"])}

    def _webgetassets(self, body: Any) -> Any:
        posts = self.streams[body["albumguid"]]["posts"][int(body["offset"]):int(body["limit"])]
        return {"records": [record for name in posts for record in (
            {"recordName": f"SM_{name}", "recordType": "CPLMaster", "fields": {
                "filenameEnc": {"value": base64.b64encode(name.encode()).decode()},
                "itemType": {"value": "public.jpeg"}, "originalCreationDate": {"value": 1_700_000_000_000}}},
            {"recordName": f"S_{name}", "recordType": "CPLAsset", "fields": {
                "assetDate": {"value": 1_700_000_000_000},
                **({"contributedBy": {"value": self.posted_by[name]}} if name in self.posted_by else {}),
                "masterRef": {"value": {"recordName": f"SM_{name}"}}}})]}


class SharedAlbumRig(unittest.TestCase):
    """A server signed in to the fake hosts, with the Shared Album MINE that takes posts."""

    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.hosts = Hosts(str(self.root / "cookies"))
        self.hosts.stream("MINE")
        self.out, self.err = io.StringIO(), io.StringIO()
        self.srv = self.start_server()
        self.list_albums()
        for name, value in (("SHARED_POST_POLL_S", 0.0), ("SHARED_POST_WAIT_S", 120.0)):
            patcher = patch.object(writing_mod, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)
        self.forget()

    # --- Helpers ---------------------------------------------------------------------------

    def start_server(self) -> SyncServer:
        """A server on the catalog, signed in to the hosts, with the app connected and its libraries open."""
        srv = SyncServer(db_path=self.root / "catalog.db", cache_dir=self.root / "cache",
                         session_dir=self.root / "session", out_stream=self.out, err_stream=self.err)
        self.addCleanup(srv.shutdown)
        srv.db.claim_library("", "synthetic")
        srv._api = SimpleNamespace(photos=self.hosts.photos)
        srv._auth_ready.set()
        srv.handle_command({"cmd": "hello", "id": 1, "icloud_writes": True})
        srv._ensure_libraries()
        return srv

    def forget(self) -> None:
        self.hosts.shared.clear()
        self.hosts.requests.clear()
        self.out.seek(0)
        self.out.truncate()

    def list_albums(self) -> None:
        """What every sync does first about Shared Albums."""
        self.srv._discover_shared_albums(self.srv._shared_stream_lib)

    def events(self, *names: str) -> list[dict[str, Any]]:
        return [e for e in _parse_events(self.out) if not names or e.get("event") in names]

    def sql(self, query: str, *values: Any) -> list[tuple]:
        with self.srv.db._lock:
            return [tuple(row) for row in self.srv.db._conn.execute(query, values)]

    def photo(self, name: str, filename: str = "", *, video: bool = False, cached: bool = True, content: bytes = b"",
              zone: str = "PrimarySync", full: bool = True, catalog: bool = True, **fields: Any) -> None:
        """A photo or video of the catalog (unless not ``catalog``) and of iCloud, which has a thumbnail
        of it too, and only that without ``full``. ``cached``: the cache has the full one."""
        filename = filename or f"{name}.JPG"
        row = records_mod._asset_to_row(
            _FakeAsset(name, filename, dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc)), zone)
        row.master_id = f"M_{name}"
        if video:
            row.item_type = "video"
        for key, value in fields.items():
            setattr(row, key, value)
        if catalog:
            self.srv.db.upsert_asset_batch([row])
        content = content or (MOVIE if video else JPEG) + name.encode()
        if cached:
            path = self.cache_path(name, video)
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(content)
        self.hosts.files |= {name: content, f"{name}-thumb": self.thumb(name, video)}
        resources = {("resVidMedRes" if video else "resJPEGMedRes"): self.resource(name)} if full else {}
        resources["resVidSmallRes" if video else "resJPEGThumbRes"] = self.resource(f"{name}-thumb")
        self.hosts.assets_in.setdefault(zone, {})[name] = {"recordName": name, "recordType": "CPLAsset", "recordChangeTag": "1", "fields": {
            "assetDate": {"type": "TIMESTAMP", "value": 1_700_000_000_000},
            "masterRef": {"type": "REFERENCE", "value": {"recordName": f"M_{name}", "action": "DELETE_SELF"}}}}
        self.hosts.assets_in[zone][f"M_{name}"] = {
            "recordName": f"M_{name}", "recordType": "CPLMaster", "recordChangeTag": "1", "fields": {
                "filenameEnc": {"type": "ENCRYPTED_BYTES", "value": base64.b64encode(filename.encode()).decode()},
                "itemType": {"type": "STRING", "value": "com.apple.quicktime-movie" if video else "public.jpeg"},
                **resources}}

    def thumb(self, name: str, video: bool = False) -> bytes:
        return (MOVIE if video else JPEG) + b"small " + name.encode()

    def resource(self, file: str) -> dict[str, Any]:
        """The record field of a file on the download servers."""
        return {"type": "ASSETID", "value": {"downloadURL": f"{CDN}{file}", "size": len(self.hosts.files[file]),
                                             "fileChecksum": f"sum-{file}"}}

    def uploaded(self) -> list[bytes]:
        return [body for endpoint, body in self.hosts.shared if endpoint == "upload"]

    def cache_path(self, name: str, video: bool = False) -> Path:
        tier = "video" if video else "display"
        key, ext, _ = records_mod._cache_plan_for_info(name, tier, self.srv.db.lookup_asset_zone(name))
        return self.root / "cache" / sharded_rel_path(tier, key, ext)

    def send(self, *names: str, request_id: Any = 7, album: Any = "MINE") -> None:
        self.srv.handle_command({"cmd": "shared_album_add", "id": request_id, "album_id": album,
                                 "asset_ids": list(names)})

    def cancel(self, request_id: Any = 7) -> None:
        self.srv.handle_command({"cmd": "shared_album_cancel", "id": request_id})

    def reply(self) -> dict[str, Any]:
        """The one answer, once the run's thread is over."""
        deadline = time.monotonic() + 20  # a guard against a hang, not a timing assertion
        while any(t.name == "chitra-shared-album-add" for t in threading.enumerate()):
            self.assertLess(time.monotonic(), deadline, "the run never ended")
            time.sleep(0.005)
        (reply,) = self.events("shared_album_added")
        return reply

    def add(self, *names: str) -> dict[str, Any]:
        self.send(*names)
        return self.reply()

    def codes(self, reply: dict[str, Any]) -> dict[str, str]:
        return {f["asset_id"]: f["code"] for f in reply["failed"]}

    def sent_names(self) -> list[str]:
        return [body["filename"] for body in self.hosts.posts()]

    def nth(self, n: int, answer: Any) -> Callable[[Any], Any]:
        """A hook that gives this answer to the endpoint's nth request."""
        asked: list[int] = []

        def hook(_: Any) -> Any:
            asked.append(1)
            return answer if len(asked) == n else None
        return hook


class SharedAlbumAddTests(SharedAlbumRig):
    def test_a_run_that_cannot_start_leaves_no_run_behind(self) -> None:
        self.photo("P1")
        with patch.object(threading.Thread, "start", side_effect=RuntimeError("can't start new thread")):
            with self.assertRaises(RuntimeError):  # which the hub answers as command_failed
                self.send("P1")
        self.assertFalse(self.srv.report()["posting"])
        self.assertEqual(self.hosts.posts(), [])
        self.assertTrue(self.add("P1")["ok"])  # the next is no write_busy

    # --- A run that goes well --------------------------------------------------------------

    def test_photos_and_a_video_are_posted_in_order_as_the_viewer_shows_them(self) -> None:
        self.photo("P1", "IMG_0001.HEIC", is_live_photo=True)
        self.photo("P2", "IMG_0002.JPG")
        self.photo("V1", "IMG_0003.MOV", video=True)
        reply = self.add("P2", "V1", "P1", "P2")

        self.assertEqual(reply, {"event": "shared_album_added", "id": 7, "album_id": "MINE", "ok": True,
                                 "added": ["P2", "V1", "P1"], "failed": []})
        self.assertEqual(self.hosts.endpoints(*POST), POST * 3)  # each is done before the next begins
        self.assertEqual(self.sent_names(), ["IMG_0002.jpg", "IMG_0003.mov", "IMG_0001.jpg"])
        self.assertEqual([body for endpoint, body in self.hosts.shared if endpoint == "upload"],
                         [JPEG + b"P2", MOVIE + b"V1", JPEG + b"P1"])
        posts = self.hosts.posts()
        self.assertEqual(len({p["collectionmetadata"]["batchGUID"] for p in posts}), 1)
        self.assertEqual(len({p["assetguid"] for p in posts}), 3)
        self.assertEqual({p["albumguid"] for p in posts}, {"MINE"})
        self.assertEqual(self.events("shared_album_progress"), [
            {"event": "shared_album_progress", "id": 7, "album_id": "MINE", "total": 3, "done": n} for n in range(4)])
        self.assertNotIn("SECRET", self.err.getvalue())

    def test_the_catalog_shows_the_posts_before_the_answer(self) -> None:
        self.photo("P1")
        self.add("P1")
        self.assertEqual(self.sql("SELECT asset_id FROM album_assets WHERE source_id = 'icloud_shared'"), [("S_P1.jpg",)])
        self.assertEqual(self.sql("SELECT item_count, can_post, sync_tag FROM albums"), [(1, 1, "")])
        names = [e["event"] for e in self.events()]
        self.assertLess(names.index("albums_updated"), names.index("shared_album_added"))
        # Should iCloud's listing have lagged the post, the next sync reads the album once more, and only once.
        for reads in (1, 0):
            self.forget()
            self.srv._sync_shared_albums(self.srv._shared_stream_lib)
            self.assertEqual(len(self.hosts.endpoints("webgetassets")), reads)

    def test_a_paused_library_shows_the_posts_too(self) -> None:
        self.photo("P1")
        self.srv.handle_command({"cmd": "sync_stop"})
        self.srv._sync_cancel.set()  # as when the pause ended a running sync
        self.assertTrue(self.add("P1")["ok"])
        self.assertEqual(self.sql("SELECT item_count FROM albums"), [(1,)])

    def test_an_album_that_cannot_be_read_again_still_gets_its_answer_and_a_sync(self) -> None:
        self.photo("P1")
        self.hosts.on["webgetassets"] = lambda _: (500, {})
        with patch.object(self.srv, "_sync_after_upload") as sync:
            reply = self.add("P1")
        self.assertEqual((reply["ok"], reply["added"]), (True, ["P1"]))
        sync.assert_called_once_with()

    def test_a_sync_that_cannot_start_still_lets_the_run_end(self) -> None:
        self.photo("P1")
        self.hosts.on["webgetassets"] = lambda _: (500, {})
        with patch.object(self.srv, "_sync_after_upload", side_effect=RuntimeError("can't start new thread")):
            reply = self.add("P1")
        self.assertEqual((reply["ok"], reply["added"]), (True, ["P1"]))
        self.assertFalse(self.srv.report()["posting"])

    def cache_files(self) -> dict[str, bytes]:
        return {str(p.relative_to(self.root / "cache")): p.read_bytes()
                for p in (self.root / "cache").rglob("*") if p.is_file() and "thumbs" not in p.parts}

    def test_a_post_neither_uses_nor_changes_the_cache(self) -> None:
        self.photo("P1")
        self.photo("P2", cached=False)
        self.photo("V1", "clip.mov", video=True, cached=False)
        self.cache_path("P1").write_bytes(self.thumb("P1"))  # the viewer made do with it
        before = self.cache_files()
        entries = self.sql("SELECT * FROM cache_entries WHERE tier != 'thumb'")
        self.assertTrue(self.add("P1", "P2", "V1")["ok"])
        self.assertEqual(self.hosts.downloads, ["P1", "P2", "V1"])
        self.assertEqual(self.uploaded(), [JPEG + b"P1", JPEG + b"P2", MOVIE + b"V1"])
        self.assertEqual(self.cache_files(), before)
        self.assertEqual(self.sql("SELECT * FROM cache_entries WHERE tier != 'thumb'"), entries)
        self.assertEqual([e for e in self.events("asset_ready", "asset_progress") if e["tier"] != "thumb"], [])

    def test_the_viewer_may_download_the_same_photo_meanwhile(self) -> None:
        """Here it stores a thumbnail, just before the file is sent."""
        self.photo("P1", cached=False)

        def view(_: Any) -> None:
            full = self.hosts.files.pop("P1")
            self.srv._downloader.download_one("P1", "display")
            self.assertEqual(self.cache_path("P1").read_bytes(), self.thumb("P1"))
            self.hosts.files["P1"] = full

        self.hosts.on["webgetuploadurl"] = view
        self.assertTrue(self.add("P1")["ok"])
        self.assertEqual(self.uploaded(), [JPEG + b"P1"])

    def posting_files(self) -> list[Path]:
        return [p for p in (self.root / "cache" / server_mod.POSTING_DIR).rglob("*") if p.is_file()]

    def test_each_file_is_gone_once_its_photo_has_settled(self) -> None:
        for name in ("P1", "P2", "P3", "P4"):  # of two kinds in turn: files of one kind have one name
            self.photo(name, f"{name}.MOV" if name in ("P2", "P4") else "", video=name in ("P2", "P4"))
        during: list[int] = []
        answers = iter([(200, {}), (415, {}), None, requests.ReadTimeout("no answer")])

        def put(_: Any) -> Any:
            during.append(len(self.posting_files()))
            answer = next(answers)
            return None if answer == (200, {}) else answer

        self.hosts.on["webputasset"] = put
        self.hosts.jobs["P1.jpg"] = ["ERROR"]
        reply = self.add("P1", "P2", "P3", "P4")
        self.assertEqual((reply["added"], self.codes(reply)),
                         (["P3"], {"P1": "refused", "P2": "refused", "P4": "not_confirmed"}))
        self.assertEqual(during, [1] * 4)  # never the one before it as well
        self.assertEqual(list((self.root / "cache" / server_mod.POSTING_DIR).iterdir()), [])

        self.hosts.on = {"webgetuploadurl": lambda _: self.cancel()}
        self.forget()
        self.assertEqual(self.codes(self.add("P1")), {"P1": "cancelled"})
        self.assertEqual(self.posting_files(), [])

    def test_a_run_leaves_the_folder_of_another_alone(self) -> None:
        """Such as that of a run whose instance a sign-out retired, which may still be using it."""
        other = self.root / "cache" / server_mod.POSTING_DIR / "other" / f"{server_mod.PARTIAL_PREFIX}post.mov"
        other.parent.mkdir(parents=True)
        other.write_bytes(MOVIE)
        self.photo("P1")
        self.assertTrue(self.add("P1")["ok"])
        self.assertEqual(other.read_bytes(), MOVIE)
        self.assertEqual(sorted(p.name for p in other.parent.parent.iterdir()), ["other"])  # its own is gone

    def test_what_a_process_cut_short_left_is_swept_at_the_start(self) -> None:
        left = self.root / "cache" / server_mod.POSTING_DIR / "old" / f"{server_mod.PARTIAL_MARK}0badf00d_post.mov"
        left.parent.mkdir(parents=True)
        left.write_bytes(MOVIE)
        self.srv._sweep_partials()
        self.assertFalse(left.exists())

    # --- Which file ------------------------------------------------------------------------

    def test_a_thumbnail_is_never_posted(self) -> None:
        """Neither when iCloud has nothing else, nor when the rest can't be downloaded just now."""
        for name, broken in (("only one there is", False), ("the rest fails", True)):
            for video in (False, True):
                with self.subTest(name, video=video):
                    self.doCleanups()
                    self.setUp()
                    self.photo("P1", "a.mov" if video else "", video=video, full=broken)
                    self.photo("P2")
                    if broken:
                        del self.hosts.files["P1"]
                    reply = self.add("P1", "P2")
                    self.assertEqual((reply["added"], self.codes(reply)), (["P2"], {"P1": "no_file"}))
                    self.assertEqual(self.uploaded(), [JPEG + b"P2"])
                    self.assertNotIn("P1-thumb", self.hosts.downloads)

    def edit(self, name: str, *fields: str, kind: str = "com.apple.photo") -> None:
        """The user edited it: iCloud has these files of the result, on the asset's own record."""
        record = self.hosts.assets_in["PrimarySync"][name]["fields"]
        if kind:
            record["adjustmentType"] = {"type": "STRING", "value": kind}
        for field in fields:
            self.hosts.files[field] = (MOVIE if "Vid" in field else JPEG) + field.encode()
            record[f"{field}Res"] = self.resource(field)

    def test_with_edits_only_a_file_with_them_is_posted(self) -> None:
        medium = {False: "resJPEGMed", True: "resVidMed"}
        full = {False: "resJPEGFull", True: "resVidFull"}
        small = {False: "resJPEGThumb", True: "resVidSmall"}
        for video in (False, True):
            for case, made, fails, posted in (
                    ("all", (small, medium, full), (), medium), ("no medium", (small, full), (), full),
                    ("medium fails", (small, medium, full), (medium,), full),
                    ("only small", (small,), (), None), ("none yet", (), (), None),
                    ("all fail", (small, medium, full), (medium, full), None)):
                for kind in ("com.apple.photo", ""):
                    if not made and not kind:
                        continue  # nothing says that it is edited
                    with self.subTest(case, video=video, kind=kind):
                        self.doCleanups()
                        self.setUp()
                        self.photo("P1", "a.mov" if video else "", video=video)
                        master = self.hosts.assets_in["PrimarySync"]["M_P1"]["fields"]
                        self.hosts.files["taken"] = (MOVIE if video else JPEG) + b"as taken"
                        master["resOriginalRes"] = self.resource("taken")
                        # Edited since the last lookup, which the sidecar still has.
                        self.srv._lookup_live_asset("P1", wait_for_batch=False)
                        self.edit("P1", *(m[video] for m in made), kind=kind)
                        for name in fails:
                            del self.hosts.files[name[video]]
                        reply = self.add("P1")
                        self.assertEqual(self.uploaded(), [self.hosts.files[posted[video]]] if posted else [])
                        self.assertEqual(self.codes(reply), {} if posted else {"P1": "no_file"})
                        self.assertTrue({"P1", "taken", small[video]}.isdisjoint(self.hosts.downloads))

    def test_the_original_of_an_unedited_photo_keeps_its_kind(self) -> None:
        for filename, uti, posted in (("a.HEIC", "public.heic", "a.heic"), ("b.PNG", "", "b.png"),
                                      ("c.mov", "public.mpeg-4", "c.mp4")):
            with self.subTest(filename):
                self.forget()
                video = filename.endswith("mov")
                self.photo(filename, filename, video=video, full=False)
                self.hosts.files["taken"] = (MOVIE if video else JPEG) + b"as taken"
                master = self.hosts.assets_in["PrimarySync"][f"M_{filename}"]["fields"]
                master["resOriginalRes"] = self.resource("taken")
                if uti:
                    master["resOriginalFileType"] = {"type": "STRING", "value": uti}
                self.assertTrue(self.add(filename)["ok"])
                self.assertEqual((self.sent_names(), self.uploaded()), ([posted], [self.hosts.files["taken"]]))

    # --- What becomes of each photo --------------------------------------------------------

    def test_only_live_photos_of_the_users_own_library_are_posted(self) -> None:
        self.photo("mine")
        self.photo("ours", zone="SharedSync-A")
        self.photo("hidden", is_hidden=True)
        self.photo("deleted", is_deleted=True)
        self.photo("theirs", zone="SharedStream:X", source_id="icloud_shared")
        self.photo("leaving")
        with self.srv.db._write() as cur:
            cur.execute("INSERT INTO pending_deletions (source_id, asset_id, held) VALUES ('icloud', 'leaving', 1)")
        out = ["hidden", "deleted", "theirs", "leaving", "unknown"]
        reply = self.add(*out, "mine", "ours")
        self.assertEqual((reply["ok"], reply["code"], reply["added"]),
                         (False, "shared_album_add_failed", ["mine", "ours"]))
        self.assertEqual(reply["failed"], [{"asset_id": i, "code": "not_addable"} for i in out])
        self.assertEqual(self.sent_names(), ["mine.jpg", "ours.jpg"])
        self.assertEqual([(e["done"], e["total"]) for e in self.events("shared_album_progress")], [(0, 2), (1, 2), (2, 2)])

    def test_nothing_addable_sends_nothing(self) -> None:
        self.assertEqual(self.codes(self.add("unknown")), {"unknown": "not_addable"})
        self.assertEqual((self.hosts.shared, self.events("shared_album_progress")), ([], []))

    def test_a_photo_without_a_file_or_one_icloud_turns_down_leaves_the_others_in(self) -> None:
        for name in ("P1", "P2", "P3", "P4", "P5", "P6"):
            self.photo(name, cached=name not in ("P1", "P6"))
        self.hosts.files["P1"] = b""
        del self.hosts.files["P6"]
        refusals = {"P2.jpg": (415, {}), "P3.jpg": (400, {})}
        self.hosts.on["webputasset"] = lambda body: refusals.get(body["filename"])
        self.hosts.jobs["P4.jpg"] = ["IN_PROGRESS", "ERROR"]
        reply = self.add("P1", "P2", "P3", "P4", "P6", "P5")
        self.assertEqual(self.codes(reply), {"P1": "no_file", "P2": "refused", "P3": "refused", "P4": "refused",
                                             "P6": "no_file"})
        self.assertEqual(reply["added"], ["P5"])
        self.assertEqual(self.sent_names(), ["P2.jpg", "P3.jpg", "P4.jpg", "P5.jpg"])
        self.assertEqual([e["done"] for e in self.events("shared_album_progress")], list(range(7)))

    def test_what_ends_the_run_and_what_the_rest_get(self) -> None:
        """Whatever a post met, it is never sent again, and no later one leaves."""
        lost = requests.ReadTimeout("no answer")
        for name, answer, second, rest in (
                ("full", (403, {"code": 4036}), "album_full", "album_full"),
                ("closed", (403, {}), "not_sent", "not_sent"),
                ("gone", (404, {}), "not_sent", "not_sent"),
                ("busy", (503, {}), "not_confirmed", "not_sent"),
                ("throttled", (429, {}), "not_confirmed", "not_sent"),
                ("server error", (500, {}), "not_confirmed", "not_sent"),
                ("timeout", lost, "not_confirmed", "not_sent"),
                ("no job", (200, {}), "not_confirmed", "not_sent")):
            for endpoint in ("webgetuploadurl", "webputasset"):
                if endpoint == "webgetuploadurl" and name == "no job":
                    continue
                with self.subTest(name, endpoint=endpoint):
                    self.doCleanups()
                    self.setUp()
                    for photo in ("P1", "P2", "P3", "P4"):
                        self.photo(photo)
                    self.hosts.on[endpoint] = self.nth(2, answer)
                    with patch.object(self.srv, "_sync_after_upload"):
                        reply = self.add("P1", "P2", "P3", "P4")
                    self.assertEqual(reply["added"], ["P1"])
                    self.assertEqual(self.codes(reply), {"P2": second, "P3": rest, "P4": rest})
                    closed = name in ("closed", "gone")
                    self.assertEqual(reply["code"], "album_unavailable" if closed else "shared_album_add_failed")
                    self.assertEqual(self.sql("SELECT can_post FROM albums"), [(int(not closed),)])
                    if closed:
                        names = [e["event"] for e in self.events()]
                        self.assertLess(names.index("albums_updated"), names.index("shared_album_added"))
                    self.assertEqual(self.sent_names(), ["P1.jpg", "P2.jpg"][:1 if endpoint == "webgetuploadurl" else 2])
                    self.assertEqual(len(self.hosts.endpoints("webgetuploadurl")), 2)
                    self.assertEqual(self.events("auth_state"), [])
                    self.assertNotIn("SECRET", self.err.getvalue())

    def test_a_job_that_does_not_end_in_time_is_not_confirmed_and_the_run_goes_on(self) -> None:
        self.photo("P1")
        self.photo("P2")
        self.hosts.jobs["P1.jpg"] = ["IN_PROGRESS"] * 9
        with patch.object(writing_mod, "SHARED_POST_WAIT_S", 0.0):
            reply = self.add("P1", "P2")
        self.assertEqual((reply["added"], self.codes(reply)), (["P2"], {"P1": "not_confirmed"}))
        self.assertEqual(self.sent_names(), ["P1.jpg", "P2.jpg"])

    def test_a_job_whose_status_says_nothing_ends_the_run(self) -> None:
        for name in ("P1", "P2", "P3"):
            self.photo(name)
        for name, wait, on in (("a new word", 120.0, lambda _: None), ("its own word", 120.0, lambda _: None),
                               ("never listed", 0.0, self.nth(2, (200, [])))):
            with self.subTest(name), patch.object(writing_mod, "SHARED_POST_WAIT_S", wait):
                self.forget()
                self.hosts.jobs["P2.jpg"] = {"a new word": ["PAUSED"], "its own word": ["UNKNOWN"]}.get(name, [])
                self.hosts.on["webuploadstatus"] = on
                reply = self.add("P1", "P2", "P3")
                self.assertEqual((reply["added"], self.codes(reply)),
                                 (["P1"], {"P2": "not_confirmed", "P3": "not_sent"}))
                self.assertEqual(self.sent_names(), ["P1.jpg", "P2.jpg"])

    def test_a_video_gets_more_time_than_a_photo(self) -> None:
        self.photo("P1")
        self.photo("V1", "v.mov", video=True)
        real, waits = writing_mod.wait_for_jobs, []
        with patch.object(writing_mod, "wait_for_jobs",
                          side_effect=lambda *a, **kw: waits.append(kw["timeout_s"]) or real(*a, **kw)):
            self.add("P1", "V1")
        self.assertEqual(waits, [120.0, 900.0])

    # --- Refused as a whole ----------------------------------------------------------------

    def refused(self, code: str, command: dict[str, Any]) -> None:
        self.forget()
        self.srv.handle_command({"cmd": "shared_album_add", "id": 9, "album_id": "MINE", "asset_ids": ["P1"], **command})
        self.assertEqual(self.events(), [{"event": "shared_album_added", "id": 9,
                                          "album_id": command.get("album_id", "MINE"), "ok": False, "code": code,
                                          "added": [], "failed": []}])
        self.assertEqual(self.hosts.shared, [])

    def test_a_bad_command_or_album_is_refused_without_a_request(self) -> None:
        self.photo("P1")
        self.hosts.stream("THEIRS", "subscribed", "0")
        self.list_albums()
        with self.srv.db._write() as cur:
            cur.execute("INSERT INTO albums (source_id, album_id, kind, title, can_post) VALUES"
                        " ('icloud', 'LIBRARY', 'album', 'Trip', 1)")
            cur.execute("INSERT INTO albums (source_id, album_id, kind, title, can_post, is_deleted) VALUES"
                        " ('icloud_shared', 'GONE', 'shared', 'Old', 1, 1)")
        for ids in ([], ["P"] * 501, [1], [""], "P1", None):
            with self.subTest(ids=str(ids)[:20]):
                self.refused("invalid_request", {"asset_ids": ids})
        self.refused("invalid_request", {"album_id": ""})
        self.refused("invalid_request", {"album_id": 5})
        for album in ("THEIRS", "LIBRARY", "GONE", "UNKNOWN"):
            with self.subTest(album=album):
                self.refused("album_unavailable", {"album_id": album})

    def test_without_the_capability_or_while_stopping_it_is_refused(self) -> None:
        self.photo("P1")
        self.srv._icloud_writes = False
        self.refused("writes_unavailable", {})
        self.srv._icloud_writes = True
        self.srv._stop_event.set()
        self.refused("write_busy", {})

    def test_one_runs_at_a_time_beside_an_album_add(self) -> None:
        self.photo("P1")
        asked, go_on = threading.Event(), threading.Event()
        self.hosts.on["webputasset"] = lambda _: asked.set() or (go_on.wait(20) and None)
        self.srv._album_add_busy = True  # an album_add under way: another list, another host
        self.send("P1")
        self.assertTrue(asked.wait(20))
        self.send("P1", request_id=8)
        (second,) = self.events("shared_album_added")
        self.assertEqual((second["id"], second["code"]), (8, "write_busy"))
        self.forget()
        go_on.set()
        self.assertEqual((self.reply()["id"], self.reply()["ok"]), (7, True))
        self.forget()
        self.assertTrue(self.add("P1")["ok"])  # and then the next may

    # --- The album changed since the listing -----------------------------------------------

    def test_an_album_that_takes_no_posts_any_more_gets_none(self) -> None:
        for name, change in (("closed", lambda: self.hosts.stream("MINE", "subscribed", "0")),
                             ("not from the web", lambda: self.hosts.stream("MINE", web="0")),
                             ("gone", self.hosts.streams.clear)):
            with self.subTest(name):
                self.hosts.stream("MINE")
                self.list_albums()
                self.assertTrue(self.srv.db.takes_posts("MINE"))
                self.photo("P1")
                self.forget()
                change()
                reply = self.add("P1")
                self.assertEqual((reply["code"], self.codes(reply)), ("album_unavailable", {"P1": "not_sent"}))
                self.assertEqual(self.hosts.endpoints(), ["webgetalbumslist"])
                self.assertEqual(self.sql("SELECT can_post FROM albums"), [(0,)])
                self.assertEqual(len(self.events("albums_updated")), 1)

    def test_a_listing_that_fails_sends_nothing(self) -> None:
        self.photo("P1")
        self.hosts.on["webgetalbumslist"] = lambda _: (500, {})
        self.assertEqual(self.codes(self.add("P1")), {"P1": "not_sent"})
        self.assertEqual(self.sql("SELECT can_post FROM albums"), [(1,)])

    # --- The end of a run ------------------------------------------------------------------

    def test_a_catalog_that_cannot_be_written_still_gets_an_answer(self) -> None:
        for name in ("stop_posts", "read_shared_album_again"):
            with self.subTest(name):
                self.doCleanups()
                self.setUp()
                self.photo("P1")
                self.photo("P2")
                settled: list[bool] = []
                self.srv._uploader.join(20)
                self.srv._on_settled = lambda: settled.append(self.srv.works_alone())
                self.srv._work_after_close = True
                self.hosts.on["webputasset"] = self.nth(2, (404, {}))
                self.hosts.on["upload"] = lambda _: self.srv.client_left(None) if self.srv._app_here else None
                with patch.object(self.srv.db, name, side_effect=sqlite3.OperationalError("database is locked")):
                    reply = self.add("P1", "P2")
                self.assertEqual((reply["code"], reply["added"], self.codes(reply)),
                                 ("album_unavailable", ["P1"], {"P2": "not_sent"}))
                self.assertEqual(settled, [False])
                self.assertIn("could not update the catalog: OperationalError", self.err.getvalue())

                self.hosts.on.clear()
                self.srv.handle_command({"cmd": "hello", "id": 2, "icloud_writes": True})
                self.list_albums()
                self.forget()
                self.assertTrue(self.add("P2")["ok"])

    def test_an_unclear_post_that_was_taken_shows(self) -> None:
        def taken(answer: Any) -> Callable[[Any], Any]:
            return lambda body: self.hosts._webputasset(body) and answer

        for name, endpoint, answer, syncs in (
                ("no answer", "webputasset", taken(requests.ReadTimeout("no answer")), True),
                ("busy", "webputasset", taken((503, {})), False),
                ("no word of the job", "webuploadstatus", lambda _: (500, {}), True),
                ("a new word", "webuploadstatus", lambda _: (200, [{"uploadjobid": "job-P1.jpg", "status": "PAUSED"}]),
                 False)):
            with self.subTest(name):
                self.doCleanups()
                self.setUp()
                self.photo("P1")
                # The listing lags: its change tag is still the one the catalog has.
                with patch.object(self.hosts, "_webgetalbumslist", return_value=self.hosts._webgetalbumslist(None)):
                    self.srv._sync_shared_albums(self.srv._shared_stream_lib)
                    self.assertEqual(self.sql("SELECT item_count, sync_tag FROM albums"), [(0, "ctag-0")])
                    self.hosts.on[endpoint] = answer
                    with patch.object(self.srv, "_sync_after_upload") as sync:
                        self.assertEqual(self.codes(self.add("P1")), {"P1": "not_confirmed"})
                    self.assertEqual(sync.called, syncs)
                    if syncs:  # what that has the next sync do
                        self.srv._sync_shared_albums(self.srv._shared_stream_lib)
                self.assertEqual(self.sql("SELECT asset_id FROM album_assets WHERE source_id = 'icloud_shared'"),
                                 [("S_P1.jpg",)])
                self.assertEqual(len(self.hosts.posts()), 1)

    # --- Stopping --------------------------------------------------------------------------

    def test_a_stop_while_a_post_is_processed_settles_that_one_and_sends_no_more(self) -> None:
        for name in ("P1", "P2", "P3"):
            self.photo(name)
        self.hosts.jobs["P1.jpg"] = ["IN_PROGRESS", "IN_PROGRESS"]
        self.hosts.on["webuploadstatus"] = lambda _: self.cancel()
        reply = self.add("P1", "P2", "P3")
        self.assertEqual((reply["ok"], reply["added"]), (False, ["P1"]))
        self.assertEqual(self.codes(reply), {"P2": "cancelled", "P3": "cancelled"})
        self.assertEqual(self.hosts.endpoints(*POST), POST + ["webuploadstatus"] * 2)
        self.assertEqual([e["done"] for e in self.events("shared_album_progress")], [0, 1])

    def test_a_stop_after_a_photo_settled_or_before_its_post_leaves_the_rest_out(self) -> None:
        for name in ("P1", "P2"):
            self.photo(name)
        real = self.srv._emit

        def after_the_first(payload: dict[str, Any], *args: Any) -> None:
            real(payload, *args)
            if payload.get("event") == "shared_album_progress" and payload["done"] == 1:
                self.cancel()

        with patch.object(self.srv, "_emit", after_the_first):
            reply = self.add("P1", "P2")
        self.assertEqual((reply["added"], self.codes(reply)), (["P1"], {"P2": "cancelled"}))
        self.assertEqual(self.sent_names(), ["P1.jpg"])

        for sent, endpoint in enumerate(("webgetuploadurl", "upload"), 1):  # before the request that posts
            with self.subTest(endpoint):
                self.forget()
                self.hosts.on = {endpoint: lambda _: self.cancel()}
                reply = self.add("P1", "P2")
                self.assertEqual(self.codes(reply), {"P1": "cancelled", "P2": "cancelled"})
                self.assertEqual(self.hosts.endpoints(*POST), POST[:sent])

    def test_a_stop_of_another_request_is_ignored(self) -> None:
        self.photo("P1")
        self.cancel()  # none runs
        self.hosts.on["webgetuploadurl"] = lambda _: self.cancel(6)
        self.assertTrue(self.add("P1")["ok"])
        self.cancel()  # over
        self.forget()
        self.hosts.on.clear()
        self.assertTrue(self.add("P1")["ok"])

    def test_a_stop_does_not_hide_that_a_post_is_unclear(self) -> None:
        self.photo("P1")
        self.photo("P2")
        self.hosts.on["webputasset"] = lambda _: self.cancel() or requests.ReadTimeout("no answer")
        self.assertEqual(self.codes(self.add("P1", "P2")), {"P1": "not_confirmed", "P2": "not_sent"})

    # --- The session and the switch --------------------------------------------------------

    def test_a_session_lost_midway_keeps_what_was_added_and_sends_nothing_more(self) -> None:
        for endpoint, sent in (("webgetuploadurl", 1), ("webputasset", 2), ("webuploadstatus", 2)):
            with self.subTest(endpoint):
                self.doCleanups()
                self.setUp()
                for name in ("P1", "P2", "P3"):
                    self.photo(name)
                self.hosts.on[endpoint] = self.nth(2, (401, {}))
                reply = self.add("P1", "P2", "P3")
                self.assertEqual(reply["added"], ["P1"])
                self.assertEqual(self.codes(reply), {"P2": "not_confirmed", "P3": "not_sent"})
                self.assertEqual(len(self.hosts.posts()), sent)
                self.assertEqual(self.hosts.endpoints("webgetassets"), [])  # nor is the refused session asked again
                self.assertEqual(self.events("auth_state")[-1]["state"], "session_expired")
                self.assertFalse(any(v for k, v in self.events("capabilities")[-1].items() if k != "event"))
                names = [e["event"] for e in self.events()]  # the UI gives a write up when the session ends
                self.assertLess(names.index("shared_album_added"), names.index("auth_state"))

    def test_a_lookup_icloud_fails_is_not_a_photo_without_a_file(self) -> None:
        """#720: an outage ends the run with what is left not sent; one failed lookup is asked again."""
        for name, failures, codes, added in (
                ("outage", 9, {"P1": "not_sent", "P2": "not_sent", "P3": "not_sent"}, []),
                ("once", 1, {}, ["P1", "P2", "P3"])):
            with self.subTest(name):
                self.doCleanups()
                self.setUp()
                for photo in ("P1", "P2", "P3"):
                    self.photo(photo, cached=False)
                self.hosts.failures["records/lookup"] = [(500, {"serverErrorCode": "INTERNAL_ERROR"})] * failures
                reply = self.add("P1", "P2", "P3")
                self.assertEqual((reply["added"], self.codes(reply)), (added, codes))
                if failures > 1:  # the first photo's two tries, then nothing more is asked
                    self.assertEqual(len(self.hosts.failures["records/lookup"]), failures - 2)
                    self.assertEqual(self.hosts.posts(), [])
                self.assertEqual(self.events("auth_state"), [])

    def test_a_lookup_that_fails_after_one_that_answered_leaves_the_run_going(self) -> None:
        """The second lookup of a photo whose file couldn't be had: iCloud answered the first."""
        self.photo("P1", cached=False)
        self.photo("P2", cached=False)
        del self.hosts.files["P1"]
        real, asked = self.srv._lookup_live_asset, []

        def lookup(asset_id: str, **options: Any) -> Any:
            asked.append(asset_id)
            if asked == ["P1", "P1"]:
                raise requests.ConnectionError("gone")
            return real(asset_id, **options)
        with patch.object(self.srv, "_lookup_live_asset", side_effect=lookup):
            reply = self.add("P1", "P2")
        self.assertEqual((reply["added"], self.codes(reply)), (["P2"], {"P1": "no_file"}))
        self.assertEqual(asked[:3], ["P1", "P1", "P2"])  # then the post, read back

    def test_a_session_refused_by_the_listing_or_a_download_sends_nothing(self) -> None:
        for where in ("listing", "download"):
            with self.subTest(where):
                self.doCleanups()
                self.setUp()
                self.photo("P1", cached=False)
                if where == "listing":
                    self.hosts.on["webgetalbumslist"] = lambda _: (401, {})
                else:
                    self.hosts.failures["records/lookup"] = [(401, {"serverErrorCode": "AUTHENTICATION_FAILED"})] * 2
                self.assertEqual(self.codes(self.add("P1")), {"P1": "not_sent"})
                self.assertEqual(self.hosts.posts(), [])
                self.assertEqual(self.events("auth_state")[-1]["state"], "session_expired")

    def test_writes_switched_off_another_session_or_a_stop_of_the_sidecar_end_the_run(self) -> None:
        def switch_off() -> None:
            self.srv._icloud_writes = False

        def another_session() -> None:
            self.srv._api = SimpleNamespace(photos=self.hosts.photos)

        for name, end in (("switch", switch_off), ("session", another_session),
                          ("sidecar", lambda: self.srv._stop_event.set())):
            with self.subTest(name):
                self.doCleanups()
                self.setUp()
                self.photo("P1")
                self.photo("P2")
                self.hosts.on["upload"] = lambda _, end=end: end()
                self.assertEqual(self.codes(self.add("P1", "P2")), {"P1": "not_sent", "P2": "not_sent"})
                self.assertEqual(self.hosts.posts(), [])

    # --- After the window has closed -------------------------------------------------------

    def close_during_a_post(self, *, work_after_close: bool = True, goes_on: bool = True) -> list[bool]:
        """Post P1 and P2, and have the app leave while P1's post is out. Returns what
        works_alone() said each time the server heard that something had ended."""
        settled: list[bool] = []
        self.srv._uploader.join(20)  # its look at the empty queue, since hello, ends with a call too
        self.srv._on_settled = lambda: settled.append(self.srv.works_alone())
        self.srv._work_after_close = work_after_close
        self.photo("P1")
        self.photo("P2")

        def leave(_: Any) -> None:
            del self.hosts.on["webputasset"]
            self.assertIs(self.srv.works_alone(), goes_on)  # with the app here: what would go on without it
            self.srv.client_left(None)
            self.assertIs(self.srv.works_alone(), goes_on)
            self.assertTrue(self.srv.report()["posting"])

        self.hosts.on["webputasset"] = leave
        self.send("P1", "P2")
        return settled

    def test_a_run_goes_on_without_the_app_and_then_the_server_rests(self) -> None:
        settled = self.close_during_a_post()
        self.assertEqual(self.reply()["added"], ["P1", "P2"])
        self.assertEqual(self.sql("SELECT item_count FROM albums"), [(2,)])
        self.assertEqual(settled, [False])
        self.assertFalse(self.srv.report()["posting"])
        self.assertIn("Chitra has closed; its sync, uploads and Shared Album posts go on", self.err.getvalue())
        self.assertIn("Nothing is left to do until Chitra is open", self.err.getvalue())

    def test_the_sync_that_a_run_leaves_is_waited_for_too(self) -> None:
        go_on = threading.Event()

        def sync(_mode: str) -> None:
            self.srv._sync_session = self.srv._current_session()  # as the real one, or it is run again
            go_on.wait(20)

        with patch.object(self.srv, "_run_sync", sync):
            self.hosts.on["webgetassets"] = lambda _: (500, {})
            settled = self.close_during_a_post()
            self.assertTrue(self.reply()["ok"])
            self.assertEqual(settled, [True])
            go_on.set()
            self.srv._sync_thread.join(20)
        self.assertEqual(settled, [True, False])

    def test_a_run_whose_session_ends_without_the_app_lets_the_server_rest(self) -> None:
        self.hosts.on["webuploadstatus"] = lambda _: (401, {})
        settled = self.close_during_a_post()
        self.assertEqual(self.codes(self.reply()), {"P1": "not_confirmed", "P2": "not_sent"})
        self.assertTrue(settled)
        self.assertFalse(any(settled))
        self.assertEqual(self.srv.db.db_path.with_name("sign-in-needed").read_text(), "session_expired")

    def test_when_nothing_is_to_go_on_only_the_post_that_is_out_is_settled(self) -> None:
        """The server may stay all the same, for a guest."""
        for name in ("switched off", "paused"):
            with self.subTest(name):
                self.doCleanups()
                self.setUp()
                if name == "paused":
                    self.srv.handle_command({"cmd": "work_after_close", "on": True})
                    self.srv.handle_command({"cmd": "sync_stop"})
                self.hosts.jobs["P1.jpg"] = ["IN_PROGRESS"]
                self.close_during_a_post(work_after_close=name == "paused", goes_on=False)
                reply = self.reply()
                self.assertEqual((reply["added"], self.codes(reply)), (["P1"], {"P2": "not_sent"}))
                self.assertEqual(self.sent_names(), ["P1.jpg"])
                self.assertNotIn("go on", self.err.getvalue())

    # --- Capability and catalog ------------------------------------------------------------

    def test_the_capability_needs_the_switch_the_session_and_shared_albums(self) -> None:
        library = self.srv._shared_stream_lib
        for writes in (True, False):
            for signed_in in (True, False):
                for shared in (library, None):
                    with self.subTest(writes=writes, signed_in=signed_in, shared=shared is not None):
                        self.srv._icloud_writes = writes
                        (self.srv._auth_ready.set if signed_in else self.srv._auth_ready.clear)()
                        self.srv._shared_stream_lib = shared
                        self.assertIs(self.srv.capabilities()["canSharedAlbums"],
                                      writes and signed_in and shared is not None)
        self.assertEqual(self.hosts.shared, [])

    def test_opening_the_libraries_announces_the_capability(self) -> None:
        for shared in (None, self.srv._shared_stream_lib):
            with self.subTest(shared=shared is not None):
                self.srv._shared_stream_lib = None
                self.srv._libraries.clear()
                self.hosts.photos._shared_library = shared
                self.forget()
                self.srv._ensure_libraries()
                self.assertIs(self.events("capabilities")[-1]["canSharedAlbums"], shared is not None)

    def test_every_listing_says_which_albums_take_posts(self) -> None:
        def can_post() -> dict[str, int]:
            return dict(self.sql("SELECT album_id, can_post FROM albums"))

        self.hosts.stream("OPEN", "subscribed", "1")
        self.hosts.stream("CLOSED", "subscribed", "0")
        self.hosts.stream("PHONES", web="0")
        self.srv._sync_shared_albums(self.srv._shared_stream_lib)
        self.assertEqual(can_post(), {"MINE": 1, "OPEN": 1, "CLOSED": 0, "PHONES": 0})

        self.hosts.streams["OPEN"]["contributions"] = "0"
        self.hosts.streams["CLOSED"]["contributions"] = "1"
        self.forget()
        self.srv._sync_shared_albums(self.srv._shared_stream_lib)
        self.assertEqual(can_post(), {"MINE": 1, "OPEN": 0, "CLOSED": 1, "PHONES": 0})
        self.assertEqual(self.hosts.endpoints(), ["webgetalbumslist"])  # no members read: nothing else changed
        self.assertEqual(len(self.events("albums_updated")), 1)
        self.forget()
        revision = self.sql("SELECT revision FROM catalog_revision")
        self.srv._sync_shared_albums(self.srv._shared_stream_lib)
        self.assertEqual(self.events("albums_updated"), [])
        self.assertEqual(self.sql("SELECT revision FROM catalog_revision"), revision)  # the app reads nothing again

    def test_stalled_shared_album_listing_before_post_times_out_cleanly(self) -> None:
        from chitra_sync import sessionguard
        from test_timeouts import BOUND_SEC, SHORT_TIMEOUT, StallingHost

        self.photo("P1")
        host = StallingHost()
        self.addCleanup(host.close)
        api = SimpleNamespace(session=self.hosts.photos.session, photos=self.hosts.photos)
        with patch.object(sessionguard, "DEFAULT_TIMEOUT", SHORT_TIMEOUT):
            guard = self.srv._claim_session(api)
            self.assertIsNotNone(guard)
            self.srv._api, self.srv._api_guard = api, guard
        self.srv._shared_stream_lib = PhotoStreamLibrary(self.hosts.photos, f"{host.base_url}/webgetalbumslist")

        self.srv.handle_command({"cmd": "shared_album_add", "id": 42, "album_id": "MINE", "asset_ids": ["P1"]})
        done = threading.Event()
        def wait_reply() -> None:
            while not self.events("shared_album_added") and not done.is_set():
                done.wait(0.02)
        t = threading.Thread(target=wait_reply, daemon=True)
        t.start()
        t.join(timeout=BOUND_SEC)
        done.set()
        replies = self.events("shared_album_added")
        self.assertTrue(replies, "shared_album_add stalled instead of timing out")
        reply = replies[-1]
        self.assertTrue(host.accepted.is_set())
        self.assertFalse(reply["ok"])
        self.assertEqual(reply["code"], "shared_album_add_failed")
        self.assertEqual(reply["added"], [])
        self.assertEqual(reply["failed"], [{"asset_id": "P1", "code": "not_sent"}])
        self.assertEqual(self.hosts.posts(), [])
        self.assertTrue(self.srv._auth_ready.is_set())

    def test_stalled_shared_album_readback_after_post_times_out_without_reposting(self) -> None:
        from chitra_sync import sessionguard
        from test_timeouts import BOUND_SEC, SHORT_TIMEOUT, StallingHost

        self.photo("P1")
        host = StallingHost()
        self.addCleanup(host.close)
        api = SimpleNamespace(session=self.hosts.photos.session, photos=self.hosts.photos)
        with patch.object(sessionguard, "DEFAULT_TIMEOUT", SHORT_TIMEOUT):
            guard = self.srv._claim_session(api)
            self.assertIsNotNone(guard)
            self.srv._api, self.srv._api_guard = api, guard

        calls = 0
        real_list = self.srv._list_shared_albums

        def list_then_stall(shared_lib: Any) -> list[Any] | None:
            nonlocal calls
            calls += 1
            if calls == 1:
                return real_list(shared_lib)
            return real_list(PhotoStreamLibrary(self.hosts.photos, f"{host.base_url}/webgetalbumslist"))

        with patch.object(self.srv, "_list_shared_albums", list_then_stall), \
                patch.object(self.srv, "_sync_after_upload"):
            self.srv.handle_command({"cmd": "shared_album_add", "id": 43, "album_id": "MINE", "asset_ids": ["P1"]})
            done = threading.Event()
            def wait_reply() -> None:
                while not self.events("shared_album_added") and not done.is_set():
                    done.wait(0.02)
            t = threading.Thread(target=wait_reply, daemon=True)
            t.start()
            t.join(timeout=BOUND_SEC)
            done.set()

        replies = self.events("shared_album_added")
        self.assertTrue(replies, "shared_album_add readback stalled instead of timing out")
        reply = replies[-1]
        self.assertTrue(host.accepted.is_set())
        self.assertTrue(reply["ok"])
        self.assertEqual(reply["added"], ["P1"])
        self.assertEqual(reply["failed"], [])
        self.assertEqual(len(self.hosts.posts()), 1)
        self.assertTrue(self.srv._auth_ready.is_set())


if __name__ == "__main__":
    unittest.main()
