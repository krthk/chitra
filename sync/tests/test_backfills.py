"""The one-off passes for catalogs an older version synced (media types, then asset details)
share the sync thread: they run after the library is up to date and give way to a sync.
What each stores is tested in test_media_kinds.py and test_asset_details.py."""

from __future__ import annotations

import contextlib
import itertools
import sqlite3
import tempfile
import threading
import unittest
from pathlib import Path
from types import SimpleNamespace
from typing import Any
from unittest.mock import patch

from fake_cloudkit import FakeZone
from pyicloud.services.photos.exceptions import PhotosAuthError
from scale_harness import make_server

from chitra_sync import records as records_mod
from chitra_sync import reading as reading_mod
from chitra_sync import server as S

MEDIA, DETAILS = "media_kinds", "details"  # as in sync_zones' columns, in the order they run
PASS_OF_KEYS = {tuple(records_mod.MEDIA_KIND_KEYS): MEDIA, tuple(records_mod.DETAIL_KEYS): DETAILS}
SHOWN = {MEDIA: "media_types", DETAILS: "details"}  # in background_progress
OWED = ((MEDIA,), (DETAILS,), (MEDIA, DETAILS))
ALWAYS, NEVER = 0.0, float("inf")  # for CATALOG_BATCH_MIN_INTERVAL_SEC

START = {"cmd": "sync_start", "mode": "incremental"}


