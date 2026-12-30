"""Taking posts out of a Shared Album (#669): the sidecar's `shared_album_remove`, and which posts the
catalog says the user may take out, with the real ``shared_album_writes`` and pyicloud under it.
Only the hosts are fake."""

import contextlib
import io
import sqlite3
import tempfile
import threading
import unittest
from pathlib import Path
from types import SimpleNamespace
from typing import Any
from unittest.mock import patch

import requests

from chitra_sync.server import SyncServer
from test_server import _parse_events
from test_shared_album_add import Hosts


class SharedAlbumRemoveTests(unittest.TestCase):
    def setUp(self) -> None:
        """MINE is the user's own album. THEIRS is someone else's, where the user (ME) posted some."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.hosts = Hosts(str(self.root / "cookies"))
        self.hosts.stream("MINE")
        self.hosts.stream("THEIRS", "subscribed", "1")
        self.post("MINE", "ME", "a", "b")
        self.post("MINE", "FRIEND", "c")
        self.post("THEIRS", "ME", "m", "n")
        self.post("THEIRS", "FRIEND", "x", "y")
        self.start_sidecar()
        self.sync()
        self.forget()

    # --- Helpers ---------------------------------------------------------------------------

    def start_sidecar(self) -> None:
        self.out, self.err = io.StringIO(), io.StringIO()
        self.srv = SyncServer(db_path=self.root / "catalog.db", cache_dir=self.root / "cache",
                              session_dir=self.root / "session", out_stream=self.out, err_stream=self.err)
        self.addCleanup(self.srv.shutdown)
        self.srv.db.claim_library("", "synthetic")
        self.srv._api = SimpleNamespace(photos=self.hosts.photos)
        self.srv._auth_ready.set()
        self.srv.handle_command({"cmd": "hello", "id": 1, "icloud_writes": True})
        self.srv._ensure_libraries()

    def post(self, album: str, who: str, *names: str) -> None:
        self.hosts.streams[album]["posts"] += names
        self.hosts.posted_by.update(dict.fromkeys(names, who))

    def sync(self) -> None:
        """What a sync does about Shared Albums."""
        self.srv._sync_session = self.srv._current_session()
        self.srv._sync_shared_albums(self.srv._shared_stream_lib)

    def forget(self) -> None:
        self.hosts.shared.clear()
        self.out.seek(0)
        self.out.truncate()

    def events(self, *names: str) -> list[dict[str, Any]]:
        """What was said, the covers' downloads aside."""
        return [e for e in _parse_events(self.out) if (e.get("event") in names if names else
                                                       not e["event"].startswith("asset_"))]

    def catalog(self) -> dict[str, dict[str, int]]:
        """Each Shared Album's posts, by name, with whether the user may take them out."""
        with self.srv.db._lock:
            found: dict[str, dict[str, int]] = {}
            for album, asset, mine in self.srv.db._conn.execute(
                    "SELECT album_id, substr(asset_id, 3), can_remove FROM album_assets"
                    " WHERE source_id = 'icloud_shared' ORDER BY album_id, asset_id"):
                found.setdefault(album, {})[asset] = mine
            return found

    def tags(self) -> dict[str, str]:
        return self.srv.db.get_album_sync_tags("icloud_shared")

    def start(self, album: Any, *names: str, request_id: int = 7) -> None:
        self.srv.handle_command({"cmd": "shared_album_remove", "id": request_id, "album_id": album,
                                 "asset_ids": [f"S_{name}" for name in names]})

    def remove(self, album: str, *names: str) -> dict[str, Any]:
        self.start(album, *names)
        self.srv._shared_album_remove_thread.join(20)
        (reply,) = self.events("shared_album_removed")
        return reply

    def codes(self, reply: dict[str, Any]) -> dict[str, str]:
        return {f["asset_id"][2:]: f["code"] for f in reply["failed"]}

    def sent(self) -> list[Any]:
        return [body for endpoint, body in self.hosts.shared if endpoint == "deleteassets"]

    # --- What is deleted -------------------------------------------------------------------

    def test_the_owner_may_take_out_any_post_and_the_answer_comes_last(self) -> None:
        reply = self.remove("MINE", "c", "a", "c")
        self.assertEqual(reply, {"event": "shared_album_removed", "id": 7, "album_id": "MINE", "ok": True,
                                 "removed": ["S_c", "S_a"], "failed": []})
        self.assertEqual(self.sent(), [{"albumguid": "MINE", "assets": ["S_c", "S_a"]}])
        self.assertEqual(self.hosts.streams["MINE"]["posts"], ["b"])
        self.assertEqual(self.catalog(), {"MINE": {"b": 1}, "THEIRS": {"m": 1, "n": 1, "x": 0, "y": 0}})
        with self.srv.db._lock:
            row = tuple(self.srv.db._conn.execute(
                "SELECT item_count, cover_asset_id FROM albums WHERE album_id = 'MINE'").fetchone())
        self.assertEqual(row, (1, "S_b"))
        self.assertEqual([e["event"] for e in self.events()], ["albums_updated", "shared_album_removed"])

    def test_other_peoples_posts_are_never_sent(self) -> None:
        reply = self.remove("THEIRS", "x", "m", "unknown", "a")  # a is the user's, in another album
        self.assertEqual((reply["ok"], reply["code"], reply["removed"]),
                         (False, "shared_album_remove_failed", ["S_m"]))
        self.assertEqual(self.codes(reply), {"x": "not_yours", "unknown": "not_yours", "a": "not_yours"})
        self.assertEqual(self.sent(), [{"albumguid": "THEIRS", "assets": ["S_m"]}])
        self.assertEqual(self.hosts.streams["THEIRS"]["posts"], ["n", "x", "y"])
        self.assertEqual(self.catalog()["THEIRS"], {"n": 1, "x": 0, "y": 0})

        self.forget()
        self.assertEqual(self.codes(self.remove("THEIRS", "x", "y")), {"x": "not_yours", "y": "not_yours"})
        self.assertEqual(self.hosts.shared, [])  # not even a listing

    def test_a_bad_command_or_album_is_refused_without_a_request(self) -> None:
        with self.srv.db._write() as cur:
            cur.execute("INSERT INTO albums (source_id, album_id, kind, title, is_deleted) VALUES"
                        " ('icloud', 'LIBRARY', 'album', 'Trip', 0), ('icloud_shared', 'GONE', 'shared', 'Old', 1)")

        def refused(code: str, **command: Any) -> None:
            with self.subTest(code=code, command=str(command)[:50]):
                self.forget()
                command = {"album_id": "MINE", "asset_ids": ["S_a"], **command}
                self.srv.handle_command({"cmd": "shared_album_remove", "id": 9, **command})
                self.assertEqual(self.events(), [{"event": "shared_album_removed", "id": 9, "ok": False, "code": code,
                                                  "album_id": command["album_id"], "removed": [], "failed": []}])
                self.assertEqual(self.hosts.shared, [])

        for ids in ([], ["P"] * 501, [1], [""], "S_a", None):
            refused("invalid_request", asset_ids=ids)
        for album in ("", 5, None):
            refused("invalid_request", album_id=album)
        for album in ("LIBRARY", "GONE", "UNKNOWN"):
            refused("album_unavailable", album_id=album)
        self.srv._icloud_writes = False
        refused("writes_unavailable")
        self.srv._icloud_writes = True
        with patch.object(threading.Thread, "start", side_effect=RuntimeError("can't start new thread")):
            with self.assertRaises(RuntimeError):  # which the hub answers as command_failed
                self.start("MINE", "a")
        self.forget()
        self.assertTrue(self.remove("MINE", "a")["ok"])  # the next is no write_busy

    def test_a_session_refused_before_the_first_request_is_asked_nothing(self) -> None:
        removable = self.srv.db.removable_posts
        with patch.object(self.srv.db, "removable_posts",
                          lambda *args: self.srv._auth_ready.clear() or removable(*args)):
            self.assertEqual(self.remove("MINE", "a")["failed"], [{"asset_id": "S_a", "code": "not_confirmed"}])
        self.assertEqual(self.hosts.shared, [])

    def test_one_runs_at_a_time_beside_a_post_and_an_album_add(self) -> None:
        asked, go_on = threading.Event(), threading.Event()
        self.addCleanup(go_on.set)
        self.hosts.on["deleteassets"] = lambda _: asked.set() or (go_on.wait(20) and None)
        self.srv._album_add_busy = True
        self.srv._shared_album_add = (3, threading.Event())
        self.start("MINE", "a")
        self.assertTrue(asked.wait(20))
        self.start("MINE", "b", request_id=8)
        (second,) = self.events("shared_album_removed")
        self.assertEqual((second["id"], second["code"]), (8, "write_busy"))
        self.forget()
        go_on.set()
        self.srv._shared_album_remove_thread.join(20)
        (first,) = self.events("shared_album_removed")
        self.assertEqual((first["id"], first["ok"]), (7, True))

    def test_an_album_that_is_gone_gets_nothing(self) -> None:
        del self.hosts.streams["MINE"]
        reply = self.remove("MINE", "a")
        self.assertEqual((reply["ok"], reply["code"], reply["removed"], reply["failed"]),
                         (False, "album_unavailable", [], []))
        self.assertEqual(self.hosts.endpoints(), ["webgetalbumslist"])

    # --- Refusals and unclear answers ------------------------------------------------------

    def test_a_clear_refusal_changes_nothing_and_has_the_album_read_again(self) -> None:
        before = self.catalog()
        self.hosts.on["deleteassets"] = lambda _: (403, {})
        self.assertEqual(self.codes(self.remove("MINE", "a", "b")), {"a": "refused", "b": "refused"})
        self.assertEqual(len(self.sent()), 1)
        self.assertEqual(self.catalog(), before)
        self.assertEqual(self.tags()["MINE"], "")

        self.forget()
        self.hosts.on["deleteassets"] = lambda body: (200, [
            {"assetguid": guid, "success": "0" if guid == "S_a" else "1"} for guid in body["assets"]])
        reply = self.remove("MINE", "a", "b")
        self.assertEqual((reply["removed"], self.codes(reply)), (["S_b"], {"a": "refused"}))

    def test_an_unclear_answer_ends_the_run_and_the_next_sync_settles_it(self) -> None:
        names = [f"p{n:03}" for n in range(150)]
        for name, answer in (("no answer", requests.ReadTimeout("no answer")), ("server error", (500, {})),
                             ("busy", (503, {})), ("left out", (200, [])), ("junk", (200, {}))):
            for taken in (True, False):
                with self.subTest(name, taken=taken):
                    self.doCleanups()
                    self.setUp()
                    self.post("MINE", "ME", *names)
                    self.sync()
                    self.forget()
                    batches: list[int] = []

                    def second_unclear(body: Any) -> Any:
                        batches.append(len(body["assets"]))
                        if len(batches) == 1:
                            return None
                        if taken:
                            self.hosts._deleteassets(body)
                        return answer
                    self.hosts.on["deleteassets"] = second_unclear
                    reply = self.remove("MINE", *names)
                    self.assertEqual(batches, [100, 50])
                    self.assertEqual(reply["removed"], [f"S_{n}" for n in names[:100]])
                    self.assertEqual(self.codes(reply), dict.fromkeys(names[100:], "not_confirmed"))
                    self.assertEqual(sorted(self.catalog()["MINE"]), ["a", "b", "c", *names[100:]])
                    self.sync()
                    self.assertEqual(sorted(self.catalog()["MINE"]), ["a", "b", "c", *([] if taken else names[100:])])

    def test_an_unclear_first_batch_sends_no_other(self) -> None:
        names = [f"p{n:03}" for n in range(150)]
        self.post("MINE", "ME", *names)
        self.sync()
        self.hosts.on["deleteassets"] = lambda _: requests.ReadTimeout("no answer")
        self.assertEqual(self.codes(self.remove("MINE", *names)), dict.fromkeys(names, "not_confirmed"))
        self.assertEqual(len(self.sent()), 1)

    def test_a_listing_that_fails_deletes_nothing(self) -> None:
        self.hosts.on["webgetalbumslist"] = lambda _: (500, {})
        self.assertEqual(self.codes(self.remove("THEIRS", "m", "x")), {"m": "not_confirmed", "x": "not_yours"})
        self.assertEqual(self.sent(), [])

    def test_a_lost_session_ends_after_the_answer(self) -> None:
        for endpoint in ("webgetalbumslist", "deleteassets"):
            with self.subTest(endpoint):
                self.doCleanups()
                self.setUp()
                self.hosts.on[endpoint] = lambda _: (401, {})
                self.assertEqual(self.codes(self.remove("MINE", "a")), {"a": "not_confirmed"})
                names = [e["event"] for e in self.events()]
                self.assertLess(names.index("shared_album_removed"), names.index("auth_state"))
                self.assertEqual(self.events("auth_state")[-1]["state"], "session_expired")

    def test_signing_out_during_a_removal_leaves_the_catalog_alone(self) -> None:
        self.post("MINE", "ME", *(f"p{n:03}" for n in range(150)))
        self.sync()
        self.forget()
        before = self.catalog()
        asked, go_on = threading.Event(), threading.Event()
        self.addCleanup(go_on.set)
        self.hosts.on["deleteassets"] = lambda _: asked.set() or (go_on.wait(20) and None)
        old = self.srv
        self.start("MINE", *(f"p{n:03}" for n in range(150)))
        self.assertTrue(asked.wait(20))
        self.srv = old.handle_command({"cmd": "sign_out", "id": 7})
        self.addCleanup(self.srv.shutdown)
        go_on.set()
        old._shared_album_remove_thread.join(20)
        self.assertFalse(old._shared_album_remove_busy)
        self.assertEqual(len(self.sent()), 1)
        self.assertEqual(self.events("shared_album_removed"), [])
        self.assertEqual(self.catalog(), before)

    # --- Beside a sync ---------------------------------------------------------------------

    def test_a_crawl_under_way_does_not_bring_a_post_back(self) -> None:
        self.srv.db.read_shared_album_again("MINE")
        removed: list[dict[str, Any]] = []

        def removed_meanwhile(body: Any) -> Any:
            page = self.hosts._webgetassets(body)  # which still has it
            if not removed and body["albumguid"] == "MINE":
                self.assertIn("S_a", [r["recordName"] for r in page["records"]])
                removed.append(self.remove("MINE", "a"))
            return 200, page
        self.hosts.on["webgetassets"] = removed_meanwhile
        self.sync()
        self.assertTrue(removed and removed[0]["ok"])
        self.assertEqual(self.catalog()["MINE"], {"b": 1, "c": 1})
        self.sync()
        self.assertEqual(self.catalog()["MINE"], {"b": 1, "c": 1})

    def test_a_removed_post_is_gone_from_the_shared_albums_as_a_whole_also_after_a_restart(self) -> None:
        def live() -> set[str]:
            """What Shared Albums under Sources shows: posts, whatever album they are in."""
            with self.srv.db._lock:
                return {r[0][2:] for r in self.srv.db._conn.execute(
                    "SELECT asset_id FROM assets WHERE source_id = 'icloud_shared' AND is_deleted = 0")}

        everything = live()
        self.assertIn("a", everything)
        self.assertTrue(self.remove("MINE", "a")["ok"])
        self.assertEqual(live(), everything - {"a"})
        self.srv.shutdown()
        self.start_sidecar()
        self.post("MINE", "ME", "a", "d")  # a listing that lags the removal, read for a new post
        self.sync()
        self.assertEqual(self.catalog()["MINE"], {"b": 1, "c": 1, "d": 1})
        self.assertEqual(live(), everything - {"a"} | {"d"})

    def test_a_post_removed_just_before_a_crawl_stores_it_stays_gone(self) -> None:
        self.srv.db.read_shared_album_again("MINE")
        store = self.srv._upsert_asset_batch
        removed: list[dict[str, Any]] = []

        def removed_first(rows: Any, **kwargs: Any) -> Any:
            if not removed and any(row.asset_id == "S_a" for row in rows):
                removed.append(self.remove("MINE", "a"))
            return store(rows, **kwargs)
        with patch.object(self.srv, "_upsert_asset_batch", removed_first):
            self.sync()
        self.assertTrue(removed and removed[0]["ok"])
        self.assertEqual(self.catalog()["MINE"], {"b": 1, "c": 1})
        with self.srv.db._lock:
            self.assertEqual(self.srv.db._conn.execute(
                "SELECT is_deleted FROM assets WHERE source_id = 'icloud_shared' AND asset_id = 'S_a'").fetchone()[0], 1)

    # --- Which posts the user may take out -------------------------------------------------

    def test_who_the_user_is_is_asked_once_a_session_and_only_for_an_album_to_read(self) -> None:
        def asked() -> int:
            """The requests to the albums' listing beside the sync's own."""
            return len(self.hosts.endpoints("webgetalbumslist")) - 1

        self.hosts.stream("THEIRS2", "subscribed")
        self.post("THEIRS2", "ME", "z")
        self.sync()  # the first sync asked
        self.assertEqual((asked(), self.catalog()["THEIRS2"]), (0, {"z": 1}))

        self.start_sidecar()
        for change, expected in ((lambda: None, 0), (lambda: self.post("MINE", "ME", "d"), 0),
                                 (lambda: [self.post(a, "FRIEND", f"new-{a}") for a in ("THEIRS", "THEIRS2")], 1),
                                 (lambda: self.post("THEIRS", "ME", "o"), 0)):
            self.forget()
            change()
            self.sync()
            self.assertEqual(asked(), expected)
        self.assertEqual(self.catalog()["THEIRS"], {"m": 1, "n": 1, "o": 1, "x": 0, "y": 0, "new-THEIRS": 0})

    def ask_fails(self, answer: Any) -> None:
        """The sync's own listing is answered, and the question who the user is gets this."""
        asked: list[int] = []
        self.hosts.on["webgetalbumslist"] = lambda _: asked.append(1) or (answer if len(asked) == 2 else None)

    def test_a_question_that_fails_keeps_the_posts_and_reads_the_album_again(self) -> None:
        self.start_sidecar()
        self.srv.db.read_shared_album_again("THEIRS")
        self.ask_fails((500, {}))
        self.sync()
        self.assertEqual(self.catalog()["THEIRS"], {"m": 0, "n": 0, "x": 0, "y": 0})
        self.assertEqual(self.tags(), {"MINE": "ctag-3", "THEIRS": ""})
        self.assertEqual(self.events("auth_state"), [])
        self.sync()
        self.assertEqual(self.catalog()["THEIRS"], {"m": 1, "n": 1, "x": 0, "y": 0})
        self.assertEqual(self.tags()["THEIRS"], "ctag-4")

    def test_a_question_that_a_lost_session_answers_ends_the_session(self) -> None:
        self.start_sidecar()
        self.srv.db.read_shared_album_again("THEIRS")
        self.ask_fails((401, {}))
        self.sync()
        self.assertEqual(self.events("auth_state")[-1]["state"], "session_expired")
        self.assertEqual(self.catalog()["THEIRS"], {"m": 1, "n": 1, "x": 0, "y": 0})  # as it was
        self.assertEqual(self.tags()["THEIRS"], "")

    def test_an_answer_that_does_not_say_who_the_user_is_makes_no_post_theirs(self) -> None:
        self.start_sidecar()
        self.post("THEIRS", "", "nobody's")
        self.ask_fails((200, {"albums": []}))
        self.sync()
        self.assertEqual(set(self.catalog()["THEIRS"].values()), {0})
        self.assertEqual(self.tags()["THEIRS"], "ctag-5")  # or every sync would read the album again

    def test_an_upgraded_catalog_reads_each_shared_album_once_and_keeps_its_posts_until_then(self) -> None:
        self.srv.shutdown()
        with contextlib.closing(sqlite3.connect(self.root / "catalog.db")) as db, db:
            db.execute("DROP TABLE library_members")  # 028
            db.execute("DROP TABLE asset_contributors")
            for column in ("contributors_backfilled", "contributors_backfill_rowid", "members_read"):
                db.execute(f"ALTER TABLE sync_zones DROP COLUMN {column}")
            db.execute("ALTER TABLE assets DROP COLUMN edited_thumb_checksum")  # 027
            db.execute("ALTER TABLE sync_zones DROP COLUMN edits_backfilled")
            db.execute("ALTER TABLE sync_zones DROP COLUMN edits_backfill_rowid")
            for (trigger,) in db.execute("SELECT name FROM sqlite_master WHERE type = 'trigger'").fetchall():
                db.execute(f"DROP TRIGGER {trigger}")  # 026
            db.execute("DROP TABLE catalog_revision")
            db.execute("DROP TABLE shared_posts_waiting")  # 025
            db.execute("ALTER TABLE upload_queue DROP COLUMN post_album_id")
            db.execute("ALTER TABLE album_assets DROP COLUMN can_remove")  # 024
            db.execute("DROP TABLE album_removals")
            db.execute("PRAGMA user_version = 23")
        self.start_sidecar()
        self.assertEqual(self.catalog(), {"MINE": {"a": 0, "b": 0, "c": 0}, "THEIRS": {"m": 0, "n": 0, "x": 0, "y": 0}})
        for reads in (2, 0):
            self.forget()
            self.sync()
            self.assertEqual(len(self.hosts.endpoints("webgetassets")), reads)
            self.assertEqual(self.catalog(), {"MINE": {"a": 1, "b": 1, "c": 1},
                                              "THEIRS": {"m": 1, "n": 1, "x": 0, "y": 0}})


if __name__ == "__main__":
    unittest.main()
