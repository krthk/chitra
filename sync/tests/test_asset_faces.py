"""The faces confirmed in Apple Photos (asset_faces, migration 020, #695): the ``faces`` field of
a photo's CPLAsset record, read from changes/zone once for a library and then for what changed.
The request as pyicloud sends it is in test_libraries.py; removing the library in test_accounts.py."""

from __future__ import annotations

import base64
import contextlib
import plistlib
import random
import sqlite3
import struct
import tempfile
import unittest
from pathlib import Path
from typing import Any
from unittest.mock import patch

from fake_cloudkit import Fault, FakeZone, _FakeClient
from pyicloud.common.cloudkit.models import CKRecord
from pyicloud.services.photos.exceptions import PhotosApiError, PhotosAuthError
from scale_harness import make_server

from chitra_sync import db as db_mod
from chitra_sync import reading as reading_mod
from chitra_sync import server as S
from chitra_sync.db import AssetFace
from chitra_sync.records import _confirmed_faces

START = {"cmd": "sync_start", "mode": "incremental"}


def varint(n: int) -> bytes:
    out = bytearray()
    while True:
        out.append(n & 0x7F | (0x80 if n > 0x7F else 0))
        n >>= 7
        if not n:
            return bytes(out)


def field(number: int, value: Any) -> bytes:
    """A protobuf field: a string or message (bytes), a double (float) or a varint (int)."""
    if isinstance(value, float):
        return varint(number << 3 | 1) + struct.pack("<d", value)
    if isinstance(value, int):
        return varint(number << 3) + varint(value)
    data = value.encode() if isinstance(value, str) else value
    return varint(number << 3 | 2) + varint(len(data)) + data


def face(person: str, x: float, y: float, size: float, not_person: str | None = None) -> bytes:
    """One face as iCloud writes it: the fields #695 maps, and the unmapped ones around them."""
    message = field(1, person) + field(2, x) + field(3, y) + field(4, size) + field(5, 1)
    if not_person is not None:
        message += field(6, not_person)
    return message + field(7, 0) + field(8, 2) + b"".join(field(n, 0.25) for n in range(9, 13))


def faces(*people: bytes, pets: tuple[bytes, ...] = ()) -> bytes:
    return field(1, 3) + b"".join(field(2, p) for p in people) + b"".join(field(3, p) for p in pets)


TWO = faces(face("PERSON-A", 0.25, 0.75, 0.1), face("PERSON-B", 0.6, 0.4, 0.05),
            pets=(face("PET-C", 0.5, 0.5, 0.2),))


def parse(raw: Any) -> list[AssetFace]:
    """As a record from changes/zone reaches the parser: through pyicloud's own model."""
    fields = {} if raw is None else {"faces": {"type": "ENCRYPTED_BYTES", "value": base64.b64encode(raw).decode()}}
    return _confirmed_faces(CKRecord.model_validate({"recordName": "A", "recordType": "CPLAsset", "fields": fields}))


class ParsingTests(unittest.TestCase):
    def test_the_faces_of_people_with_the_centre_counted_from_the_top(self) -> None:
        self.assertEqual(parse(TWO), [AssetFace("PERSON-A", 0.25, 0.25, 0.1), AssetFace("PERSON-B", 0.6, 0.6, 0.05)])

    def test_whom_a_face_is_not(self) -> None:
        self.assertEqual(parse(faces(face("PERSON-A", 0.5, 0.5, 0.1, not_person="PERSON-B"))),
                         [AssetFace("PERSON-A", 0.5, 0.5, 0.1, "PERSON-B")])

    def test_a_face_without_a_person_or_a_centre_is_left_out_and_the_others_kept(self) -> None:
        kept = face("PERSON-A", 0.5, 0.5, 0.1)
        for odd in (field(2, 0.5) + field(3, 0.5), field(1, "PERSON-B") + field(2, 0.5),
                    face("PERSON-B", 1.5, 0.5, 0.1), face("PERSON-B", 0.5, float("nan"), 0.1), b""):
            self.assertEqual(parse(faces(kept, odd)), [AssetFace("PERSON-A", 0.5, 0.5, 0.1)])

    def test_bytes_that_are_not_such_a_message_hold_no_faces(self) -> None:
        self.assertEqual(parse(None), [])
        self.assertEqual(parse(b""), [])
        whole = parse(TWO)
        for cut in range(1, len(TWO)):  # only a cut between two faces leaves a message
            self.assertIn(parse(TWO[:cut]), ([], whole[:1], whole), cut)
        first = len(faces(face("PERSON-A", 0.25, 0.75, 0.1)))
        self.assertEqual(parse(TWO[:first + 20]), [], "cut inside the second face")
        self.assertEqual(parse(TWO[:-3]), [], "cut inside the pet's")
        for junk in (b"\xff\xd8\xff\xe0 a JPEG", plistlib.dumps({"faces": 1}, fmt=plistlib.FMT_BINARY),
                     b"\x12\x05", field(2, 7), faces(field(1, 3)), faces(field(1, b"\xff\xfe")),
                     faces(field(2, "a string, not a double")), b"\x13" + TWO, b"\x02" * 10, b"\x80" * 20):
            self.assertEqual(parse(junk), [], junk)
        rng = random.Random(695)
        for _ in range(3000):
            for got in parse(bytes(rng.randrange(256) for _ in range(rng.randrange(1, 80)))):
                self.assertTrue(0 <= got.center_x <= 1 and 0 <= got.center_y <= 1)