class BackfillTests(unittest.TestCase):
    def new_catalog(self) -> None:
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.tmp = Path(folder.name)

    def sql(self, sql: str, *args: Any) -> list[tuple]:
        with contextlib.closing(sqlite3.connect(self.tmp / "catalog.db")) as conn, conn:
            return conn.execute(sql, args).fetchall()

    def crawl(self, zone: FakeZone) -> None:
        srv, _, _ = make_server(self.tmp, [zone])
        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            srv._run_sync("incremental")
        srv.shutdown()

    def upgraded_catalog(self, count: int, owed: tuple[str, ...]) -> FakeZone:
        """A new catalog as migrations 008 and 017 leave one synced before them."""
        self.new_catalog()
        zone = FakeZone(count=count, video_every=12)
        zone.asset_details = {k: {"viewCount": k + 1} for k in range(count)}
        self.crawl(zone)
        self.owe(owed)
        return zone

    def owe(self, owed: tuple[str, ...]) -> None:
        if MEDIA in owed:
            self.sql("UPDATE assets SET media_kinds = media_kinds & 3")  # videos and Live Photos
        if DETAILS in owed:
            self.sql("DELETE FROM asset_details")
        for name in owed:
            self.sql(f"UPDATE sync_zones SET {name}_backfilled = 0, {name}_backfill_rowid = 0")

    def content(self) -> tuple[list[tuple], list[tuple]]:
        return (self.sql("SELECT asset_id, media_kinds FROM assets ORDER BY asset_id"),
                self.sql("SELECT * FROM asset_details ORDER BY asset_id"))

    def assert_complete(self, zone: FakeZone) -> None:
        """The catalog holds what a fresh crawl of the zone stores, and owes nothing."""
        self.assertEqual([self.cursor(name)[0] for name in (MEDIA, DETAILS)], [1, 1])
        got, upgraded = self.content(), self.tmp
        self.new_catalog()
        self.crawl(zone)
        self.assertEqual(got, self.content())
        self.tmp = upgraded

    def cursor(self, name: str) -> tuple[int, int]:
        return self.sql(f"SELECT {name}_backfilled, {name}_backfill_rowid FROM sync_zones"
                        " WHERE source_id = 'icloud' AND zone_name = 'PrimarySync'")[0]

    def run_sync_thread(self, zone: FakeZone, on_rpc: Any) -> SimpleNamespace:
        """One sync_start on the sidecar's own sync thread, until that thread ends.

        ``on_rpc(run, kind)`` is called on it for every request (record there and assert after
        the run: the sync takes an exception for a failed request); for a backfill's, ``kind`` is
        the pass and ``run.batches`` ends with this one: (pass, asset ids asked for)."""
        srv, sink, service = make_server(self.tmp, [zone])
        self.addCleanup(srv.shutdown)
        run = SimpleNamespace(srv=srv, sink=sink, syncs=[], batches=[])
        client, run_sync = service.library("PrimarySync").all._client, srv._run_sync
        lookup = client.lookup

        def watch_lookup(**kw: Any) -> Any:
            if name := PASS_OF_KEYS.get(tuple(kw.get("desired_keys") or ())):
                run.batches.append((name, [n for n in kw["record_names"] if n.startswith("A")]))
                on_rpc(run, name)
            return lookup(**kw)

        def watch_sync(mode: str) -> None:
            run.syncs.append((mode, len(run.batches)))
            run_sync(mode)

        for target, name, stand_in in ((client, "lookup", watch_lookup), (srv, "_run_sync", watch_sync)):
            patcher = patch.object(target, name, stand_in)
            patcher.start()
            self.addCleanup(patcher.stop)
        zone.fault_hook = lambda kind, _offset: on_rpc(run, kind)
        self.addCleanup(setattr, zone, "fault_hook", None)
        run.start = lambda: self.start_and_join(srv)
        run.start()
        zone.fault_hook = None
        return run

    def shown(self, run: Any) -> list[str]:
        """What the UI shows as running, one entry per change: the sync, or else the pass."""
        sync = background = ""
        shown = [""]
        for name, event in run.sink.activity:
            if name == "sync_progress":
                sync = "" if event["phase"] == "idle" else "sync"
            else:
                background = event["phase"]
            if (now := sync or background) != shown[-1]:
                shown.append(now)
        return shown

    def start_and_join(self, srv: Any) -> None:
        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            srv.handle_command(START)
            # The class's join: a test may stand in for the thread's own while shutdown() runs on it.
            threading.Thread.join(srv._sync_thread, timeout=30)  # a guard against a hang
        self.assertFalse(srv._sync_thread.is_alive())
        self.assertFalse(srv._sync_running)

    def test_a_sync_requested_during_a_backfill_runs_next_and_the_backfill_goes_on_after_it(self) -> None:
        requests = {
            "incremental": lambda srv: srv.handle_command(START),
            "full": lambda srv: srv.handle_command(START | {"mode": "full"}),
            "after an upload": lambda srv: srv._sync_after_upload(),
        }
        for owed, (label, request) in itertools.product(OWED, requests.items()):
            with self.subTest(owed=owed, request=label):
                zone = self.upgraded_catalog(150, owed)
                phases, asked_at = [], []

                def on_rpc(run: Any, kind: str) -> None:
                    if kind not in owed:
                        return
                    phases.append(run.sink.progress[-1]["phase"])
                    if [name for name, _ in run.batches].count(kind) == 2:  # each pass's second
                        (new,) = zone.add_new(1)
                        zone.asset_details[new] = {"viewCount": new + 1}
                        asked_at.append(len(run.batches))
                        request(run.srv)

                run = self.run_sync_thread(zone, on_rpc)
                # The batch in flight is kept, and no other starts before the requested sync.
                mode = "full" if label == "full" else "incremental"
                self.assertEqual(len(asked_at), len(owed))
                self.assertEqual(run.syncs, [("incremental", 0)] + [(mode, n) for n in asked_at])
                self.assertEqual([name for name, _ in itertools.groupby(run.batches, key=lambda b: b[0])], list(owed))
                for name in owed:
                    asked = [a for of, assets in run.batches if of == name for a in assets]
                    self.assertEqual(len(asked), len(set(asked)), "a finished batch was looked up again")
                    self.assertGreaterEqual(len(asked), 150)
                self.assertEqual(set(phases), {"idle"}, "the UI must not show a library sync meanwhile")
                # Never nothing between two of them, also not where one gives way to the sync.
                expected = ["", "sync"]
                for name in owed:
                    expected += [SHOWN[name], "sync", SHOWN[name]]
                # Then the people after a crawl, and the faces confirmed in photos (020), as a photo changed.
                self.assertEqual(self.shown(run), expected + (["people"] if label == "full" else []) + ["faces", ""])
                run.srv.shutdown()
                self.assert_complete(zone)  # the new photos included

    def test_a_sync_queued_before_the_first_pass_leaves_no_gap_in_what_is_shown(self) -> None:
        for owed, label in itertools.product(OWED, ("after an upload", "check now")):
            with self.subTest(owed=owed, request=label):
                zone = self.upgraded_catalog(60, owed)
                flush, asked = S.SyncServer._flush_catalog_batch, []

                def on_rpc(run: Any, kind: str) -> None:
                    if kind == "changes" and label == "after an upload" and not asked:
                        asked.append(kind)
                        run.srv._sync_after_upload()

                def on_flush(srv: Any) -> None:
                    # The last step before the first pass is announced.
                    if srv._sync_backfilling and label == "check now" and not asked:
                        asked.append("flush")
                        srv.handle_command(START)
                    flush(srv)

                with patch.object(S.SyncServer, "_flush_catalog_batch", on_flush):
                    run = self.run_sync_thread(zone, on_rpc)
                self.assertEqual(run.syncs, [("incremental", 0)] * 2)  # no batch before the queued sync
                self.assertEqual(self.shown(run), ["", "sync", SHOWN[owed[0]], "sync", *(SHOWN[name] for name in owed), ""])
                run.srv.shutdown()
                self.assert_complete(zone)

    def test_a_sync_requested_during_a_delta_is_dropped_as_ever(self) -> None:
        for owed in OWED:
            with self.subTest(owed=owed):
                zone = self.upgraded_catalog(60, owed)

                def on_rpc(run: Any, kind: str) -> None:
                    if kind == "changes":
                        run.srv.handle_command(START)

                run = self.run_sync_thread(zone, on_rpc)
                self.assertEqual(run.syncs, [("incremental", 0)])
                run.srv.shutdown()
                self.assert_complete(zone)

                # Also in the sync a backfill gave way to: that one is a sync like any other.
                self.owe(owed)

                def also_on_first_batch(run: Any, kind: str) -> None:
                    if kind == "changes" or (kind in owed and len(run.batches) == 1):
                        run.srv.handle_command(START)

                run = self.run_sync_thread(zone, also_on_first_batch)
                self.assertEqual(run.syncs, [("incremental", 0), ("incremental", 1)])
                run.srv.shutdown()
                self.assert_complete(zone)

    def test_a_pause_or_a_refused_session_stops_the_backfill_and_drops_the_sync_it_gave_way_to(self) -> None:
        for owed, label in itertools.product(OWED, ("pause", "refused")):
            with self.subTest(label, owed=owed):
                zone = self.upgraded_catalog(100, owed)

                def on_rpc(run: Any, kind: str) -> None:
                    if kind in owed and len(run.batches) == 2:
                        run.srv.handle_command(START)
                        if label == "refused":
                            raise PhotosAuthError("401 Unauthorized")
                        run.srv.handle_command({"cmd": "sync_stop"})

                run = self.run_sync_thread(zone, on_rpc)
                self.assertEqual(run.syncs, [("incremental", 0)])
                self.assertEqual([name for name, _ in run.batches], [owed[0]] * 2)
                self.assertEqual(self.shown(run), ["", "sync", SHOWN[owed[0]], ""])
                # A batch that was answered is kept, one that was refused is not.
                kept = 50 if label == "pause" else 25
                last = self.sql("SELECT rowid FROM assets ORDER BY rowid LIMIT 1 OFFSET ?", kept - 1)[0][0]
                self.assertEqual([self.cursor(name) for name in owed], [(0, last), (0, 0)][: len(owed)])
                run.srv._auth_ready.set()  # signed in again
                run.start()
                self.assertEqual(len(run.syncs), 2)
                run.srv.shutdown()
                self.assert_complete(zone)

    def test_media_types_reach_the_ui_batch_by_batch_after_the_sync_went_idle(self) -> None:
        zone = self.upgraded_catalog(150, (MEDIA, DETAILS))
        before = self.content()[0]
        seen = []

        def on_rpc(run: Any, kind: str) -> None:
            if kind in (MEDIA, DETAILS):
                changed = len(set(self.content()[0]) - set(before))
                seen.append((kind, changed, sum(b["updated"] for b in run.sink.batches)))

        with patch.object(S, "CATALOG_BATCH_MIN_INTERVAL_SEC", ALWAYS):
            run = self.run_sync_thread(zone, on_rpc)
        self.assertEqual([told for _, _, told in seen], [changed for _, changed, _ in seen])
        self.assertEqual({kind for kind, _, _ in seen}, {MEDIA, DETAILS})
        media = [changed for kind, changed, _ in seen if kind == MEDIA]
        self.assertEqual(media, sorted(set(media)), "every batch of this fixture changes something")
        events = [name for name, e in run.sink.order if name == "catalog_batch" or e.get("phase") == "idle"]
        self.assertEqual(events, ["sync_progress"] + ["catalog_batch"] * len(media) + ["sync_progress"])

    def test_each_pass_says_how_far_it_is(self) -> None:
        for interval, steps in ((ALWAYS, 6), (NEVER, 0)):
            with self.subTest(interval=interval), patch.object(S, "SYNC_PROGRESS_MIN_INTERVAL_SEC", interval):
                zone = self.upgraded_catalog(150, (MEDIA, DETAILS))
                last = self.sql("SELECT rowid FROM assets ORDER BY rowid LIMIT 1 OFFSET 24")[0][0]
                self.sql("UPDATE sync_zones SET details_backfill_rowid = ?", last)  # interrupted before
                run = self.run_sync_thread(zone, lambda run, kind: None)
                told = [(e["phase"], e["done"], e["total"]) for name, e in run.sink.activity
                        if name == "background_progress"]
                self.assertEqual(told, [("media_types", n * 25, 150) for n in range(steps + 1)]
                                 + [("details", n * 25, 150) for n in range(1, max(steps, 1) + 1)] + [("", 0, 0)])

    def test_changes_held_back_go_out_with_a_later_batch_and_before_the_details_pass(self) -> None:
        for due in (True, False):
            with self.subTest(due_during_the_pass=due):
                zone = self.upgraded_catalog(150, (DETAILS,))
                self.sql("UPDATE sync_zones SET media_kinds_backfilled = 0, media_kinds_backfill_rowid = 0")
                # Only the first batch has anything to change.
                self.sql("UPDATE assets SET media_kinds = 0 WHERE rowid <= (SELECT rowid FROM assets"
                         " ORDER BY rowid LIMIT 1 OFFSET 24)")
                told = []

                def on_rpc(run: Any, kind: str) -> None:
                    if kind in (MEDIA, DETAILS):
                        told.append((kind, bool(run.sink.batches)))
                        if due and len(told) == 2:
                            S.CATALOG_BATCH_MIN_INTERVAL_SEC = ALWAYS

                with patch.object(S, "CATALOG_BATCH_MIN_INTERVAL_SEC", NEVER):
                    self.run_sync_thread(zone, on_rpc)
                media = [t for kind, t in told if kind == MEDIA]
                self.assertEqual(media, [False, False] + [due] * (len(media) - 2))
                self.assertEqual({t for kind, t in told if kind == DETAILS}, {True})

    def test_a_shutdown_during_a_lookup_resumes_with_the_right_batch(self) -> None:
        for owed, label in itertools.product(OWED, ("answered in time", "answered too late")):
            with self.subTest(label, owed=owed):
                zone = self.upgraded_catalog(150, owed)
                order = [r[0] for r in self.sql("SELECT asset_id FROM assets ORDER BY rowid")]

                def on_rpc(run: Any, kind: str) -> None:
                    if kind not in owed or len(run.batches) != 2:
                        return
                    if label == "answered in time":  # shutdown() is still waiting for the sync
                        run.srv.handle_command({"cmd": "shutdown"})
                    else:  # it gave up waiting and closed the catalog
                        with patch.object(run.srv._sync_thread, "join"):
                            run.srv.shutdown()

                with patch("threading.excepthook") as crashed:
                    run = self.run_sync_thread(zone, on_rpc)
                self.assertEqual([c.args[0].exc_type for c in crashed.call_args_list],
                                 [] if label == "answered in time" else [sqlite3.ProgrammingError])
                self.assertEqual(len(run.batches), 2)
                run.srv.shutdown()

                kept = 50 if label == "answered in time" else 25
                last = self.sql("SELECT rowid FROM assets WHERE asset_id = ?", order[kept - 1])[0][0]
                self.assertEqual([self.cursor(name) for name in owed], [(0, last), (0, 0)][: len(owed)])

                run = self.run_sync_thread(zone, lambda run, kind: None)
                for name in owed:
                    asked = [a for of, assets in run.batches if of == name for a in assets]
                    self.assertEqual(asked, order[kept:] if name == owed[0] else order)
                run.srv.shutdown()
                self.assert_complete(zone)

    def test_a_crash_drops_the_sync_it_gave_way_to_and_leaves_the_next_a_normal_one(self) -> None:
        for owed, store in (((MEDIA,), "update_asset_media_kinds"), ((DETAILS,), "store_backfilled_details")):
            with self.subTest(owed=owed):
                zone = self.upgraded_catalog(60, owed)
                failing = []

                def on_rpc(run: Any, kind: str) -> None:
                    if kind in owed and len(run.batches) == 1:
                        run.srv.handle_command(START)
                        failing.append(patch.object(run.srv.db, store, side_effect=sqlite3.OperationalError("disk")))
                        failing[0].start()

                with patch("threading.excepthook") as crashed:
                    run = self.run_sync_thread(zone, on_rpc)
                failing[0].stop()
                self.assertEqual([c.args[0].exc_type for c in crashed.call_args_list], [sqlite3.OperationalError])
                self.assertEqual(run.syncs, [("incremental", 0)])
                self.assertFalse(run.srv._sync_backfilling)
                self.assertEqual(self.shown(run)[-1], "")
                run.start()
                self.assertEqual(run.syncs, [("incremental", 0), ("incremental", 1)])
                run.srv.shutdown()
                self.assert_complete(zone)


if __name__ == "__main__":
    unittest.main()
