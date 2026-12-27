"""People and their reference face crops (people, face_crops, migration 019, #446): read once from
changes/zone, kept up to date from deltas, and their files kept in the cache's faces/ folder.
Signing out, switching accounts and removing the library are in test_accounts.py; the request
as pyicloud sends it is in test_libraries.py."""

from __future__ import annotations

import base64
import contextlib
import shutil
import sqlite3
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from typing import Any, Callable
from unittest.mock import patch

from fake_cloudkit import FakeTransport, Fault, FakeZone, real_session
from pyicloud.common.cloudkit.models import CKRecord
from pyicloud.exceptions import PyiCloudPCSTimeoutException
from pyicloud.services.photos.exceptions import PhotosApiError, PhotosAuthError, PhotosRateLimited
from scale_harness import make_server

from chitra_sync import downloader as downloader_mod
from chitra_sync import records as records_mod
from chitra_sync import reading as reading_mod
from chitra_sync import server as S
from chitra_sync.db import FaceCropRow, PersonRow, face_crop_rel_path

START = {"cmd": "sync_start", "mode": "incremental"}
MODIFIED = 1_700_000_000_000


class PeopleParsingTests(unittest.TestCase):
    def test_a_name_that_happens_to_be_base64_text_stays_as_it_is(self) -> None:
        zone = FakeZone()
        for name in ("Zoë", "ABCD", "Test", "Mary Ann", "  Ana\0 "):
            zone.set_person("P", name)
            row = records_mod._person_row(CKRecord.model_validate(zone.person_record("P", None)))
            self.assertEqual((row.full_name, row.display_name), (name.replace("\0", "").strip(),) * 2)

    def test_missing_and_odd_fields_count_as_not_sent(self) -> None:
        def record(kind: str, **fields: Any) -> CKRecord:
            return CKRecord.model_validate({"recordName": "R", "recordType": kind, "fields": fields})
        self.assertEqual(records_mod._person_row(record("CPLPerson")), PersonRow("R"))
        self.assertEqual(records_mod._face_crop_row(record("CPLFaceCrop")), FaceCropRow("R"))
        junk = base64.b64encode(b"\xff not a plist").decode()
        row = records_mod._person_row(record("CPLPerson", detectionTypeEnc={"type": "ENCRYPTED_BYTES", "value": junk},
                                   mergeTargetRef={"type": "REFERENCE", "value": None},
                                   verifiedType={"type": "INT64", "value": -2}))
        self.assertEqual(row, PersonRow("R", verified_type=-2))