class FacesTests(unittest.TestCase):
    def setUp(self) -> None:
        if getattr(self, "srv", None) is not None:  # a subtest starting over
            self.srv.shutdown()
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.tmp = Path(folder.name)
        self.zone = FakeZone(count=20, changes_page=3)
        for key in range(2, 12, 3):
            self.zone.set_faces(key, faces(face(f"P{key}", 0.5, 0.25, 0.1)))
        self.zones = [self.zone]
        self.srv: Any = None
        self.addCleanup(lambda: self.srv and self.srv.shutdown())

    def restart(self) -> None:
        if self.srv is not None:
            self.srv.shutdown()
        self.srv, self.sink, _ = make_server(self.tmp, self.zones)

    def sync(self, on_rpc: Any = None) -> list[str | None]:
        """One sync_start on the sync thread, until it ends. The tokens of its faces requests."""
        if self.srv is None:
            self.restart()
        asked = len(self.zone.faces_requests)
        self.zone.fault_hook = (lambda kind, _offset: on_rpc(kind)) if on_rpc else None
        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            self.srv.handle_command(START)
            self.srv._sync_thread.join(timeout=30)  # a guard against a hang
        self.assertFalse(self.srv._sync_thread.is_alive())
        self.zone.fault_hook = None
        return self.zone.faces_requests[asked:]

    def at(self, count: int, action: Any) -> Any:
        """An on_rpc that runs ``action`` at the ``count``-th faces request."""
        seen = []

        def on_rpc(rpc: str) -> None:
            if rpc == "faces":
                seen.append(rpc)
                if len(seen) == count:
                    action()
        return on_rpc

    @staticmethod
    def raising(exc: Exception) -> Any:
        def action() -> None:
            raise exc
        return action

    def sql(self, sql: str, *args: Any) -> list[tuple]:
        with contextlib.closing(sqlite3.connect(self.tmp / "catalog.db")) as conn, conn:
            return conn.execute(sql, args).fetchall()

    def state(self) -> tuple[int, str | None]:
        return self.sql("SELECT faces_backfilled, faces_sync_token FROM sync_zones"
                        " WHERE source_id = 'icloud' AND zone_name = 'PrimarySync'")[0]

    def stored(self) -> dict[str, list[AssetFace]]:
        rows: dict[str, list[AssetFace]] = {}
        for asset_id, n, *rest in self.sql("SELECT asset_id, n, person_id, center_x, center_y, size, not_person_id"
                                           " FROM asset_faces WHERE source_id = 'icloud' ORDER BY asset_id, n"):
            self.assertEqual(n, len(rows.setdefault(asset_id, [])))
            rows[asset_id].append(AssetFace(*rest))
        return rows

    def remote(self, *zones: FakeZone) -> dict[str, list[AssetFace]]:
        """What the catalog must hold: the faces in each record that still has some."""
        found = {name: parse(raw) for zone in zones or (self.zone,) for name, raw in zone.faces.items()}
        return {name: got for name, got in found.items() if got}

    def assert_complete(self) -> None:
        self.assertEqual(self.stored(), self.remote())
        self.assertEqual(self.state()[0], 1)

    def test_a_new_library_has_its_faces_after_its_first_sync(self) -> None:
        phases = []
        asked = self.sync(lambda kind: phases.append(self.sink.progress[-1]["phase"]) if kind == "faces" else None)
        self.assertEqual(asked[0], None)
        self.assertEqual(len(asked), -(-len(self.zone.changes) // 3), "one request a page")
        self.assert_complete()
        self.assertEqual(self.stored()["A0000002"], [AssetFace("P2", 0.5, 0.75, 0.1)])
        self.assertEqual(set(phases), {"idle"}, "the UI must not show a library sync meanwhile")
        self.assertEqual(self.sink.order[-1][1].get("phase"), "idle")
        # Nothing more until a photo changes.
        told = len(self.sink.batches)
        self.assertEqual(self.sync(), [])
        self.assertEqual(len(self.sink.batches), told)

    def test_a_library_synced_before_gets_its_faces_from_the_next_sync(self) -> None:
        self.sync()
        # As migration 020 leaves a synced catalog.
        self.sql("DELETE FROM asset_faces")
        self.sql("UPDATE sync_zones SET faces_backfilled = 0, faces_sync_token = NULL")
        self.restart()
        told = len(self.sink.batches)
        self.assertEqual(self.sync()[0], None)
        self.assert_complete()
        self.assertGreater(len(self.sink.batches), told, "the app is told")

    def test_a_changed_record_replaces_the_faces_and_one_without_any_loses_them(self) -> None:
        self.sync()
        token = self.state()[1]
        two = faces(face("P2", 0.1, 0.1, 0.1), face("P9", 0.9, 0.9, 0.2, not_person="P2"))
        self.zone.set_faces(2, two)
        self.zone.set_faces(5, None)  # the field is gone
        self.zone.set_faces(8, faces())  # or there is no face of a person in it
        self.zone.set_faces(13, TWO)  # a photo that had none
        told = len(self.sink.batches)
        self.assertEqual(self.sync()[0], token, "only what changed is read")
        self.assert_complete()
        self.assertEqual(self.stored()["A0000002"], parse(two))
        self.assertNotIn("A0000005", self.stored())
        self.assertNotIn("A0000008", self.stored())
        self.assertGreater(len(self.sink.batches), told)

    def test_a_photo_change_that_leaves_the_faces_alone_tells_the_app_nothing_more(self) -> None:
        self.sync()
        self.zone.set_favorite([2, 3])
        batches = len(self.sink.batches)
        noted = []
        note = S.SyncServer._note_catalog_change
        with patch.object(S.SyncServer, "_note_catalog_change",
                          lambda srv, *a, **kw: (noted.append(a), note(srv, *a, **kw))[1]):
            self.assertEqual(len(self.sync()), 1)
        self.assertGreater(len(self.sink.batches), batches)  # the favorites
        self.assertNotIn((0, 1), noted)
        self.assert_complete()

    def test_bytes_that_are_not_faces_store_none_for_that_photo_and_stop_nothing(self) -> None:
        self.sync()
        self.zone.set_faces(2, TWO[:-3])  # cut short
        self.zone.set_faces(5, b"\xff\xd8\xff\xe0 not a message")
        self.zone.set_faces(14, TWO)
        self.sync()
        self.assert_complete()
        self.assertEqual(set(self.stored()), {"A0000008", "A0000011", "A0000014"})
        self.assertEqual(self.sink.counts.get("error", 0), 0)

    def test_a_photo_deleted_for_good_loses_its_faces(self) -> None:
        self.sync()
        self.zone.soft_delete([2])  # in Recently Deleted: Photos still has them
        self.sync()
        self.assertIn("A0000002", self.stored())
        self.zone.remove_permanently([2, 5])
        del self.zone.faces["A0000002"], self.zone.faces["A0000005"]
        self.sync()
        self.assert_complete()
        self.assertEqual(set(self.stored()), {"A0000008", "A0000011"})

    def test_deletions_the_guard_holds_leave_the_faces(self) -> None:
        self.sync()
        stored = self.stored()
        with patch.object(db_mod, "MASS_DELETE_MIN", 0), patch.object(db_mod, "MASS_DELETE_PERCENT", 0):
            self.zone.remove_permanently([2, 5])
            self.sync()
        self.assertEqual(self.sql("SELECT COUNT(*) FROM pending_deletions WHERE held = 1"), [(2,)])
        self.assertEqual(self.stored(), stored)
        # Applying them takes the faces at once, before the app is told: no sync may follow.
        batches = len(self.sink.batches)
        self.srv.handle_command({"cmd": "deletions_apply", "revision": self.srv.db.held_deletions()[1]})
        self.srv._apply_thread.join(timeout=30)
        self.assertEqual(set(self.stored()), {"A0000008", "A0000011"})
        self.assertGreater(len(self.sink.batches), batches)

    def test_a_photo_in_recently_deleted_keeps_its_faces_until_a_listing_says_it_is_gone(self) -> None:
        def listing_fails(kind: str) -> None:
            if kind == "deleted_query":
                raise Fault("offline")
        self.sync()
        self.zone.soft_delete([2])
        self.sync()
        self.zone.remove_permanently([2])  # the faces' feed hears of it before a listing does
        del self.zone.faces["A0000002"]
        self.sync(listing_fails)
        self.assertEqual(self.sql("SELECT is_deleted, in_recently_deleted FROM assets WHERE asset_id = 'A0000002'"),
                         [(1, 1)])
        self.assertIn("A0000002", self.stored())
        self.sync()
        self.assertNotIn("A0000002", self.stored())

    def test_a_deleted_photo_from_before_recently_deleted_was_known_keeps_its_faces_until_a_listing(self) -> None:
        """As migration 016 left them: deleted, maybe in Recently Deleted, until its zone is listed. A
        Shared Library photo restored from there may not bring its faces back: they are in another
        zone's record, which needn't change."""
        def listing_fails(kind: str) -> None:
            if kind == "deleted_query":
                raise Fault("offline")
        self.sync()
        self.zone.soft_delete([2], log=False)
        self.sql("UPDATE assets SET is_deleted = 1, in_recently_deleted = 0 WHERE asset_id = 'A0000002'")
        self.sql("DELETE FROM sync_zones WHERE zone_name = 'PrimarySync:RecentlyDeleted'")
        self.zone.set_faces(5, TWO)  # some change for a sync to read
        self.sync(listing_fails)
        self.assertIn("A0000002", self.stored())
        self.sync()  # the listing finds it in Recently Deleted
        self.assertEqual(self.sql("SELECT in_recently_deleted FROM assets WHERE asset_id = 'A0000002'"), [(1,)])
        self.assertIn("A0000002", self.stored())

    def test_dropping_the_faces_of_gone_photos_sees_a_photo_restored_meanwhile(self) -> None:
        self.sync()
        self.zone.remove_permanently([2])
        self.sync()
        self.sql("INSERT INTO asset_faces VALUES ('icloud', 'A0000002', 0, 'P', 0.5, 0.5, 0.1, '')")
        db, write = self.srv.db, self.srv.db._write

        @contextlib.contextmanager
        def restored_first() -> Any:  # a sync restores it just before the cleanup's transaction
            self.sql("UPDATE assets SET is_deleted = 0 WHERE asset_id = 'A0000002'")
            with write() as cur:
                yield cur
        with patch.object(db, "_write", restored_first):
            self.assertEqual(db.drop_faces_of_gone_photos(), 0)
        self.assertIn("A0000002", self.stored())

    def test_the_people_pass_is_seen_to_end_before_the_faces_are_read(self) -> None:
        """The app looks at new pictures of people when the people pass ends (backend.cpp)."""
        self.zone.set_person("P1", "Ana")
        self.restart()
        self.sync()
        shown = [event["phase"] for name, event in self.sink.activity if name == "background_progress"]
        self.assertEqual([phase for n, phase in enumerate(shown) if not n or shown[n - 1] != phase],
                         ["people", "faces", ""])
        self.zone.set_faces(2, TWO)
        before = len(self.sink.activity)
        self.sync()
        self.assertEqual({event["phase"] for name, event in self.sink.activity[before:]
                          if name == "background_progress"}, {"faces", ""})

    def test_an_apply_that_fails_partway_still_takes_the_faces_of_what_it_deleted(self) -> None:
        self.sync()
        with patch.object(db_mod, "MASS_DELETE_MIN", 0), patch.object(db_mod, "MASS_DELETE_PERCENT", 0):
            self.zone.remove_permanently([2, 5])
            self.sync()
        apply = db_mod.SyncDatabase.apply_held_deletions

        def then_fail(db: Any, revision: int, on_applied: Any) -> bool:
            apply(db, revision, on_applied)  # committed
            raise sqlite3.OperationalError("disk I/O error")
        with patch.object(db_mod.SyncDatabase, "apply_held_deletions", then_fail):
            self.srv.handle_command({"cmd": "deletions_apply", "revision": self.srv.db.held_deletions()[1]})
            self.srv._apply_thread.join(timeout=30)
        self.assertEqual(set(self.stored()), {"A0000008", "A0000011"})

    def test_a_photo_deleted_with_its_faces_counts_as_deleted_not_changed(self) -> None:
        """For whoever waits for the sync's answer (sync_ended)."""
        self.sync()
        counted = []
        photos_read = S.SyncServer._photos_read

        def count(srv: Any) -> None:
            counted.append(tuple(srv._sync_changes))
            photos_read(srv)
        with patch.object(S.SyncServer, "_photos_read", count):
            for key in (3, 2):  # without faces, then with
                self.zone.remove_permanently([key])
                self.sync()
        self.assertNotIn("A0000002", self.stored())
        self.assertEqual(counted[0], counted[1])

    def test_faces_of_a_record_deleted_before_its_photo_was_stored_go_with_it(self) -> None:
        self.sync()
        self.zone.set_faces("NEWER-PHOTO", TWO)  # e.g. taken after the photo delta read the zone
        self.sync()
        self.assertIn("NEWER-PHOTO", self.stored())
        self.assertEqual(self.sql("SELECT COUNT(*) FROM assets WHERE asset_id = 'NEWER-PHOTO'"), [(0,)])
        self.sync()
        self.assertIn("NEWER-PHOTO", self.stored(), "faces that come before their photo stay")
        del self.zone.faces["NEWER-PHOTO"]
        self.zone.changes.append(("NEWER-PHOTO", None, True))
        self.sync()
        self.assert_complete()

    def test_an_interrupted_reading_goes_on_where_it_stopped(self) -> None:
        for label, stop in (("offline", self.raising(Fault("offline"))),
                            ("pause", lambda: self.srv.handle_command({"cmd": "sync_stop"})),
                            ("quit", lambda: self.srv.handle_command({"cmd": "shutdown"}))):
            with self.subTest(label):
                self.setUp()
                self.zone.changes_page = 1  # a photo a page
                asked = self.sync(self.at(3, stop))
                self.assertEqual(asked, [None, "tok-PrimarySync-1", "tok-PrimarySync-2"])
                stored = 2 if label == "offline" else 3  # a page that was answered is kept
                self.assertEqual(self.state(), (0, f"tok-PrimarySync-{stored}"))
                self.assertEqual(set(self.stored()), {"A0000002", "A0000005", "A0000008"}
                                 if stored == 3 else {"A0000002", "A0000005"})
                self.restart()
                self.assertEqual(self.sync()[0], f"tok-PrimarySync-{stored}")
                self.assert_complete()

    def test_a_requested_sync_runs_next_and_the_reading_goes_on_after_it(self) -> None:
        order: list[str] = []
        interrupt = self.at(2, lambda: (self.zone.add_new(1), self.srv.handle_command(START)))
        asked = self.sync(lambda rpc: (order.append(rpc), interrupt(rpc)))
        at = [i for i, rpc in enumerate(order) if rpc == "faces"][1]
        self.assertNotEqual(order[at + 1], "faces", "the requested sync comes first")
        self.assertEqual(self.sql("SELECT COUNT(*) FROM assets"), [(21,)])
        self.assertEqual(len(asked), len(set(asked)), "no page is read twice")
        self.assert_complete()

    def test_a_failure_keeps_what_is_stored_and_the_photos_syncing(self) -> None:
        self.sync()
        stored = self.stored()
        for label, exc in (("offline", Fault("offline")), ("server error", PhotosApiError("no", status=500)),
                           ("request refused", PhotosApiError("unknown desiredKeys", status=400)),
                           ("session refused", PhotosAuthError("401 Unauthorized"))):
            with self.subTest(label):
                (new,) = self.zone.add_new(1)
                self.zone.set_faces(new, TWO)
                self.sync(self.at(1, self.raising(exc)))
                self.assertEqual(self.stored(), stored)
                self.assertEqual(self.state()[0], 0)
                self.assertEqual(self.sql("SELECT COUNT(*) FROM assets WHERE asset_id = ?",
                                          self.zone.asset_name(new)), [(1,)])
                self.assertEqual(self.sink.counts.get("error", 0), 0)
                self.srv._auth_ready.set()  # signed in again
                self.sync()
                self.assert_complete()
                stored = self.stored()

    def test_a_zone_without_the_feed_is_passed_over(self) -> None:
        with patch.object(type(self.zone), "faces_record", side_effect=AssertionError), \
                patch.object(_FakeClient, "iter_changes", None):
            self.sync()
        self.assertEqual(self.stored(), {})
        self.assertEqual(self.state()[0], 1)

    def test_a_position_icloud_refuses_is_dropped_and_deletes_nothing_it_is_not_told_of(self) -> None:
        self.sync()
        self.sql("INSERT INTO asset_faces VALUES ('icloud', 'A0000019', 0, 'P', 0.5, 0.5, 0.1, '')")
        self.sql("UPDATE sync_zones SET faces_backfilled = 0, faces_sync_token = 'expired'")
        self.assertEqual(self.sync(), ["expired"])
        self.assertEqual(self.state(), (0, None))
        self.assertEqual(self.sync()[0], None)
        self.assertEqual(self.state()[0], 1)
        self.assertEqual(set(self.stored()), set(self.remote()) | {"A0000019"})

    def test_a_stale_photo_token_has_the_faces_read_from_their_own(self) -> None:
        self.sync()
        token = self.state()[1]
        self.zone.set_faces(2, TWO)
        self.sql("UPDATE sync_zones SET sync_token = 'expired' WHERE zone_name = 'PrimarySync'")
        self.restart()  # so the crawl's own token comes after that change
        self.assertEqual(self.sync(), [token])
        self.assert_complete()


class SharedLibraryFacesTests(unittest.TestCase):
    """A Shared Library photo's faces are in the record of the same name that iCloud keeps of it in
    the Personal zone; the Shared Library's own zone is not read for them."""

    def test_a_shared_library_photos_faces_come_from_the_personal_zone_and_go_with_the_photo(self) -> None:
        with tempfile.TemporaryDirectory() as folder:
            tmp = Path(folder)
            personal = FakeZone(count=5, changes_page=3)
            shared = FakeZone("SharedSync-1A2B", count=5, prefix="S", changes_page=3)
            personal.set_faces(shared.asset_name(2), TWO)
            personal.set_faces(shared.asset_name(3), TWO)
            personal.set_faces(1, TWO)
            srv, _sink, _ = make_server(tmp, [personal, shared])
            try:
                def sync() -> None:
                    with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
                        srv.handle_command(START)
                        srv._sync_thread.join(timeout=30)

                def rows() -> list[tuple]:
                    with contextlib.closing(sqlite3.connect(tmp / "catalog.db")) as conn:
                        return conn.execute("SELECT DISTINCT a.zone_name, f.asset_id FROM asset_faces f JOIN assets a"
                                            " USING (source_id, asset_id) ORDER BY 2").fetchall()
                sync()
                self.assertEqual(rows(), [("PrimarySync", "A0000001"), ("SharedSync-1A2B", "SA0000002"),
                                          ("SharedSync-1A2B", "SA0000003")])
                self.assertEqual(shared.faces_requests, [])
                self.assertEqual(sorted(srv.db.lookup_assets_zone_batch(["SA0000002"])), ["SA0000002"])
                # Gone from the Shared Library for good; nothing says so of the Personal zone's record.
                shared.remove_permanently([2])
                shared.soft_delete([3])  # in Recently Deleted
                sync()
                self.assertEqual(rows(), [("PrimarySync", "A0000001"), ("SharedSync-1A2B", "SA0000003")])
                # A reading from the start finds the Personal zone's record of the photo gone for good
                # still there, and stores nothing for it; Recently Deleted and held ones keep theirs.
                personal.set_faces(shared.asset_name(4), TWO)
                sync()
                with patch.object(db_mod, "MASS_DELETE_MIN", 0), patch.object(db_mod, "MASS_DELETE_PERCENT", 0):
                    shared.remove_permanently([4])
                    sync()
                self.assertEqual(srv.db.held_deletions()[0], 1)
                srv.db.owe_faces("PrimarySync", from_start=True)
                before = len(personal.faces_requests)
                sync()
                self.assertEqual(personal.faces_requests[before], None)
                self.assertEqual(rows(), [("PrimarySync", "A0000001"), ("SharedSync-1A2B", "SA0000003"),
                                          ("SharedSync-1A2B", "SA0000004")])
            finally:
                srv.shutdown()


if __name__ == "__main__":
    unittest.main()
