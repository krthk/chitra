"""Who added the photos of a Shared Library (asset_contributors and library_members, migration 028, #43):
the ``contributors`` of a CPLAsset record, the names in the zone's share record, and the one-off pass
for libraries synced before. How passes share the sync thread is in test_backfills.py."""

from __future__ import annotations

import contextlib
import sqlite3
import tempfile
import unittest
from pathlib import Path
from typing import Any
from unittest.mock import patch

from fake_cloudkit import Fault, FakeZone, _FakeClient
from pyicloud.services.photos.exceptions import PhotosApiError, PhotosAuthError, PhotosRateLimited
from scale_harness import EventSink, make_server

from chitra_sync import db as db_mod
from chitra_sync import reading as reading_mod
from chitra_sync import records as records_mod

ADA, BO, EVE = "_ada", "_bo", "_eve"  # Eve is in no share record
MEMBERS = {ADA: ("Ada", "Example"), BO: ("Bo", None)}
SHARED = "SharedSync-1A2B"


class ContributorsTests(unittest.TestCase):
    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.tmp = Path(folder.name)
        self.personal = FakeZone(count=3)
        self.shared = self.shared_zone(6)
        self.shared.contributors = {0: [ADA], 1: [BO], 2: [BO, ADA], 3: [EVE], 4: [ADA, EVE]}  # and 5: nobody
        self.shared.set_share(MEMBERS, me=BO)
        self.log = ""

    @staticmethod
    def shared_zone(count: int) -> FakeZone:
        return FakeZone(SHARED, count=count, prefix="S")

    def sync(self, *zones: FakeZone, mode: str = "incremental") -> EventSink:
        srv, sink, _ = make_server(self.tmp, list(zones or (self.personal, self.shared)))
        try:
            with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
                srv._run_sync(mode)
            self.log += srv._err.getvalue()
        finally:
            srv.shutdown()
        return sink

    def sql(self, sql: str, *args: Any) -> list[tuple]:
        with contextlib.closing(sqlite3.connect(self.tmp / "catalog.db")) as conn, conn:
            return conn.execute(sql, args).fetchall()

    def users(self) -> dict[str, set[str]]:
        """asset id -> the users stored as having added it."""
        found: dict[str, set[str]] = {}
        for asset_id, user in self.sql("SELECT a.asset_id, m.user_id FROM asset_contributors c"
                                       " LEFT JOIN assets a ON a.rowid = c.asset_row"
                                       " LEFT JOIN library_members m USING (member)"):
            found.setdefault(asset_id, set()).add(user)
        return found

    def remote(self, zone: FakeZone | None = None) -> dict[str, set[str]]:
        zone = zone or self.shared
        return {zone.asset_name(k): set(users) for k, users in zone.contributors.items() if zone.exists(k)}

    def members(self) -> dict[str, tuple[str, str, int]]:
        return {r[0]: r[1:] for r in self.sql("SELECT user_id, given_name, family_name, is_me FROM library_members")}

    def state(self, zone: str = SHARED) -> tuple[int, int, int]:
        return self.sql("SELECT contributors_backfilled, contributors_backfill_rowid, members_read FROM sync_zones"
                        " WHERE source_id = 'icloud' AND zone_name = ?", zone)[0]

    def make_pre_028(self) -> None:
        """The catalog as migration 028 leaves one synced before it."""
        for table in ("asset_contributors", "library_members"):
            self.sql(f"DELETE FROM {table}")
        self.sql("UPDATE sync_zones SET contributors_backfilled = 0, contributors_backfill_rowid = 0, members_read = 0")

    def test_a_crawl_stores_who_added_each_photo_and_the_members_names(self) -> None:
        self.personal.contributors = {0: [ADA]}  # only a Shared Library's are read
        self.sync()
        self.assertEqual(self.users(), self.remote())
        self.assertEqual(self.members(), {ADA: ("Ada", "Example", 0), BO: ("Bo", "", 1), EVE: ("", "", 0)})
        self.assertEqual((self.state()[0], self.state()[2]), (1, 1))
        # Nothing was asked for but the share record, once; and never the Personal Library's.
        self.assertEqual((self.shared.rpc_counts["lookup"], self.shared.rpc_counts["share"]), (0, 1))
        self.assertNotIn("share", self.personal.rpc_counts)
        self.sync()
        self.assertEqual((self.shared.rpc_counts["lookup"], self.shared.rpc_counts["share"]), (0, 1))

    def test_a_delta_brings_new_photos_and_changes_without_another_request(self) -> None:
        self.sync()
        (new,) = self.shared.add_new(1)
        self.shared.contributors |= {new: [BO], 0: [BO], 2: [ADA]}
        del self.shared.contributors[1]
        for key in (0, 1, 2):
            self.shared._log_asset(key, with_master=True)
        sink = self.sync()
        self.assertEqual(self.users(), self.remote())
        self.assertEqual(sum(b["inserted"] for b in sink.batches), 1, "who added a photo is no change of the photo")
        self.assertEqual((self.shared.rpc_counts["lookup"], self.shared.rpc_counts["share"]), (0, 1))

    def test_a_zone_whose_records_do_not_say_stores_nothing(self) -> None:
        self.shared.contributors = {}
        self.sync()
        self.make_pre_028()
        self.sync()
        self.assertEqual(self.users(), {})
        self.assertEqual(self.state()[0], 1)

    def test_a_field_that_is_not_as_expected_names_nobody(self) -> None:
        for raw in (None, "", 7, [], [None], [{}], [{"recordName": ""}], [{"recordName": 5}], {"recordName": ADA}):
            with self.subTest(raw=raw):
                self.assertEqual(records_mod._contributors({"fields": {"contributors": {"value": raw}}}), ())
        self.assertEqual(records_mod._contributors({"fields": {}}), ())
        twice = [{"recordName": BO}, {"recordName": ADA}, {"recordName": BO}]
        self.assertEqual(records_mod._contributors({"fields": {"contributors": {"value": twice}}}), (BO, ADA))

    def test_the_share_record_is_read_again_only_for_a_reason(self) -> None:
        self.sync()

        def shares() -> int:
            self.sync()
            return self.shared.rpc_counts["share"]

        self.shared.set_favorite([1])
        self.assertEqual(shares(), 1)
        # The feed says it changed: a member has another name.
        self.shared.set_share(MEMBERS | {ADA: ("Ada", "Newname")}, me=BO)
        self.assertEqual(shares(), 2)
        self.assertEqual(self.members()[ADA], ("Ada", "Newname", 0))
        # A photo names somebody new. The record may not know them either; that is no reason to go on asking.
        (new,) = self.shared.add_new(1)
        self.shared.contributors[new] = ["_new"]
        self.assertEqual((shares(), shares()), (3, 3))
        # After a stale token nobody knows whether it changed.
        self.sql("UPDATE sync_zones SET sync_token = 'too old' WHERE zone_name = ?", SHARED)
        self.assertEqual((shares(), shares()), (4, 4))

    def test_a_member_who_left_or_has_no_name_any_more_keeps_the_one_stored(self) -> None:
        self.sync()
        before = self.members()
        for members in ({BO: ("Bo", None)}, {BO: ("Bo", None), ADA: None}, {BO: ("Bo", None), ADA: ("", " \0")}, {}):
            with self.subTest(members):
                self.shared.set_share(members)
                self.sync()
                self.assertEqual(self.members(), before)
        self.assertEqual(self.users(), self.remote())

    def test_a_failed_or_refused_lookup_fails_nothing_and_keeps_what_is_known(self) -> None:
        share = self.shared.share
        self.sync()
        before = self.members()
        for answer, asks_again in ((Fault("network down"), True), (PhotosRateLimited("429", retry_after=1), True),
                                   (PhotosAuthError("401 Unauthorized"), True), ("THROTTLED", True), ("ACCESS_DENIED", True),
                                   (PhotosApiError("400", payload={"secret": "mail-of_ada"}, status=400), True),
                                   ("NOT_FOUND", False)):
            with self.subTest(answer=answer):
                self.sql("UPDATE sync_zones SET members_read = 0")
                self.shared.share = answer
                (new,) = self.shared.add_new(1)
                self.shared.contributors[new] = [ADA]
                asked = self.shared.rpc_counts["share"]
                sink = self.sync()
                self.assertEqual(self.shared.rpc_counts["share"], asked + 1)
                self.assertEqual([e for name, e in sink.order if name == "error"], [])
                self.assertEqual([e["state"] for name, e in sink.order if name == "auth_state"][1:], [], "still signed in")
                self.assertEqual((self.members(), self.users()), (before, self.remote()))
                self.sync()
                self.assertEqual(self.shared.rpc_counts["share"], asked + 1 + asks_again)
        self.shared.share = share
        self.sql("UPDATE sync_zones SET members_read = 0")
        self.sync()
        self.assertEqual(self.state()[2], 1)

    def test_nothing_personal_but_the_names_reaches_the_disk_the_log_or_the_app(self) -> None:
        self.sync()
        self.shared.share = PhotosApiError("no", payload=self.shared.share, status=500)
        self.sql("UPDATE sync_zones SET members_read = 0, contributors_backfilled = 0, contributors_backfill_rowid = 0")

        def quotes_ids(kind: str, _offset: int) -> None:
            if kind == "lookup":
                raise PhotosApiError(f"cannot read contributors {ADA}, {BO}", status=500)

        self.shared.fault_hook = quotes_ids
        out = self.sync()
        self.assertIn(f"Contributors backfill lookup failed in {SHARED}: PhotosApiError", self.log)
        said = self.log + repr(out.activity) + repr(out.order)
        self.assertIn(f"Reading the members of {SHARED} failed: PhotosApiError", self.log)
        on_disk = b"".join(p.read_bytes() for p in self.tmp.rglob("*") if p.is_file())
        self.assertTrue(b"Ada" in on_disk)  # so the search below looks in the right place
        for secret in ("mail-of", "phone-of", "key-of", "participant-of", "share-guid", "share-token"):
            self.assertFalse(secret.encode() in on_disk, secret)
            self.assertFalse(secret in said, secret)
        for name in ("Ada", "Example", ADA, BO, EVE):
            self.assertFalse(name in said, name)

    def test_a_library_synced_before_gets_them_once_in_a_pass_that_resumes(self) -> None:
        self.shared = self.shared_zone(230)
        self.shared.contributors = {k: [(ADA, BO)[k % 2]] for k in range(230)}
        self.shared.set_share(MEMBERS)
        self.sync()
        self.make_pre_028()
        order = [r[0] for r in self.sql("SELECT asset_id FROM assets WHERE zone_name = ? ORDER BY rowid", SHARED)]
        remote, seen, asked_for = self.remote(), [], []
        lookup = _FakeClient.lookup

        def watch(client: Any, **kw: Any) -> Any:
            if kw["record_names"] != [records_mod.SHARE_RECORD]:
                asked_for.append((len(kw["record_names"]), kw.get("desired_keys")))
            return lookup(client, **kw)

        def fail_third(kind: str, _offset: int) -> None:
            if kind == "lookup":
                seen.append(kind)
                if len(seen) == 3:
                    raise PhotosRateLimited("429", retry_after=1)

        with patch.object(_FakeClient, "lookup", watch):
            self.shared.fault_hook = fail_third
            sink = self.sync()
            self.assertEqual(self.users(), {a: remote[a] for a in order[:100]})
            self.assertEqual(len(seen), 3, "a throttled pass asks for nothing more")
            self.assertEqual(self.state()[0], 0)
            self.assertEqual(self.members()[ADA][:2], ("Ada", "Example"), "the names come before the pass")
            self.assertEqual([e for name, e in sink.order if name == "error"], [])
            told = [(e["phase"], e["total"]) for name, e in sink.activity if name == "background_progress" and e["total"]]
            self.assertEqual(told[0], ("details", 230))
            self.assertEqual(sink.batches, [], "nothing on screen depends on it")

            # A throttled record inside an answer stops it too; one that fails for good is passed over.
            self.shared.fault_hook = None
            self.shared.record_errors = {order[120]: "THROTTLED"}
            self.sync()
            self.assertEqual(self.users(), {a: remote[a] for a in order[:100]})
            self.shared.record_errors = {order[120]: "NOT_FOUND"}
            asked_for.clear()
            self.sync()
            self.assertEqual(asked_for, [(50, ["contributors"])] * 2 + [(30, ["contributors"])])
            self.assertEqual(self.users(), {a: u for a, u in remote.items() if a != order[120]})
            self.assertEqual(self.state()[0], 1)
            asked_for.clear()
            self.sync()
            self.assertEqual(asked_for, [])
        self.assertEqual(self.shared.rpc_counts["share"], 2)

    def test_a_crawl_begun_before_the_upgrade_still_gets_the_pass(self) -> None:
        self.shared = self.shared_zone(600)
        self.shared.contributors = {k: [ADA] for k in range(600)}
        queries = []

        def drop_third_page(kind: str, _offset: int) -> None:
            if kind == "query":
                queries.append(kind)
                if len(queries) == 3:
                    raise Fault("network down")

        self.shared.fault_hook = drop_third_page
        self.sync()
        self.make_pre_028()
        self.shared.fault_hook = None
        self.sync()
        self.assertEqual(self.users(), self.remote())

    def test_they_go_when_the_photo_is_gone_for_good_and_not_before(self) -> None:
        self.shared.contributors = {k: [ADA, BO] for k in range(6)}
        self.sync()
        everybody = self.remote()
        self.shared.soft_delete([1])
        self.sync()
        self.assertEqual(self.users(), everybody, "in Recently Deleted")
        self.shared.remove_permanently([1, 2])
        self.sync()
        self.assertEqual(self.users(), self.remote())
        self.assertEqual(len(self.users()), 4)
        with patch.object(db_mod, "MASS_DELETE_MIN", 0), patch.object(db_mod, "MASS_DELETE_PERCENT", 0):
            before = self.users()
            self.shared.remove_permanently([3])
            self.sync()
            self.assertEqual(self.users(), before, "the mass-delete guard holds it")

    def test_a_photo_that_moved_to_the_personal_library_has_none(self) -> None:
        self.sync()
        srv, _, _ = make_server(self.tmp, [self.personal])
        self.addCleanup(srv.shutdown)
        other, _, service = make_server(self.tmp / "other", [self.shared])
        self.addCleanup(other.shutdown)
        lib = service.library(SHARED)
        row = next(records_mod._asset_to_row(a, "PrimarySync") for a in lib.all.photos if a.id == self.shared.asset_name(0))
        srv.db.upsert_asset_batch([row])
        self.assertEqual(self.users(), {a: u for a, u in self.remote().items() if a != row.asset_id})

    def test_removing_the_library_removes_them_before_the_photos(self) -> None:
        self.sync()
        srv, _, _ = make_server(self.tmp, [self.personal])
        self.addCleanup(srv.shutdown)
        order: list[str] = []
        delete = srv.db._delete_in_chunks
        with patch.object(srv.db, "_delete_in_chunks", lambda table, *a, **kw: order.append(table) or delete(table, *a, **kw)):
            srv.db.clear_icloud_library()
        self.assertEqual((self.users(), self.members()), ({}, {}))
        # Cut short between the two, a photo of the next library could get the rowid of one of these.
        self.assertLess(order.index("asset_contributors"), order.index("assets"))
        # And between these two, somebody else the number of a member.
        self.assertLess(order.index("asset_contributors"), order.index("library_members"))

    def test_a_removal_cut_short_leaves_no_photo_to_somebody_else(self) -> None:
        self.sync()
        srv, _, _ = make_server(self.tmp, [self.personal])
        self.addCleanup(srv.shutdown)
        with patch.object(srv.db, "_delete_in_chunks", side_effect=sqlite3.OperationalError("cut short")):
            with self.assertRaises(sqlite3.OperationalError):
                srv.db.clear_icloud_library()
        self.assertEqual(self.users(), self.remote())
        self.assertEqual(set(self.members()), {ADA, BO, EVE})

    def test_the_app_hears_of_faces_that_went_when_these_rows_cannot(self) -> None:
        srv, _, _ = make_server(self.tmp, [self.personal])
        self.addCleanup(srv.shutdown)
        with (patch.object(srv.db, "drop_faces_of_gone_photos", return_value=2),
              patch.object(srv.db, "drop_contributors_of_gone_photos", side_effect=sqlite3.OperationalError("busy")),
              patch.object(srv, "_note_catalog_change") as told):
            srv._drop_rows_of_gone_photos()
        told.assert_called_once_with(0, 2, counted=False)

    def test_a_lookup_under_a_session_a_sign_in_replaced_ends_that_sync(self) -> None:
        self.sync()
        self.make_pre_028()
        srv, _, _ = make_server(self.tmp, [self.personal, self.shared])
        self.addCleanup(srv.shutdown)

        def replaced(kind: str, _offset: int) -> None:
            if kind == "share":
                srv._api_guard = object()  # a newer sign-in's
                raise Fault("network down")

        self.shared.fault_hook = replaced
        asked = self.shared.rpc_counts["lookup"]
        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            srv._run_sync("incremental")
        self.assertEqual(self.shared.rpc_counts["lookup"], asked, "the pass went on under the old session")
        self.assertEqual(self.state()[0], 0)

    def test_the_pass_gives_way_on_the_sync_thread_to_a_sync_and_a_pause(self) -> None:
        for label in ("sync", "pause"):
            with self.subTest(label):
                self.setUp()
                self.shared = self.shared_zone(120)
                self.shared.contributors = {k: [ADA] for k in range(120)}
                self.shared.set_share(MEMBERS)
                self.sync()
                self.make_pre_028()
                srv, _, _ = make_server(self.tmp, [self.personal, self.shared])
                self.addCleanup(srv.shutdown)
                asked: list[str] = []
                runs: list[int] = []
                lookup, run_sync = _FakeClient.lookup, srv._run_sync

                def watch(client: Any, **kw: Any) -> Any:
                    if kw.get("desired_keys") == ["contributors"]:
                        first = not asked
                        asked.extend(kw["record_names"])
                        if first:
                            srv.handle_command({"cmd": "sync_start", "mode": "incremental"} if label == "sync"
                                               else {"cmd": "sync_stop"})
                    return lookup(client, **kw)

                def start() -> None:
                    srv.handle_command({"cmd": "sync_start", "mode": "incremental"})
                    srv._sync_thread.join(30)  # a guard against a hang
                    self.assertFalse(srv._sync_thread.is_alive())

                with (patch.object(_FakeClient, "lookup", watch), patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0),
                      patch.object(srv, "_run_sync", lambda mode: runs.append(len(asked)) or run_sync(mode))):
                    start()
                    if label == "pause":
                        self.assertEqual((runs, len(asked), self.state()[0]), ([0], 50, 0))
                        start()
                self.assertEqual(runs, [0, 50], "it must stop after the batch in flight")
                self.assertEqual((len(asked), len(set(asked))), (120, 120), "nobody is asked for twice")
                self.assertEqual((self.users(), self.state()[0]), (self.remote(), 1))

    def test_a_backup_of_the_catalog_keeps_them_with_their_photos(self) -> None:
        # They go by the photos' rowids, which SQLite documents VACUUM as free to change.
        self.sync()
        self.sql("DELETE FROM assets WHERE asset_id = ?", self.personal.asset_name(1))  # so the rowids have a gap
        rowids = self.sql("SELECT rowid, asset_id FROM assets ORDER BY rowid")
        self.assertNotEqual([r[0] for r in rowids], list(range(1, len(rowids) + 1)))
        self.sql("VACUUM INTO ?", str(self.tmp / "copy.db"))
        with contextlib.closing(sqlite3.connect(self.tmp / "copy.db")) as copy:
            self.assertEqual(copy.execute("SELECT rowid, asset_id FROM assets ORDER BY rowid").fetchall(), rowids)


if __name__ == "__main__":
    unittest.main()