class PeopleTests(unittest.TestCase):
    def setUp(self) -> None:
        if getattr(self, "srv", None) is not None:  # a subtest starting over: stop the server it replaces
            self.srv.shutdown()
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.tmp = Path(folder.name)
        self.zone = FakeZone(count=20, changes_page=3)
        for n in range(1, 5):
            self.zone.set_person(f"P{n}", f"Name {n}" if n < 3 else "")
            self.zone.set_crop(f"C{n}", f"P{n}")
        self.zones = [self.zone]
        self.srv: Any = None
        self.addCleanup(lambda: self.srv and self.srv.shutdown())

    def restart(self) -> None:
        if self.srv is not None:
            self.srv.shutdown()
        self.srv, self.sink, _ = make_server(self.tmp, self.zones)

    def sync(self, on_rpc: Any = None) -> list[str | None]:
        """One sync_start on the sync thread, until it ends. The tokens of its people requests."""
        if self.srv is None:
            self.restart()
        asked = len(self.zone.people_requests)
        self.zone.fault_hook = (lambda kind, _offset: on_rpc(kind)) if on_rpc else None
        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            self.srv.handle_command(START)
            self.srv._sync_thread.join(timeout=30)  # a guard against a hang
        self.assertFalse(self.srv._sync_thread.is_alive())
        self.zone.fault_hook = None
        return self.zone.people_requests[asked:]

    def at(self, kind: str, count: int, action: Any) -> Any:
        """An on_rpc that runs ``action`` at the ``count``-th request of a kind."""
        seen = []

        def on_rpc(rpc: str) -> None:
            if rpc == kind:
                seen.append(rpc)
                if len(seen) == count:
                    action()
        return on_rpc

    @staticmethod  # not named fail(): assertEqual calls that
    def raising(exc: Exception) -> Any:
        def action() -> None:
            raise exc
        return action

    def sql(self, sql: str, *args: Any) -> list[tuple]:
        with contextlib.closing(sqlite3.connect(self.tmp / "catalog.db")) as conn, conn:
            return conn.execute(sql, args).fetchall()

    def state(self) -> tuple[int, str | None]:
        return self.sql("SELECT people_backfilled, people_sync_token FROM sync_zones"
                        " WHERE source_id = 'icloud' AND zone_name = 'PrimarySync'")[0]

    def people(self) -> dict[str, tuple[str, str]]:
        return {p: (name, target) for p, name, target in
                self.sql("SELECT person_id, full_name, merge_target FROM people WHERE source_id = 'icloud'")}

    def crops(self) -> dict[str, tuple[str, int]]:
        return {c: (person, cached) for c, person, cached in
                self.sql("SELECT crop_id, person_id, cached FROM face_crops WHERE source_id = 'icloud'")}

    def files(self) -> dict[str, bytes]:
        faces = self.tmp / "cache/faces"
        return {str(p.relative_to(self.tmp / "cache")): p.read_bytes() for p in faces.rglob("*") if p.is_file()}

    def assert_complete(self) -> None:
        """The catalog and faces/ hold what iCloud has, no more, and nothing is owed."""
        records = self.zone.people
        crops = [n for n, r in records.items() if r["recordType"] == "CPLFaceCrop"]
        self.assertEqual(set(self.people()), set(records) - set(crops))
        self.assertEqual(self.crops(), {
            c: (records[c]["fields"]["personRef"]["value"]["recordName"], 1) for c in crops})
        self.assertEqual(self.files(), {face_crop_rel_path(c): self.zone.crop_file(c) for c in crops})
        self.assertEqual(self.state()[0], 1)

    def test_the_app_is_told_when_people_changed(self) -> None:
        self.sync()
        told = len(self.sink.batches)
        self.sync()
        self.assertEqual(len(self.sink.batches), told)
        for change in (lambda: self.zone.set_person("P3", "Ana"), lambda: self.zone.set_crop("C3", "P3", rev=2)):
            change()
            self.sync()
            self.assertGreater(len(self.sink.batches), told)
            told = len(self.sink.batches)
            # The app reads at a batch, and once more when the sync ends.
            self.assertEqual(self.sink.order[-1][1].get("phase"), "idle")

    def test_people_without_a_name_are_not_told_of(self) -> None:
        """A first sync has thousands of them, and each time the app is told it reads all its counts."""
        for n in range(3000):
            self.zone.set_person(f"U{n}")
            self.zone.set_crop(f"UC{n}", f"U{n}")
        self.zone.changes_page = 200
        told = []
        note = S.SyncServer._note_catalog_change

        def noted(srv: Any, inserted: int, updated: int = 0, deleted: int = 0, **kwargs: Any) -> None:
            if inserted or updated or deleted:
                told.append((inserted, updated, deleted))
            note(srv, inserted, updated, deleted, **kwargs)
        with patch.object(S.SyncServer, "_note_catalog_change", noted), \
                patch.object(S, "CATALOG_BATCH_MIN_INTERVAL_SEC", 0.0):  # so that none are summed
            self.restart()
            self.sync()
            self.assert_complete()
            self.assertLessEqual(len(told), 5, told)
            self.assertLessEqual(len(self.sink.batches), 5)
            # Nor of later changes to them, but of everything that changes someone with a name:
            for change, tells in (
                    (lambda: self.zone.set_crop("UC1", "U1", rev=2), False),
                    (lambda: self.zone.delete_people("UC2", "U3"), False),
                    (lambda: self.zone.set_person("U5", merged_into="U4"), False),
                    (lambda: self.zone.set_person("U4", merged_into="P1"), True),
                    (lambda: self.zone.set_crop("UC5", "U5", rev=2), True),  # hers now, by two merges
                    (lambda: self.zone.set_crop("C2", "U6"), True),  # was P2's
                    (lambda: self.zone.set_person("P2", ""), True),
                    (lambda: self.zone.delete_people("P1"), True)):
                told.clear()
                change()
                self.sync()
                self.assertEqual(bool(told), tells, told)

    def test_a_new_library_reads_its_people_once_over_several_pages(self) -> None:
        phases = []
        asked = self.sync(lambda kind: phases.append(self.sink.progress[-1]["phase"])
                          if kind in ("people", "face") else None)
        self.assertEqual(asked, [None, "tok-PrimarySync-3", "tok-PrimarySync-6"])
        self.assert_complete()
        self.assertEqual(self.sql("SELECT * FROM people WHERE person_id = 'P1'"),
                         [("icloud", "P1", "Name 1", "Name 1", 0, 1, 1, "", 0, MODIFIED)])
        self.assertEqual(self.sql("SELECT * FROM face_crops WHERE crop_id = 'C1'"),
                         [("icloud", "C1", "P1", 12, "C1.1", len(self.zone.crop_file("C1")), 1, MODIFIED)])
        self.assertEqual(set(phases), {"idle"}, "the UI must not show a library sync meanwhile")
        self.assertEqual(sorted(self.zone.crop_requests), ["C1", "C2", "C3", "C4"])
        self.assertEqual(self.sql("SELECT COUNT(*) FROM cache_entries WHERE rel_path LIKE 'faces/%'"), [(0,)])
        # And nothing more until something changes, whatever happens to photos.
        self.assertEqual(self.sync(), [])
        self.zone.add_new(2)
        self.assertEqual(self.sync(), [])
        self.assertEqual(len(self.zone.crop_requests), 4)

    def test_an_interrupted_reading_goes_on_after_a_restart(self) -> None:
        for label, stop in (("offline", self.raising(Fault("offline"))),
                            ("pause", lambda: self.srv.handle_command({"cmd": "sync_stop"})),
                            ("quit", lambda: self.srv.handle_command({"cmd": "shutdown"}))):
            with self.subTest(label):
                self.setUp()
                asked = self.sync(self.at("people", 2, stop))
                self.assertEqual(asked, [None, "tok-PrimarySync-3"])
                stored = 3 if label == "offline" else 6  # a page that was answered is kept
                self.assertEqual(self.state(), (0, f"tok-PrimarySync-{stored}"))
                self.assertEqual(len(self.people()) + len(self.crops()), stored)
                self.restart()
                asked = self.sync()
                self.assertEqual(asked[0], f"tok-PrimarySync-{stored}")
                self.assert_complete()

    def test_crops_an_interruption_left_out_are_downloaded_later(self) -> None:
        self.zone.changes_page = 1  # one crop to a page, so they are asked for in order
        self.sync(self.at("face", 2, lambda: self.srv.handle_command({"cmd": "sync_stop"})))
        self.assertEqual(self.zone.crop_requests, ["C1", "C2"])
        self.assertEqual(self.state()[0], 0)
        self.restart()
        self.sync()
        self.assertEqual(sorted(self.zone.crop_requests), ["C1", "C2", "C3", "C4"])
        self.assert_complete()

    def test_a_requested_sync_runs_next_and_the_reading_goes_on_after_it(self) -> None:
        for kind in ("people", "face"):
            with self.subTest(kind):
                self.setUp()
                self.zone.changes_page = 1  # one crop to a page, so they are asked for in order
                order: list[str] = []
                interrupt = self.at(kind, 2, lambda: (self.zone.add_new(1), self.srv.handle_command(START)))
                self.sync(lambda rpc: (order.append(rpc), interrupt(rpc)))
                at = [i for i, rpc in enumerate(order) if rpc == kind][1]
                self.assertNotIn(order[at + 1], ("people", "face"), "the requested sync comes first")
                self.assertEqual(self.sql("SELECT COUNT(*) FROM assets"), [(21,)])
                self.assertEqual(len(self.zone.crop_requests), 4)
                self.assert_complete()

    def test_a_rename_a_merge_and_a_new_person_arrive_with_a_delta(self) -> None:
        self.sync()
        before = self.state()[1]
        self.zone.set_person("P1", "Renamed")
        self.zone.set_person("P3", merged_into="P1")
        self.zone.set_crop("C3", "P1")
        self.zone.set_person("P5", "New")
        self.zone.set_crop("C5", "P5")
        self.assertEqual(self.sync()[0], before)
        self.assert_complete()
        self.assertEqual({p: self.people()[p] for p in ("P1", "P3", "P5")},
                         {"P1": ("Renamed", ""), "P3": ("", "P1"), "P5": ("New", "")})
        self.assertEqual(self.zone.crop_requests[4:], ["C5"], "an unchanged file is not downloaded again")
        # Split again.
        del self.zone.people["P3"]["fields"]["mergeTargetRef"]
        self.zone.set_person("P3")
        self.sync()
        self.assertEqual(self.people()["P3"], ("", ""))

    def test_a_new_version_of_a_crop_replaces_its_file(self) -> None:
        self.sync()
        self.zone.set_crop("C2", "P2", rev=2)
        self.sync(self.at("face", 1, self.raising(Fault("offline"))))
        self.assertEqual(self.crops()["C2"], ("P2", 1), "the same pass tries once more")
        self.assert_complete()

    def test_a_deletion_removes_the_crop_or_the_person_with_all_their_crops(self) -> None:
        self.zone.set_crop("C2b", "P2")
        self.sync()
        self.assert_complete()
        self.zone.delete_people("C1")
        self.sync()
        self.assert_complete()
        self.zone.delete_people("P2")
        self.sync()
        self.assertEqual(set(self.people()), {"P1", "P3", "P4"})
        self.assertEqual(set(self.crops()), {"C3", "C4"})
        self.assertEqual(set(self.files()), {face_crop_rel_path(c) for c in ("C3", "C4")})
        self.assertEqual(self.sql("SELECT COUNT(*) FROM assets WHERE is_deleted = 0"), [(20,)])
        self.zone.remove_permanently([3])
        self.assertEqual(self.sync(), [], "a photo's deletion is nobody's")

    def test_a_crop_changed_on_the_page_that_deletes_its_person_goes_too(self) -> None:
        self.sync()
        self.zone.set_crop("C2", "P2", rev=2)
        self.zone.delete_people("P2")
        self.sync()
        self.assertEqual(set(self.crops()), {"C1", "C3", "C4"})
        self.assertEqual(set(self.files()), {face_crop_rel_path(c) for c in ("C1", "C3", "C4")})
        self.assertEqual(self.state()[0], 1)

    def test_a_person_deleted_after_their_crop_moved_leaves_the_crop(self) -> None:
        self.sync()
        stored = self.crops(), self.files()
        self.zone.set_crop("C2", "P1")
        self.zone.delete_people("P2")
        self.sync(self.at("people", 1, self.raising(Fault("offline"))))
        self.assertEqual((self.crops(), self.files()), stored, "nothing goes on what was known before")
        self.sync()
        self.assert_complete()
        self.assertEqual(len(self.zone.crop_requests), 4, "the file stayed")
        self.assertEqual(self.crops()["C2"], ("P1", 1))

    def test_a_deletion_during_the_first_reading_is_seen(self) -> None:
        self.sync(self.at("people", 3, self.raising(Fault("offline"))))
        self.assertIn("P1", self.people())
        self.zone.delete_people("P1", "C1", "P4", "C4")
        self.sync()
        self.assert_complete()

    def test_an_expired_url_is_asked_for_again(self) -> None:
        self.zone.crop_urls_expired_up_to = 4
        lookups = []
        self.sync(lambda kind: lookups.append(kind) if kind == "lookup" else None)
        self.assert_complete()
        self.assertEqual(len(lookups), 3, "one for each page with crops")

    def test_a_failure_keeps_what_is_stored_and_the_photos_syncing(self) -> None:
        self.sync()
        stored = self.people(), self.crops(), self.files()
        for label, exc in (("offline", Fault("offline")), ("server error", PhotosApiError("no", status=500)),
                           ("record types refused", PhotosApiError("unknown desiredRecordTypes", status=400)),
                           ("session refused", PhotosAuthError("401 Unauthorized"))):
            with self.subTest(label):
                self.sql("UPDATE sync_zones SET people_backfilled = 0")
                (new,) = self.zone.add_new(1)
                self.sync(self.at("people", 1, self.raising(exc)))
                self.assertEqual((self.people(), self.crops(), self.files()), stored)
                self.assertEqual(self.state()[0], 0)
                self.assertEqual(self.sql("SELECT COUNT(*) FROM assets WHERE asset_id = ?",
                                          self.zone.asset_name(new)), [(1,)])
                self.assertEqual(self.sink.counts.get("error", 0), 0)
                self.assertEqual(self.srv._auth_ready.is_set(), label != "session refused")
                self.srv._auth_ready.set()  # signed in again
                self.sync()
                self.assert_complete()

    def test_an_answer_without_people_deletes_nobody(self) -> None:
        self.sync()
        stored = self.people(), self.crops(), self.files()
        self.sql("UPDATE sync_zones SET people_backfilled = 0, people_sync_token = NULL")
        with patch.object(self.zone, "person_record", side_effect=AssertionError):
            with patch.object(reading_mod, "PEOPLE_RECORD_TYPES", ("CPLOther",)):
                self.sync()
        self.assertEqual((self.people(), self.crops(), self.files()), stored)

    def test_a_position_icloud_refuses_is_dropped_and_deletes_nobody(self) -> None:
        self.sync()
        self.sql("INSERT INTO people (source_id, person_id) VALUES ('icloud', 'unreported')")
        self.sql("UPDATE sync_zones SET people_backfilled = 0, people_sync_token = 'expired'")
        self.assertEqual(self.sync(), ["expired"])
        self.assertEqual(self.state(), (0, None))
        self.assertEqual(self.sync()[0], None)
        self.assertEqual(self.state()[0], 1)
        self.assertEqual(set(self.people()), {"P1", "P2", "P3", "P4", "unreported"})
        self.assertEqual(len(self.zone.crop_requests), 4)

    def test_a_stale_photo_token_has_the_people_read_from_their_own(self) -> None:
        self.sync()
        token = self.state()[1]
        self.zone.set_person("P1", "Renamed")
        self.zone.delete_people("P2", "C2")  # no delta will report it
        self.sql("UPDATE sync_zones SET sync_token = 'expired' WHERE zone_name = 'PrimarySync'")
        self.restart()  # so the crawl's own token comes after that change
        self.assertEqual(self.sync(), [token])
        self.assertEqual(self.people()["P1"][0], "Renamed")
        self.assert_complete()

    def test_a_crop_icloud_has_no_file_for_is_not_asked_for_at_every_sync(self) -> None:
        self.zone.crop_status = {"C1": 404, "C2": 410}
        self.sync()
        self.assertEqual({c for c, (_, cached) in self.crops().items() if not cached}, {"C1", "C2"})
        self.assertEqual(self.state()[0], 1)
        asked = len(self.zone.crop_requests)
        self.sync()
        self.assertEqual(len(self.zone.crop_requests), asked)

    def test_failing_downloads_stop_the_pass_after_a_few_and_are_tried_at_the_next_sync(self) -> None:
        for n in range(5, 30):
            self.zone.set_crop(f"C{n}", "P1")
        self.zone.changes_page = 80
        self.zone.crop_status = {c: 503 for c in self.zone.people if c.startswith("C")}
        self.sync()
        most = reading_mod.FACE_CROP_MAX_FAILURES + reading_mod.FACE_CROP_IN_FLIGHT - 1  # those under way at the last
        self.assertIn(len(self.zone.crop_requests), range(reading_mod.FACE_CROP_MAX_FAILURES, most + 1))
        self.assertEqual(self.state()[0], 0)
        self.zone.crop_status = {"C1": 503}  # one that keeps failing doesn't hold the others up
        self.sync()
        self.assertEqual([c for c, (_, cached) in self.crops().items() if not cached], ["C1"])
        self.assertEqual(self.state()[0], 0)
        self.zone.crop_status = {}
        self.sync()
        self.assert_complete()

    def test_a_throttled_or_timed_out_download_is_tried_at_the_next_sync(self) -> None:
        for status in (429, 408):
            with self.subTest(status):
                self.setUp()
                self.zone.crop_status = {"C1": status}
                self.sync()
                self.assertEqual(self.state()[0], 0)
                self.zone.crop_status = {}
                self.srv._face_crops_held_until = 0.0  # the 429's wait is over
                self.sync()
                self.assert_complete()

    def many_crops(self, answer: Any) -> FakeTransport:
        """39 crops on one page, asked for through pyicloud's own session. ``answer(n, crop)`` answers the
        n-th GET, with None for the crop's file."""
        for n in range(5, 40):
            self.zone.set_crop(f"C{n}", "P1")
        self.zone.changes_page = 80
        self.restart()
        count = iter(range(1, 1000))

        def reply(request: Any) -> Any:
            n, crop = next(count), request.url.split("/")[-2]
            return answer(n, crop) or (200, self.zone.crop_file(crop), {"Set-Cookie": "theirs=1; Path=/"})
        transport = FakeTransport(reply)
        self.session = real_session(str(self.tmp / "session"), transport)
        self.srv._api.library("PrimarySync").service.session = self.session
        return transport

    def test_four_crops_download_at_once_and_leave_the_account_session_alone(self) -> None:
        together = threading.Barrier(4)
        lock, active, peak = threading.Lock(), 0, 0

        def answer(n: int, _crop: str) -> None:
            nonlocal active, peak
            with lock:
                active += 1
                peak = max(peak, active)
            if n <= 4:
                together.wait(10)  # fails unless four are out at once
            time.sleep(0.002)
            with lock:
                active -= 1
        transport = self.many_crops(answer)
        self.session.headers["X-Test"] = "kept"
        self.session.cookies.set("ours", "1", domain="fake.icloud-content.com")
        with patch.object(self.session, "_save_session_data") as save:
            self.sync()
        self.assertEqual((peak, len(transport.requests)), (4, 39))
        self.assert_complete()
        for request in transport.requests:
            self.assertEqual((request.headers["X-Test"], request.headers["Cookie"]), ("kept", "ours=1"))
        save.assert_not_called()
        self.assertEqual(self.session.cookies.get_dict(), {"ours": "1"})

    def test_a_pause_asks_for_no_more_crops_and_keeps_those_under_way(self) -> None:
        together = threading.Barrier(4, action=lambda: self.srv.handle_command({"cmd": "sync_stop"}))

        def answer(n: int, _crop: str) -> Any:
            if n <= 4:
                together.wait(10)
        transport = self.many_crops(answer)
        self.sync()
        self.assertEqual((len(transport.requests), self.state()[0]), (4, 0))
        self.assertEqual({face_crop_rel_path(c) for c, (_, cached) in self.crops().items() if cached}, set(self.files()))
        self.assertEqual((len(self.files()), self.srv._failed_face_crops), (4, set()))
        self.assertFalse([t for t in threading.enumerate() if t.name.startswith("chitra-faces")])
        self.sync()
        self.assert_complete()
        self.assertEqual(len(transport.requests), 39, "none twice")

    def test_a_crop_that_cannot_be_written_holds_up_no_other(self) -> None:
        replace = downloader_mod.os.replace

        def refuse_c2(name: Any, target: Path) -> None:
            if str(target).endswith(face_crop_rel_path("C2")):
                raise OSError(28, "No space left on device")
            replace(name, target)
        with patch.object(downloader_mod.os, "replace", refuse_c2):
            self.sync()
        self.assertEqual((len(self.files()), sum(cached for _, cached in self.crops().values())), (3, 3))
        self.assertEqual(self.state()[0], 0)
        self.sync()
        self.assert_complete()

    def test_nothing_is_downloaded_or_stored_for_a_replaced_session(self) -> None:
        def replace() -> None:
            with self.srv._state_lock:
                self.srv._api_guard = object()  # a newer sign-in's
                self.srv._user_paused = True  # so that no sync follows by itself
        for during, asked in (("people", []), ("lookup", ["C1"]), ("face", ["C1"])):
            with self.subTest(during):
                self.setUp()
                self.zone.crop_urls_expired_up_to = 1 if during == "lookup" else 0
                self.sync(self.at(during, 1, replace))
                self.assertEqual((self.zone.crop_requests, self.files(), self.state()[0]), (asked, {}, 0))
                self.assertEqual(self.srv._failed_face_crops, set())
                self.sync()
                self.assert_complete()

    def test_what_comes_just_after_the_last_check_stops_the_crop_handed_out_next(self) -> None:
        """Another thread pauses, signs out, signs in anew, shuts down, notes a throttle or queues a sync just
        after the pass's check, before it hands the next crop to a worker: that crop isn't asked for either
        (#815). A queued sync asks for it, once (#844)."""
        def pause() -> None:
            self.srv.handle_command({"cmd": "sync_stop"})

        def sign_out() -> None:
            self.successor = self.srv.handle_command({"cmd": "sign_out"})

        def replace() -> None:
            with self.srv._state_lock:
                self.srv._api_guard = object()
                self.srv._user_paused = True

        def shut_down() -> None:
            self.srv._stop_event.set()

        def queue_a_sync() -> None:
            self.srv._sync_after_upload()

        def refused() -> None:  # by another request under the same session
            self.assertTrue(self.srv._report_refused(self.srv._current_session(), PyiCloudPCSTimeoutException("no")))
        for event in (pause, sign_out, replace, shut_down, lambda: self.srv._hold_face_crops(60), queue_a_sync,
                      refused):
            with self.subTest(event.__name__):
                self.setUp()
                whys: list[str] = []
                transport = self.many_crops(lambda _n, _crop: whys.append(self.srv._sync_why))
                check, acted, errors = self.srv._people_interrupted, [], []

                def act(event: Callable[[], None] = event) -> None:
                    try:
                        event()
                    except BaseException as exc:  # checked on the test's thread
                        errors.append(exc)

                def interrupted(failed: set[str]) -> bool:
                    stop = check(failed)
                    if not stop and not acted and sys._getframe(1).f_code.co_name == "_download_each_face_crop":
                        acted.append(threading.Thread(target=act))  # not on the sync's own thread
                        acted[0].start()
                        acted[0].join(10)
                    return stop
                self.srv._people_interrupted = interrupted
                self.sync()
                self.assertEqual(errors, [])
                self.assertEqual(self.srv._failed_face_crops, set())
                if event is queue_a_sync:  # the pass gives way at once, and the queued sync asks for each crop
                    self.assertEqual((len(acted), set(whys), len(transport.requests)), (1, {"queued"}, 39))
                    self.assert_complete()
                    continue
                self.assertEqual((len(acted), len(transport.requests), self.files()), (1, 0, {}))
                if event is sign_out:
                    self.srv.shutdown()
                    self.srv = self.successor

    def test_nothing_is_asked_for_or_stored_once_signing_out_has_begun(self) -> None:
        """Signing out marks the server retired, closes the catalog, then stops it. From the first step on,
        no crop is handed out or stored, also before the stop (#844)."""
        retiring, go_on = threading.Event(), threading.Event()
        self.addCleanup(go_on.set)
        sign_out = threading.Thread(target=lambda: setattr(self, "successor", old.handle_command({"cmd": "sign_out"})))
        together = threading.Barrier(4, action=sign_out.start)  # once all four are under way

        def answer(n: int, _crop: str) -> None:
            if n <= 4:
                together.wait(10)
                retiring.wait(10)  # they come back while signing out waits at the catalog
        transport = self.many_crops(answer)
        old = self.srv
        close = old.db.close

        def close_later() -> None:
            retiring.set()
            go_on.wait(10)
            close()
        with patch.object(old.db, "close", close_later):
            self.sync()
            go_on.set()
            self.wait_for_successor()
        self.assertEqual((len(transport.requests), self.files(), old._failed_face_crops), (4, {}, set()))
        old.shutdown()
        self.srv = self.successor

    def wait_for_successor(self) -> None:
        deadline = time.monotonic() + 10
        while getattr(self, "successor", None) is None:
            self.assertLess(time.monotonic(), deadline, "signing out never ended")
            time.sleep(0.005)

    def test_a_redirect_is_not_followed_once_the_pass_has_stopped(self) -> None:
        """A pause comes while a crop's first answer, a redirect, is on its way: the next hop isn't asked
        for, and the crop is neither failed nor kept (#844)."""
        together = threading.Barrier(4, action=lambda: self.srv.handle_command({"cmd": "sync_stop"}))

        def answer(n: int, crop: str) -> Any:
            if n > 4:
                return None
            together.wait(10)  # all four under way, then the pause, then their answers
            if n == 1:
                self.redirected = crop
                return 302, b"", {"Location": f"https://fake.icloud-content.com/{crop}/hop"}
            return None
        transport = self.many_crops(answer)
        self.sync()
        self.assertEqual([r.url for r in transport.requests if r.url.endswith("/hop")], [])
        self.assertEqual((len(transport.requests), len(self.files()), self.srv._failed_face_crops), (4, 3, set()))
        self.assertEqual(self.crops()[self.redirected][1], 0)

    def test_a_crops_cookies_stay_with_its_own_request(self) -> None:
        """A redirect's second hop sends the cookie its first set; neither another crop's request nor the
        account's session gets it (#815, #844)."""
        def answer(n: int, crop: str) -> Any:
            if crop == "C1" and not self.redirected:
                self.redirected = True
                return 302, b"", {"Location": f"https://fake.icloud-content.com/{crop}/hop",
                                  "Set-Cookie": "redirect=1; Path=/"}
            return None
        self.redirected = False
        transport = self.many_crops(answer)
        self.session.cookies.set("ours", "1", domain="fake.icloud-content.com")
        self.sync()
        self.assert_complete()
        sent = {r.url.split("/", 3)[3]: r.headers.get("Cookie") for r in transport.requests}
        self.assertEqual(sent.pop("C1/hop"), "ours=1; redirect=1")  # the copy takes cookies
        self.assertEqual(set(sent.values()), {"ours=1"})
        self.assertEqual(self.session.cookies.get_dict(), {"ours": "1"})

    def test_after_a_throttle_nothing_more_is_asked_for_until_the_wait_is_over(self) -> None:
        for status, header, wait_s in ((429, {"Retry-After": "120"}, 120), (503, {"Retry-After": "120"}, 120),
                                       (429, {"Retry-After": "9999"}, 300), (429, {}, 30)):
            with self.subTest(status=status, header=header):
                self.setUp()
                together = threading.Barrier(4)
                storing = threading.Event()

                def answer(n: int, _crop: str) -> Any:
                    if n > 4:
                        return None
                    if together.wait(10) != 0:  # the other three arrive whatever happens to the fourth
                        return None
                    storing.wait(10)
                    return status, b"", header
                transport = self.many_crops(answer)
                store = self.srv.db.face_crop_cached

                def slow_store(crop_id: str) -> None:
                    # The throttle comes while the sync's thread is busy, before it asks for the next.
                    storing.set()
                    until = time.monotonic() + 10
                    while not self.srv._face_crops_held_until and time.monotonic() < until:
                        time.sleep(0.001)
                    store(crop_id)
                with patch.object(self.srv.db, "face_crop_cached", slow_store):
                    self.sync()
                self.assertEqual((len(transport.requests), len(self.files())), (4, 3), "what had arrived is kept")
                self.assertEqual(sum(cached for _, cached in self.crops().values()), 3)
                left = self.srv._face_crops_held_until - time.monotonic()
                self.assertTrue(wait_s - 20 < left <= wait_s, left)
                self.assertEqual((self.sync(), len(transport.requests)), ([], 4), "a sync within the wait")
                self.srv._face_crops_held_until = time.monotonic()
                self.sync()
                self.assert_complete()
                self.assertEqual(len(transport.requests), 40)

    def test_a_throttled_lookup_of_new_urls_is_waited_out_too(self) -> None:
        record = SimpleNamespace(recordName="C1", serverErrorCode="THROTTLED")
        for label, answer in (("request", {"side_effect": PhotosRateLimited("429", retry_after=60)}),
                              ("record", {"return_value": SimpleNamespace(records=[record])})):
            with self.subTest(label):
                self.setUp()
                self.zone.crop_urls_expired_up_to = 1  # C1's
                self.restart()
                client = reading_mod._all_photos(self.srv._api.library("PrimarySync"))._client
                with patch.object(type(client), "lookup", **answer):
                    self.sync()
                self.assertEqual((self.zone.crop_requests, self.state()[0]), (["C1"], 0))
                self.assertGreater(self.srv._face_crops_held_until, time.monotonic())
                self.srv._face_crops_held_until = time.monotonic()
                self.sync()
                self.assert_complete()

    def test_a_throttled_record_ends_the_lookups_of_new_urls(self) -> None:
        self.restart()
        lib = self.srv._api.library("PrimarySync")
        found = SimpleNamespace(recordName="C0", serverErrorCode="THROTTLED")
        with patch.object(type(reading_mod._all_photos(lib)._client), "lookup",
                          return_value=SimpleNamespace(records=[found])) as lookup:
            self.srv._fresh_face_crop_urls(lib, "PrimarySync", [f"C{n}" for n in range(120)], lambda *_: None)
        self.assertEqual(lookup.call_count, 1)

    def test_the_longest_of_two_waits_counts(self) -> None:
        """Two downloads are throttled at the same moment, and the shorter wait is noted last."""
        self.restart()
        long_noted = threading.Event()
        now = time.monotonic()

        def clock() -> float:
            if threading.current_thread() is short:
                long_noted.wait(0.2)
            return now

        def note_long() -> None:
            self.srv._hold_face_crops(300)
            long_noted.set()
        short = threading.Thread(target=self.srv._hold_face_crops, args=(1,))
        long = threading.Thread(target=note_long)
        with patch.object(reading_mod, "time", SimpleNamespace(monotonic=clock)):
            for thread in (short, long):
                thread.start()
                time.sleep(0.02)
            short.join()
            long.join()
        self.assertEqual(self.srv._face_crops_held_until, now + 300)

    def test_signing_out_leaves_no_time_for_a_late_file(self) -> None:
        """Nothing gets its name after sign-out has begun to remove files, or for the next account (#815)."""
        for held, files in (("fsync", 0), ("replace", 1)):
            with self.subTest(held):
                self.setUp()
                self.restart()
                reached, go_on, signed_out = threading.Event(), threading.Event(), threading.Event()
                real = getattr(downloader_mod.os, held)

                def hold(*args: Any) -> None:
                    reached.set()
                    go_on.wait(10)
                    real(*args)

                def sign_out() -> None:
                    self.srv = old.handle_command({"cmd": "sign_out"})
                    signed_out.set()
                old = self.srv
                with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0), patch.object(downloader_mod.os, held, hold):
                    old.handle_command(START)
                    self.assertTrue(reached.wait(10))
                    leaving = threading.Thread(target=sign_out)
                    leaving.start()
                    # Before the file has its name, sign-out goes ahead; while it gets it, sign-out waits.
                    self.assertEqual(signed_out.wait(10 if held == "fsync" else 0.3), held == "fsync")
                    go_on.set()
                    leaving.join(10)
                    old._sync_thread.join(10)
                self.assertEqual(len(self.files()), files)

    def test_crops_that_always_fail_do_not_use_up_every_pass(self) -> None:
        for n in range(5, 12):
            self.zone.set_crop(f"C{n}", "P1")
        self.sync()
        shutil.rmtree(self.tmp / "cache/faces")
        self.zone.crop_status = {c: 503 for c in ("C1", "C10", "C11", "C2")}  # the first by id
        for _ in range(3):
            self.sync()
        self.assertEqual({c for c, (_, cached) in self.crops().items() if not cached}, set(self.zone.crop_status))
        self.assertEqual(self.state()[0], 0)
        self.zone.crop_status = {}
        self.sync()
        self.assert_complete()

    def test_an_emptied_cache_gets_its_crops_back(self) -> None:
        for interrupted in (False, True):
            with self.subTest(interrupted=interrupted):
                self.setUp()
                self.sync()
                shutil.rmtree(self.tmp / "cache/faces")
                if interrupted:
                    self.sync(self.at("face", 2, lambda: self.srv.handle_command({"cmd": "sync_stop"})))
                    self.assertLess(len(self.files()), 4)
                    self.restart()
                self.sync()
                self.assert_complete()

    def test_only_the_personal_library_is_read(self) -> None:
        shared = FakeZone("SharedSync-1", count=5, prefix="s-")
        shared.set_person("S1", "Someone")
        self.zones = [self.zone, shared]
        self.sync()
        shared.set_person("S1", "Someone else")
        self.sync()
        self.assertEqual(shared.people_requests, [])
        self.assert_complete()


if __name__ == "__main__":
    unittest.main()
