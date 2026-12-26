"""People and their reference face crops (people, face_crops, migration 019, #446): read once from
changes/zone, kept up to date from deltas, and their files kept in the cache's faces/ folder.
Signing out, switching accounts and removing the library are in test_accounts.py; the request
as pyicloud sends it is in test_libraries.py."""

from __future__ import annotations

import base64
import contextlib
import shutil
import sqlite3
import tempfile
import threading
import unittest
from pathlib import Path
from urllib.parse import urlsplit
from typing import Any
from unittest.mock import patch

from fake_cloudkit import FakeTransport, Fault, FakeZone, real_session
from pyicloud.common.cloudkit.models import CKRecord
from pyicloud.services.photos.exceptions import PhotosApiError, PhotosAuthError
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
        self.assertEqual(self.zone.crop_requests, ["C1", "C2", "C3", "C4"])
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
        self.sync(self.at("face", 2, lambda: self.srv.handle_command({"cmd": "sync_stop"})))
        self.assertEqual(self.zone.crop_requests, ["C1", "C2"])
        self.assertEqual(self.state()[0], 0)
        self.assertEqual(set(self.files()), {face_crop_rel_path("C1")})
        self.restart()
        self.sync()
        self.assertEqual(sorted(self.zone.crop_requests), ["C1", "C2", "C2", "C3", "C4"])
        self.assert_complete()

    def test_a_requested_sync_runs_next_and_the_reading_goes_on_after_it(self) -> None:
        for kind in ("people", "face"):
            with self.subTest(kind):
                self.setUp()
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
        # The window may already be in flight when the third failure lands, and then it stops.
        self.assertGreaterEqual(len(self.zone.crop_requests), reading_mod.FACE_CROP_MAX_FAILURES)
        self.assertLessEqual(len(self.zone.crop_requests),
                             reading_mod.FACE_CROP_MAX_FAILURES + reading_mod.FACE_CROP_IN_FLIGHT - 1)
        self.assertLess(len(self.zone.crop_requests), 25)
        self.assertEqual(self.state()[0], 0)
        self.zone.crop_status = {"C1": 503}  # one that keeps failing doesn't hold the others up
        self.sync()
        self.assertEqual([c for c, (_, cached) in self.crops().items() if not cached], ["C1"])
        self.assertEqual(self.state()[0], 0)
        self.zone.crop_status = {}
        self.sync()
        self.assert_complete()

    def test_face_crops_download_together(self) -> None:
        for n in range(5, 40):
            self.zone.set_crop(f"C{n}", "P1")
        self.zone.changes_page = 80
        window = threading.Barrier(reading_mod.FACE_CROP_IN_FLIGHT)
        lock = threading.Lock()
        arrivals = 0

        def hold_first_window(kind: str) -> None:
            nonlocal arrivals
            if kind == "face":
                with lock:
                    arrivals += 1
                    first = arrivals <= reading_mod.FACE_CROP_IN_FLIGHT
                if first:
                    window.wait(timeout=10)  # a serial reader cannot complete this window

        self.sync(hold_first_window)
        self.assertFalse(window.broken, "the window must overlap, not wait for earlier GETs")
        self.assertEqual(arrivals, 39)
        self.assert_complete()

    def crop_transport(self, answer: Any) -> Any:
        """Real pyicloud session, with only its external CDN transport replaced."""
        if self.srv is None:
            self.restart()
        transport = FakeTransport(answer)
        session = real_session(str(self.tmp / "cdn-session"), transport)
        self.addCleanup(session.close)
        self.srv._api.library("PrimarySync").service.session = session
        return session, transport

    def test_crop_workers_leave_the_authenticated_session_unchanged(self) -> None:
        for n in range(5, 40):
            self.zone.set_crop(f"C{n}", "P1")
        self.zone.changes_page = 80
        window = threading.Barrier(reading_mod.FACE_CROP_IN_FLIGHT)
        lock = threading.Lock()
        arrivals = 0

        def answer(request: Any) -> Any:
            nonlocal arrivals
            self.assertEqual(request.headers["X-Test-Header"], "kept")
            self.assertIn("existing=kept", request.headers.get("Cookie", ""))
            with lock:
                arrivals += 1
                first = arrivals <= reading_mod.FACE_CROP_IN_FLIGHT
            if first:
                window.wait(timeout=10)
            crop = urlsplit(request.url).path.split("/")[-2]
            return 200, self.zone.crop_file(crop), {"Set-Cookie": "new=worker-only; Path=/"}

        session, transport = self.crop_transport(answer)
        session.headers["X-Test-Header"] = "kept"
        session.cookies.set("existing", "kept", domain="fake.icloud-content.com")
        original_cookies = session.cookies.get_dict()
        with patch.object(session, "_save_session_data") as save:
            self.sync()
        self.assertFalse(window.broken)
        save.assert_not_called()
        self.assertEqual(session.cookies.get_dict(), original_cookies)
        self.assertEqual(len(transport.requests), 39)
        self.assert_complete()

    def test_pausing_a_full_crop_window_drains_it_and_resumes(self) -> None:
        for n in range(5, 40):
            self.zone.set_crop(f"C{n}", "P1")
        self.zone.changes_page = 80
        entered = threading.Event()
        release = threading.Event()
        self.addCleanup(release.set)
        lock = threading.Lock()
        arrivals = 0

        def answer(request: Any) -> Any:
            nonlocal arrivals
            with lock:
                arrivals += 1
                if arrivals == reading_mod.FACE_CROP_IN_FLIGHT:
                    entered.set()
            if not release.wait(timeout=10):
                raise TimeoutError("test did not release the crop window")
            crop = urlsplit(request.url).path.split("/")[-2]
            return 200, self.zone.crop_file(crop)

        _, transport = self.crop_transport(answer)
        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            self.srv.handle_command(START)
            try:
                self.assertTrue(entered.wait(timeout=10))
                self.srv.handle_command({"cmd": "sync_stop"})
            finally:
                release.set()
            self.srv._sync_thread.join(timeout=10)
        self.assertFalse(self.srv._sync_thread.is_alive())
        self.assertEqual(len(transport.requests), reading_mod.FACE_CROP_IN_FLIGHT)
        self.assertEqual(self.files(), {})
        self.assertEqual(self.state()[0], 0)
        self.assertFalse(any(t.name.startswith("chitra-faces") for t in threading.enumerate()))
        self.sync()
        self.assert_complete()

    def test_pausing_while_streaming_a_crop_discards_the_partial_file(self) -> None:
        def answer(request: Any) -> Any:
            crop = urlsplit(request.url).path.split("/")[-2]
            return 200, self.zone.crop_file(crop)

        _, transport = self.crop_transport(answer)
        send = transport.send
        paused = False

        def streamed(request: Any, **kwargs: Any) -> Any:
            response = send(request, **kwargs)
            content = response.raw.read()

            def chunks(_size: int) -> Any:
                nonlocal paused
                yield content[:4]
                if not paused:
                    paused = True
                    self.srv.handle_command({"cmd": "sync_stop"})
                yield content[4:]

            response.iter_content = chunks
            return response

        transport.send = streamed
        self.sync()
        self.assertTrue(paused)
        self.assertEqual(self.files(), {})  # including no abandoned partial file
        self.assertEqual(self.state()[0], 0)
        self.sync()
        self.assert_complete()

    def test_pausing_during_a_crop_flush_discards_the_uncommitted_file(self) -> None:
        self.crop_transport(lambda request: (
            200, self.zone.crop_file(urlsplit(request.url).path.split("/")[-2])))
        fsync = downloader_mod.os.fsync
        paused = False

        def pause_during_flush(fd: int) -> None:
            nonlocal paused
            fsync(fd)
            if not paused:
                paused = True
                self.srv.handle_command({"cmd": "sync_stop"})

        with patch.object(downloader_mod.os, "fsync", pause_during_flush):
            self.sync()
        self.assertTrue(paused)
        self.assertEqual(self.files(), {})
        self.assertEqual(self.state()[0], 0)
        self.sync()
        self.assert_complete()

    def test_a_replaced_session_during_a_crop_get_stores_no_late_file(self) -> None:
        entered = threading.Event()
        release = threading.Event()
        self.addCleanup(release.set)

        def answer(request: Any) -> Any:
            entered.set()
            if not release.wait(timeout=10):
                raise TimeoutError("test did not release the crop")
            crop = urlsplit(request.url).path.split("/")[-2]
            return 200, self.zone.crop_file(crop)

        self.crop_transport(answer)
        lib = self.srv._api.library("PrimarySync")
        previous = self.srv._api_guard
        failed, cached = set(), []
        finished = threading.Event()

        def read() -> None:
            try:
                self.srv._download_each_face_crop(lib, "PrimarySync", {
                    "C1": "https://fake.icloud-content.com/C1/1"}, failed, cached)
            finally:
                finished.set()

        worker = threading.Thread(target=read)
        worker.start()
        try:
            self.assertTrue(entered.wait(timeout=10))
            with self.srv._state_lock:
                self.srv._api_guard = object()  # a newer sign-in now owns this session
            release.set()
            self.assertTrue(finished.wait(timeout=10))
            worker.join(timeout=10)
            self.assertEqual(cached, [])
            self.assertEqual(self.files(), {})
        finally:
            release.set()
            worker.join(timeout=10)
            with self.srv._state_lock:
                self.srv._api_guard = previous
        self.sync()
        self.assert_complete()

    def test_a_catalog_error_waits_for_crop_workers_before_returning(self) -> None:
        both_entered = threading.Barrier(2)
        release = threading.Event()
        failed_update = threading.Event()
        finished = threading.Event()
        self.addCleanup(release.set)
        errors: list[Exception] = []

        def answer(request: Any) -> Any:
            crop = urlsplit(request.url).path.split("/")[-2]
            both_entered.wait(timeout=10)
            if crop == "C2" and not release.wait(timeout=10):
                raise TimeoutError("test did not release C2")
            return 200, self.zone.crop_file(crop)

        _, transport = self.crop_transport(answer)
        lib = self.srv._api.library("PrimarySync")

        def fail_update(_crop: str) -> None:
            failed_update.set()
            raise sqlite3.OperationalError("test catalog write failed")

        def read() -> None:
            try:
                self.srv._download_each_face_crop(lib, "PrimarySync", {
                    c: f"https://fake.icloud-content.com/{c}/1" for c in ("C1", "C2")}, set(), [])
            except Exception as exc:
                errors.append(exc)
            finally:
                finished.set()

        with patch.object(self.srv.db, "face_crop_cached", fail_update):
            worker = threading.Thread(target=read)
            worker.start()
            try:
                self.assertTrue(failed_update.wait(timeout=10))
                self.assertFalse(finished.is_set(), "a worker is still writing C2")
            finally:
                release.set()
                worker.join(timeout=10)
        self.assertFalse(worker.is_alive())
        self.assertEqual([str(exc) for exc in errors], ["test catalog write failed"])
        self.assertFalse(any(t.name.startswith("chitra-faces") for t in threading.enumerate()))
        transport.answer = lambda request: (200, self.zone.crop_file(urlsplit(request.url).path.split("/")[-2]))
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
                self.sync()
                self.assert_complete()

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
