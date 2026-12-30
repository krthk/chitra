"""F0.8b: sidecar behaviour at scale, checked at small scale against the fake CloudKit.

The heavy 300k runs are opt-in (bin/sync-scale, sync/tests/scale_harness.py).
These tests exercise the same production code paths with small zones and
patched page/chunk sizes so they finish in a few seconds.
"""

from __future__ import annotations

import contextlib
import itertools
import os
import random
import signal
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from typing import Any
from unittest.mock import patch

import requests
from pyicloud.exceptions import PyiCloudAPIResponseException
from pyicloud.services.photos.exceptions import PhotosApiError, PhotosAuthError, PhotosRateLimited

from fake_cloudkit import FakeAlbum, Fault, FakeZone, build_zone_at_epoch
from scale_harness import EventSink, db_active_names, make_server, tuning_constants

from chitra_sync import db as db_mod
from chitra_sync import downloader as downloader_mod
from chitra_sync import reading as reading_mod
from chitra_sync import server as server_mod

HARNESS = Path(__file__).resolve().parent / "scale_harness.py"


def _query_one(db_path: Path, sql: str) -> tuple:
    conn = sqlite3.connect(str(db_path))
    try:
        return conn.execute(sql).fetchone()
    finally:
        conn.close()


def _all_rows(db_path: Path) -> list[tuple[str, int]]:
    conn = sqlite3.connect(str(db_path))
    try:
        return conn.execute("SELECT asset_id, is_deleted FROM assets").fetchall()
    finally:
        conn.close()


class _Tmp(unittest.TestCase):
    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        self.tmp = Path(self._td.name)
        self.db = self.tmp / "catalog.db"

    def tearDown(self) -> None:
        self._td.cleanup()

    def sync_once(self, zone: FakeZone, sink: EventSink | None = None) -> EventSink:
        srv, sink, _ = make_server(self.tmp, [zone], sink)
        try:
            srv._run_sync("incremental")
        finally:
            srv.shutdown()
        return sink

    def assert_matches_remote(self, zone: FakeZone) -> None:
        live = zone.live_names()
        names = db_active_names(self.db)
        self.assertEqual(sorted(live - names)[:5], [], f"{len(live - names)} remote assets missing locally")
        self.assertEqual(sorted(names - live)[:5], [], f"{len(names - live)} local assets not in iCloud")
        rows = _all_rows(self.db)
        self.assertEqual(len(rows), len({r[0] for r in rows}))


class ReportTests(unittest.TestCase):
    def test_a_report_names_the_settings_of_every_sidecar_module(self) -> None:
        constants = tuning_constants()
        for name, value in (("CRAWL_PAGE_SIZE", reading_mod.CRAWL_PAGE_SIZE),
                            ("DOWNLOAD_WORKERS", downloader_mod.DOWNLOAD_WORKERS),
                            ("QUEUE_COMPACT_MIN_STALE", downloader_mod.QUEUE_COMPACT_MIN_STALE),
                            ("READ_AHEAD_DOWNLOADS", downloader_mod.READ_AHEAD_DOWNLOADS),
                            ("STREAM_CHUNK_BYTES", downloader_mod.STREAM_CHUNK_BYTES)):
            self.assertEqual(constants.get(name), value, name)


class CrawlResumeTests(_Tmp):
    """Interrupted crawls resume with nothing lost, also after remote deletions shift ranks."""

    def _interrupted_then_resumed(self, stop_rank: int, churn_pct: float, removed: int = 0) -> None:
        n = 2000
        zone = build_zone_at_epoch(n, 0)

        def fail_past(kind: str, offset: int) -> None:
            if kind == "query" and offset >= stop_rank:
                raise Fault("network down")

        zone.fault_hook = fail_past
        self.sync_once(zone)
        state = _query_one(self.db, "SELECT initial_crawl_done, crawl_offset FROM sync_zones WHERE source_id = 'icloud' AND zone_name = 'PrimarySync'")
        self.assertEqual(state[0], 0, "an interrupted crawl must not be marked done")
        self.assertGreaterEqual(state[1], min(stop_rank, n) - reading_mod.CRAWL_PAGE_SIZE)

        # While the app was closed: new photos, and many removals above the crawl cursor.
        zone = build_zone_at_epoch(n, 1, churn_pct=churn_pct)
        if removed:
            newer = [k for k in zone.live if k > n - stop_rank]
            zone.remove_permanently(random.Random(5).sample(newer, removed))
        self.sync_once(zone)  # finishes the crawl
        self.sync_once(zone)  # replays changes since the pre-crawl token
        self.assert_matches_remote(zone)

    def test_resume_after_interruption_at_many_points(self) -> None:
        with patch.object(reading_mod, "CRAWL_PAGE_SIZE", 50), patch.object(reading_mod, "DB_COMMIT_BATCH_SIZE", 100):
            for stop in (50, 400, 1150, 1950):
                with self.subTest(stop=stop):
                    self.tearDown()
                    self.setUp()
                    self._interrupted_then_resumed(stop, churn_pct=2.0)

    def test_resume_survives_more_remote_deletions_than_a_page(self) -> None:
        # 300 removals above the cursor shift every later asset up by six 50-item pages.
        # Resuming at the stored offset (or one page before it) would skip them for good.
        with patch.object(reading_mod, "CRAWL_PAGE_SIZE", 50), patch.object(reading_mod, "DB_COMMIT_BATCH_SIZE", 100):
            self._interrupted_then_resumed(1500, churn_pct=0.5, removed=300)

    def test_clean_crawl_makes_one_query_per_page(self) -> None:
        zone = FakeZone(count=900)
        with patch.object(reading_mod, "CRAWL_PAGE_SIZE", 50):
            self.sync_once(zone)
        self.assert_matches_remote(zone)
        # 49 new ranks per page (one overlap rank), plus the final probe; no gap rewinds.
        self.assertLessEqual(zone.rpc_counts["query"], -(-900 // 49) + 2)

    def test_dropped_crawl_page_is_read_again(self) -> None:
        """One blinked page is asked for again; the crawl still finishes with every photo."""
        zone = FakeZone(count=400)
        dropped = {"n": 0, "queries": 0}

        def drop_once(kind: str, offset: int) -> None:
            if kind != "query":
                return
            dropped["queries"] += 1
            # The third page, whichever offset the walk asks for. Once only.
            if dropped["queries"] == 3 and dropped["n"] == 0:
                dropped["n"] += 1
                raise requests.ConnectionError("dropped")

        zone.fault_hook = drop_once
        with patch.object(reading_mod, "CRAWL_PAGE_SIZE", 50):
            self.sync_once(zone)
        self.assertEqual(dropped["n"], 1)
        self.assert_matches_remote(zone)
        state = _query_one(
            self.db,
            "SELECT initial_crawl_done FROM sync_zones WHERE source_id = 'icloud' AND zone_name = 'PrimarySync'",
        )
        self.assertEqual(state[0], 1)

    def test_crawl_continues_past_stale_total_when_photos_arrive_mid_crawl(self) -> None:
        zone = FakeZone(count=600)
        added = []

        def add_during_crawl(kind: str, offset: int) -> None:
            if kind == "query" and offset >= 300 and not added:
                added.append(zone.add_new(40))

        zone.fault_hook = add_during_crawl
        with patch.object(reading_mod, "CRAWL_PAGE_SIZE", 50):
            self.sync_once(zone)
            self.sync_once(zone)
        self.assert_matches_remote(zone)

    def test_crawl_survives_sigkill_and_churn_between_runs(self) -> None:
        # Real crashes: child processes SIGKILLed at random points, remote churn between runs.
        db = self.tmp / "catalog.db"
        rng = random.Random(3)
        # One sync may find all the churn's deletions: 485, too few for the mass-delete guard to hold.
        n, churn_pct = 3000, 4.0
        env = dict(os.environ)
        for epoch in range(3):
            proc = subprocess.Popen(
                [sys.executable, str(HARNESS), "--child-crawl", str(db), "--assets", str(n),
                 "--epoch", str(epoch), "--churn", str(churn_pct), "--child-rpc-ms", "15"],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env,
            )
            time.sleep(rng.uniform(0.4, 0.9))
            if proc.poll() is None:
                proc.send_signal(signal.SIGKILL)
            proc.wait()
        for _ in range(2):
            rc = subprocess.call(
                [sys.executable, str(HARNESS), "--child-crawl", str(db), "--assets", str(n),
                 "--epoch", "3", "--churn", str(churn_pct)],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env,
            )
            self.assertEqual(rc, 0)
        self.assert_matches_remote(build_zone_at_epoch(n, 3, churn_pct=churn_pct))


def _crawl_thread() -> bool:
    return threading.current_thread().name.startswith("chitra-crawl")


class _Queries:
    """The crawl's page queries against a fake on a slow link: what started, ended or was
    throttled, in order, with how many ran at once; and every wait the crawl asked for,
    recorded instead of slept."""

    def __init__(self, hold: float = 0.03) -> None:
        self.hold = hold
        self.lock = threading.Lock()
        self.running = 0
        # ("start", offset, running, on_crawl_thread), ("end", offset, ...), ("429", offset, ...),
        # ("wait", seconds, running, False)
        self.log: list[tuple[str, float, int, bool]] = []
        self.before: Any = None  # called with the offset as a query starts; may raise
        self.shape: Any = None  # offset, assets -> the assets the query answers
        self.ended: dict[int, threading.Event] = {}
        queries = self
        original = FakeAlbum._get_photos_at

        def get_at(album: FakeAlbum, offset: int, direction: Any, page_size: int) -> Any:
            queries._note("start", offset, +1)
            try:
                if queries.before is not None:
                    queries.before(offset)
                time.sleep(queries.hold)
                assets = list(original(album, offset, direction, page_size))
                return iter(queries.shape(offset, assets) if queries.shape else assets)
            finally:
                queries._note("end", offset, -1)
                queries.ended.setdefault(offset, threading.Event()).set()

        def wait(stopping: Any, seconds: float) -> bool:
            queries._note("wait", seconds, 0)
            return True

        self._patches = (patch.object(FakeAlbum, "_get_photos_at", get_at),
                         patch.object(reading_mod, "_wait_unless", wait))

    def __enter__(self) -> "_Queries":
        for p in self._patches:
            p.start()
        return self

    def __exit__(self, *exc: Any) -> None:
        for p in self._patches:
            p.stop()

    def _note(self, kind: str, value: float, delta: int) -> None:
        with self.lock:
            self.running += delta
            self.log.append((kind, value, self.running, _crawl_thread()))

    def throttled(self, offset: int) -> None:
        with self.lock:
            self.log.append(("429", offset, self.running, _crawl_thread()))

    def peak(self, since: int = 0) -> int:
        return max((n for kind, _, n, _ in self.log[since:] if kind == "start"), default=0)

    def index(self, kind: str) -> int:
        return next(i for i, entry in enumerate(self.log) if entry[0] == kind)

    def waits(self) -> list[float]:
        return [v for kind, v, _, _ in self.log if kind == "wait"]


class CrawlPipelineTests(_Tmp):
    """A slow link overlaps at most CRAWL_IN_FLIGHT page queries; a throttle waits and goes serial."""

    def _done(self) -> int:
        return _query_one(
            self.db,
            "SELECT initial_crawl_done FROM sync_zones WHERE source_id = 'icloud' AND zone_name = 'PrimarySync'",
        )[0]

    def test_at_most_four_page_queries_in_flight(self) -> None:
        zone = FakeZone(count=800)
        with _Queries() as q, patch.object(reading_mod, "CRAWL_PAGE_SIZE", 50):
            self.sync_once(zone)
        self.assert_matches_remote(zone)
        # The owner's limit: more at once risks iCloud throttling or blocking the account.
        self.assertLessEqual(q.peak(), 4)
        self.assertGreater(q.peak(), 1, "pages did not overlap")

    def _throttle_once(self, zone: FakeZone, q: _Queries, exc: Exception, *, again: bool = False) -> list[int]:
        """Throttle the first page fetched ahead at rank 147 or later; with ``again`` also the next query."""
        hit: list[int] = []

        def before(offset: int) -> None:
            if not hit and offset >= 147 and (_crawl_thread() or reading_mod.CRAWL_IN_FLIGHT == 1):
                hit.append(offset)
                q.throttled(offset)
                raise exc
            if again and hit and len(hit) == 1 and q.waits():
                hit.append(offset)
                q.throttled(offset)
                raise PhotosRateLimited("slow down again", retry_after=None)

        q.before = before
        return hit

    def test_a_throttled_crawl_waits_as_asked_then_goes_one_page_at_a_time(self) -> None:
        cases = (
            ("retry-after", PhotosRateLimited("slow down", retry_after=7.0), 7.0, 4),
            ("no retry-after", PyiCloudAPIResponseException("Too Many Requests", 429), 30.0, 4),
            ("serial", PhotosRateLimited("slow down", retry_after=7.0), 7.0, 1),
        )
        for name, exc, wait_s, in_flight in cases:
            with self.subTest(name):
                self.tearDown()
                self.setUp()
                zone = FakeZone(count=800)
                with _Queries() as q, patch.object(reading_mod, "CRAWL_PAGE_SIZE", 50), \
                        patch.object(reading_mod, "CRAWL_IN_FLIGHT", in_flight):
                    hit = self._throttle_once(zone, q, exc)
                    sink = self.sync_once(zone)
                self.assertEqual(len(hit), 1)
                self.assertEqual(q.waits(), [wait_s])
                at_429, at_wait = q.index("429"), q.index("wait")
                # Nothing was being asked while the crawl waited.
                self.assertEqual(q.log[at_wait][2], 0)
                # Only queries already let through when the 429 came may start before the wait.
                between = [e for e in q.log[at_429:at_wait] if e[0] == "start"]
                self.assertLessEqual(len(between), reading_mod.CRAWL_IN_FLIGHT - 1)
                # After it: the page the crawl was at (a page not yet sent when the throttle was
                # known waits too), the throttled one among the next, one page at a time, never
                # on the pipeline.
                after = q.log[at_wait:]
                self.assertLessEqual(next(e for e in after if e[0] == "start")[1], hit[0])
                self.assertIn(hit[0], [e[1] for e in after if e[0] == "start"])
                self.assertEqual(q.peak(at_wait), 1)
                self.assertFalse(any(e[3] for e in after if e[0] == "start"))
                self.assertFalse(any(n == "error" for n, _ in sink.order))
                self.assert_matches_remote(zone)
                self.assertEqual(self._done(), 1)

    def test_a_second_throttle_stops_the_crawl_and_the_next_sync_finishes_it(self) -> None:
        zone = FakeZone(count=800)
        with _Queries() as q, patch.object(reading_mod, "CRAWL_PAGE_SIZE", 50):
            hit = self._throttle_once(zone, q, PhotosRateLimited("slow down", retry_after=7.0), again=True)
            sink = self.sync_once(zone)
            self.assertEqual(len(hit), 2)
            self.assertEqual(q.waits(), [7.0], "a second throttle is not waited out in this sync")
            codes = [e.get("code") for n, e in sink.order if n == "error"]
            self.assertEqual(codes, ["rate_limited"])
            self.assertEqual(self._done(), 0)
            q.before = None
            self.sync_once(zone)
        self.assert_matches_remote(zone)
        self.assertEqual(self._done(), 1)

    def test_a_crawl_writes_many_photos_with_one_statement(self) -> None:
        # Each statement that writes assets or masters costs a savepoint, spilled to a file (_insert_rows).
        srv, _, _ = make_server(self.tmp, [FakeZone(count=1000)])
        try:
            statements: list[str] = []
            with srv.db._lock:
                srv.db._conn.set_trace_callback(statements.append)
            srv._run_sync("incremental")
            with srv.db._lock:
                srv.db._conn.set_trace_callback(None)
            # A trigger traces the statement that fired it again.
            starts = [sql.split("(")[0].strip() for sql, _ in itertools.groupby(statements)]
            self.assertEqual(_query_one(self.db, "SELECT COUNT(*) FROM assets")[0], 1000)
            for table in ("assets", "masters"):
                self.assertLessEqual(starts.count(f"INSERT INTO {table}"), 10)
                self.assertGreater(starts.count(f"INSERT INTO {table}"), 0)
        finally:
            srv.shutdown()

    def test_a_failed_page_write_stops_the_crawl_workers(self) -> None:
        zone = FakeZone(count=800)
        srv, _, service = make_server(self.tmp, [zone])
        srv._sync_session = srv._current_session()  # as _run_sync sets it before a crawl
        lib = service.library("PrimarySync")
        writes = {"n": 0}
        original = reading_mod.CloudKitReading._upsert_asset_batch

        def fail_second(self_: Any, *args: Any, **kwargs: Any) -> Any:
            writes["n"] += 1
            if writes["n"] == 2:
                raise sqlite3.OperationalError("disk I/O error")
            return original(self_, *args, **kwargs)

        try:
            with _Queries() as q, patch.object(reading_mod, "CRAWL_PAGE_SIZE", 50), \
                    patch.object(reading_mod, "DB_COMMIT_BATCH_SIZE", 50), \
                    patch.object(reading_mod.CloudKitReading, "_upsert_asset_batch", fail_second):
                with self.assertRaises(sqlite3.OperationalError):
                    srv._crawl_zone_newest_first("PrimarySync", lib)
                self.assertGreater(q.peak(), 1, "the pipeline was not running")
            self.assertEqual([t.name for t in threading.enumerate() if t.name.startswith("chitra-crawl")], [])
            self.assertEqual(q.running, 0)
        finally:
            srv.shutdown()

    def test_a_page_of_odd_size_keeps_the_pipeline_and_every_photo(self) -> None:
        # A page holds a few more or fewer assets than asked for (a master two assets
        # share, an asset left out): the walk leaves the offsets it fetched ahead.
        for extra in (1, -1):
            with self.subTest(extra=extra):
                self.tearDown()
                self.setUp()
                zone = FakeZone(count=800)
                odd: list[int] = []

                def shape(offset: int, assets: list, extra: int = extra) -> list:
                    if odd or offset < 147 or not _crawl_thread():
                        return assets
                    odd.append(offset)
                    if extra > 0:
                        with zone.lock:
                            key = zone.live[offset + len(assets)]
                        return assets + [type(assets[0])(zone, key)]
                    return assets[:-1]

                with _Queries() as q, patch.object(reading_mod, "CRAWL_PAGE_SIZE", 50):
                    q.shape = shape
                    self.sync_once(zone)
                self.assertEqual(len(odd), 1)
                self.assert_matches_remote(zone)
                odd_end = next(i for i, e in enumerate(q.log) if e[0] == "end" and e[1] == odd[0])
                # Past the pages already in flight when the odd page came, the overlap goes on.
                later = [i for i, e in enumerate(q.log) if i > odd_end and e[0] == "start"]
                self.assertGreater(len(later), 8)
                self.assertGreater(q.peak(later[4]), 1, "the crawl went serial after the odd page")
                self.assertLessEqual(q.peak(), 4)

    def test_a_rewind_mid_pipeline_keeps_every_photo(self) -> None:
        # Photos already stored are deleted in iCloud while pages are fetched ahead: every
        # later rank moves up, the walk rewinds, and the pages in flight are dropped.
        zone = FakeZone(count=800)
        removed: list[int] = []
        rewound: list[int] = []
        furthest = {"rank": 0}

        def before(offset: int) -> None:
            if not _crawl_thread() and removed and offset < furthest["rank"]:
                rewound.append(offset)
            furthest["rank"] = max(furthest["rank"], offset)
            if not removed and offset >= 245 and _crawl_thread():
                with zone.lock:
                    keys = list(zone.live[10:20])
                removed.extend(keys)
                zone.remove_permanently(keys)

        with _Queries() as q, patch.object(reading_mod, "CRAWL_PAGE_SIZE", 50):
            q.before = before
            self.sync_once(zone)
        self.assertEqual(len(removed), 10)
        self.assertTrue(rewound, "the walk did not rewind")
        self.assertEqual(sorted(zone.live_names() - db_active_names(self.db)), [])
        self.assertLessEqual(q.peak(), 4)
        self.sync_once(zone)  # the deletions come with the changes since the crawl began
        self.assert_matches_remote(zone)

    def test_a_page_fetched_ahead_from_an_older_snapshot_is_fetched_again(self) -> None:
        # Equal capture times: the frontier check cannot see a gap, only the overlap asset can.
        zone = FakeZone(count=800, step_sec=0)
        before_ids = zone.live_names()
        added: list[int] = []
        with _Queries() as q, patch.object(reading_mod, "CRAWL_PAGE_SIZE", 50):
            ended = q.ended.setdefault(147, threading.Event())

            def before(offset: int) -> None:
                # Page 98 is answered after page 147 and after three new photos moved every
                # rank down: 147 is from the older snapshot.
                if offset == 98 and not added and _crawl_thread():
                    ended.wait(10)
                    added.extend(zone.add_new(3))

            q.before = before
            self.sync_once(zone)
        self.assertEqual(len(added), 3, "the pipeline did not fetch pages 98 and 147 together")
        missing = before_ids - db_active_names(self.db)
        self.assertEqual(sorted(missing), [])
        self.assertLessEqual(q.peak(), 4)
        self.sync_once(zone)  # the new photos come with the changes since the crawl began
        self.assert_matches_remote(zone)


    def test_a_page_read_again_after_a_known_throttle_waits_for_it_first(self) -> None:
        # Page 196, fetched ahead, is throttled; then page 147's connection drops. The crawl
        # asks for 147 again only after waiting out the 429 the pipeline already met.
        zone = FakeZone(count=800)
        recorded = threading.Event()
        hit: list[int] = []
        dropped: list[int] = []
        original = reading_mod._PageAhead._fetch_once

        def fetch_once(ahead: Any, offset: int) -> list:
            try:
                return original(ahead, offset)
            finally:
                if ahead.halt() is not None:
                    recorded.set()

        def before(offset: int) -> None:
            if offset == 196 and _crawl_thread() and not hit:
                # After pages 49 and 98 were answered, so the crawl takes them both.
                for page in (49, 98):
                    q.ended.setdefault(page, threading.Event()).wait(10)
                hit.append(offset)
                q.throttled(offset)
                raise PhotosRateLimited("slow down", retry_after=7.0)
            if offset == 147 and _crawl_thread() and not dropped:
                dropped.append(offset)
                recorded.wait(10)
                raise requests.ConnectionError("dropped")

        with _Queries() as q, patch.object(reading_mod, "CRAWL_PAGE_SIZE", 50), \
                patch.object(reading_mod._PageAhead, "_fetch_once", fetch_once):
            q.before = before
            sink = self.sync_once(zone)
        self.assertEqual((hit, dropped), ([196], [147]))
        at_429 = q.index("429")
        at_wait = next(i for i, e in enumerate(q.log) if e[0] == "wait" and e[1] == 7.0)
        self.assertEqual([e[1] for e in q.log[at_429:at_wait] if e[0] == "start" and not e[3]], [],
                         "the crawl asked iCloud for a page after a known throttle, before waiting")
        self.assertEqual(q.waits(), [0.5, 7.0])
        self.assertEqual(next(e for e in q.log[at_wait:] if e[0] == "start")[1], 147)
        self.assertFalse(any(n == "error" for n, _ in sink.order))
        self.assert_matches_remote(zone)
        self.assertEqual(self._done(), 1)

    def test_a_refusal_met_by_a_dropped_page_ends_the_crawl(self) -> None:
        # Page 196, fetched ahead, is refused (401); page 147 holds one asset more than asked
        # for, so the walk leaves the offsets fetched ahead and drops 196 unread. The refusal
        # still ends the crawl as a serial one would, and nothing more is asked of iCloud.
        zone = FakeZone(count=800)
        settled = threading.Event()
        ahead_too = {245: threading.Event(), 294: threading.Event()}  # the other two pages in flight
        refused: list[int] = []
        known_at: list[int] = []
        original = reading_mod._PageAhead._fetch_once

        def fetch_once(ahead: Any, offset: int) -> list:
            try:
                return original(ahead, offset)
            finally:
                if offset == 196 and refused and not settled.is_set():
                    with q.lock:  # the pipeline has seen the 401 by now
                        known_at.append(len(q.log))
                    settled.set()

        def before(offset: int) -> None:
            if offset in ahead_too:
                ahead_too[offset].set()
            if offset == 196 and _crawl_thread() and not refused:
                # After pages 49 and 98 were answered, so the crawl takes them both.
                for page in (49, 98):
                    q.ended.setdefault(page, threading.Event()).wait(10)
                # Asked for before the refusal, so they don't count as asked for after it.
                for started in ahead_too.values():
                    self.assertTrue(started.wait(10), "a page in flight never started")
                refused.append(offset)
                raise PhotosAuthError("HTTP 401: unauthorized")

        def shape(offset: int, assets: list) -> list:
            if offset != 147 or not _crawl_thread():
                return assets
            settled.wait(10)  # answered after 196 was refused
            with zone.lock:
                key = zone.live[offset + len(assets)]
            return assets + [type(assets[0])(zone, key)]

        with _Queries() as q, patch.object(reading_mod, "CRAWL_PAGE_SIZE", 50), \
                patch.object(reading_mod._PageAhead, "_fetch_once", fetch_once):
            q.before, q.shape = before, shape
            sink = self.sync_once(zone)
        self.assertEqual((refused, len(known_at)), ([196], 1))
        self.assertEqual([e[1] for e in q.log[known_at[0]:] if e[0] == "start"], [],
                         "the crawl asked iCloud for a page after the session was refused")
        states = [e["state"] for name, e in sink.order if name == "auth_state"]
        self.assertIn("session_expired", states)
        self.assertFalse(any(n == "error" for n, _ in sink.order))
        self.assertEqual(self._done(), 0)
        # Every page up to the odd one is kept; the walk stopped where it left the pages fetched ahead.
        self.assertEqual(len(db_active_names(self.db)), 198)

    def test_a_dropped_page_fetched_ahead_shares_the_retry_budget(self) -> None:
        # The worker's attempt is the page's first try: two more, after 0.5 s and 1 s.
        for name, always in (("every attempt drops", True), ("only the worker's drops", False)):
            with self.subTest(name):
                self.tearDown()
                self.setUp()
                zone = FakeZone(count=800)

                def before(offset: int, always: bool = always) -> None:
                    if offset == 147 and (always or _crawl_thread()):
                        raise requests.ConnectionError("dropped")

                with _Queries() as q, patch.object(reading_mod, "CRAWL_PAGE_SIZE", 50):
                    q.before = before
                    sink = self.sync_once(zone)
                asked = [e for e in q.log if e[0] == "start" and e[1] == 147]
                self.assertTrue(asked[0][3], "page 147 was not fetched ahead")
                codes = [e.get("code") for n, e in sink.order if n == "error"]
                if always:
                    self.assertEqual(len(asked), reading_mod.CRAWL_PAGE_TRIES)
                    self.assertEqual(q.waits(), [0.5, 1.0])
                    self.assertEqual(codes, ["network"])
                    self.assertEqual(self._done(), 0)
                else:
                    self.assertEqual(len(asked), 2)
                    self.assertEqual(q.waits(), [0.5])
                    self.assertEqual(codes, [])
                    self.assert_matches_remote(zone)
                    self.assertEqual(self._done(), 1)


class PageAheadTests(unittest.TestCase):
    """Pages dropped from the pipeline are never asked for once they are dropped."""

    def test_dropped_and_missed_pages_never_start(self) -> None:
        release = threading.Event()
        began = threading.Semaphore(0)
        started: list[int] = []
        lock = threading.Lock()

        def fetch(offset: int) -> list:
            with lock:
                started.append(offset)
            began.release()
            release.wait(10)
            return [offset]

        for how in ("drop", "miss"):
            with self.subTest(how):
                release.clear()
                started.clear()
                ahead = reading_mod._PageAhead(fetch, stop=lambda: False, limit=2)
                try:
                    ahead.schedule_from(0, 10, 1000)  # 0 and 10: both workers busy
                    self.assertTrue(began.acquire(timeout=10) and began.acquire(timeout=10))
                    ahead.drop()  # running: they finish, unread
                    ahead.schedule_from(100, 10, 1000)  # 100 and 110 queue behind them
                    if how == "drop":
                        ahead.drop()
                    else:
                        self.assertIsNone(ahead.take(500))
                    release.set()
                    ahead._pool.shutdown(wait=True)  # whatever is still queued runs now
                finally:
                    ahead.close()
                self.assertEqual(sorted(started), [0, 10])


class DeltaTests(_Tmp):
    """changes/zone deltas: paged, bounded, checkpointed and coalesced."""

    def _crawled(self, n: int = 1500) -> FakeZone:
        zone = FakeZone(count=n)
        self.sync_once(zone)
        return zone

    def _big_delta(self, zone: FakeZone) -> None:
        rng = random.Random(9)
        zone.add_new(1200)
        zone.set_favorite(zone.random_live_keys(rng, 600))
        zone.edit(zone.random_live_keys(rng, 300))
        zone.remove_permanently(zone.random_live_keys(rng, 300))
        zone.soft_delete(zone.random_live_keys(rng, 400))

    def test_only_a_sync_that_wrote_something_moves_the_revision(self) -> None:
        # The app reads the library again after a sync whose revision moved (#824): one that found nothing
        # new must not move it, and every sort of change must.
        zone = FakeZone(count=60)
        shared = FakeZone("SharedSync-1", count=60, prefix="s")
        zone.add_album("A", zone.live[:5].tolist())
        srv, _, _ = make_server(self.tmp, [zone, shared])
        try:
            def synced() -> int:
                srv._run_sync("incremental")
                with contextlib.closing(sqlite3.connect(self.db)) as con:
                    return con.execute("SELECT revision FROM catalog_revision").fetchone()[0]

            synced()
            at = synced()  # the passes that follow a first sync are over
            for what, change in (
                ("favorite", lambda: zone.set_favorite([zone.live[3]])),
                ("edit", lambda: zone.edit([zone.live[4]])),
                ("new photo", lambda: zone.add_new(1)),
                ("Recently Deleted", lambda: zone.soft_delete([zone.live[9]])),
                ("gone", lambda: shared.remove_permanently([shared.live[9]])),
                ("album renamed", lambda: zone.rename_album("A", "Trip")),
                ("photo in an album", lambda: zone.add_to_album("A", [zone.live[20]])),
                ("photo out of an album", lambda: zone.remove_from_album("A", [zone.live[20]])),
            ):
                with self.subTest(what):
                    self.assertEqual(synced(), at)
                    change()
                    moved = synced()
                    self.assertGreater(moved, at)
                    at = moved
            self.assertEqual(synced(), at)
        finally:
            srv.shutdown()

    def test_what_a_sync_reports_counts_photos_not_moves_of_the_revision(self) -> None:
        zone = self._crawled(60)
        srv, sink, _ = make_server(self.tmp, [zone])
        try:
            srv._run_sync("incremental")
            for change, told in ((lambda: zone.add_new(3), 3), (lambda: zone.set_favorite(list(zone.live[5:7])), 2)):
                sink.batches.clear()
                change()
                srv._run_sync("incremental")
                self.assertEqual(sum(b["inserted"] + b["updated"] for b in sink.batches), told)
        finally:
            srv.shutdown()

    def test_large_delta_applied_in_bounded_chunks_with_coalesced_batches(self) -> None:
        zone = self._crawled()
        self._big_delta(zone)
        srv, sink, _ = make_server(self.tmp, [zone])
        lookups: list[int] = []
        real = srv._batch_lookup_assets

        def spy(lib, zone_name, items, **kw):
            lookups.append(len(items))
            return real(lib, zone_name, items, **kw)

        srv._batch_lookup_assets = spy  # type: ignore[method-assign]
        try:
            # Summed until something sends them, however slow the machine is: not for each second that passes.
            with patch.object(reading_mod, "CHANGES_APPLY_CHUNK", 200), \
                 patch.object(server_mod, "CATALOG_BATCH_MIN_INTERVAL_SEC", float("inf")):
                srv._run_sync("incremental")
        finally:
            srv.shutdown()
        self.assert_matches_remote(zone)
        # Bounded memory: never more than one chunk of changed assets resolved at once.
        self.assertTrue(lookups)
        self.assertLessEqual(max(lookups), 200)
        # Coalesced: a handful of catalog_batch events, totals still exact.
        self.assertLessEqual(len(sink.batches), 4, sink.batches)
        self.assertGreater(sum(b["inserted"] for b in sink.batches), 0)
        deleted = _query_one(self.db, "SELECT COUNT(*) FROM assets WHERE is_deleted = 1")[0]
        # Every deletion is reported. (upsert_asset_batch's counts are approximate for rows
        # that arrive already deleted; tombstone counts are exact, see the mass-delete test.)
        self.assertGreaterEqual(sum(b["deleted"] for b in sink.batches), deleted)

    def test_interrupted_delta_keeps_progress_and_resumes_from_checkpoint(self) -> None:
        zone = self._crawled()
        self._big_delta(zone)
        total_pages = -(-len(zone.changes) // zone.changes_page)
        calls = {"n": 0}

        def fail_on_page(kind: str, offset: int) -> None:
            if kind == "changes":
                calls["n"] += 1
                if calls["n"] == 8:
                    raise Fault("network down")

        zone.fault_hook = fail_on_page
        queries_before = zone.rpc_counts["query"]
        # Chunks larger than the delta: only the error path can apply and checkpoint.
        with patch.object(reading_mod, "CHANGES_APPLY_CHUNK", 10**6), patch.object(reading_mod, "TOMBSTONE_APPLY_CHUNK", 10**6):
            self.sync_once(zone)
        token = _query_one(self.db, "SELECT sync_token FROM sync_zones WHERE source_id = 'icloud' AND zone_name = 'PrimarySync'")[0]
        # The 8th page request failed: pages 1-7 were read, and page 6 is the last one
        # known to be read in full, so its token is the checkpoint.
        self.assertEqual(zone.token_pos(token), 6 * zone.changes_page, "checkpoint after the last full page")
        # No fallback to a full crawl after a mid-delta network error.
        self.assertEqual(zone.rpc_counts["query"], queries_before)

        zone.fault_hook = None
        calls["n"] = 0
        before = zone.rpc_counts["changes"]
        self.sync_once(zone)
        self.assertLess(zone.rpc_counts["changes"] - before, total_pages, "resumed from the checkpoint")
        self.assert_matches_remote(zone)

    def _token(self) -> str:
        return _query_one(self.db, "SELECT sync_token FROM sync_zones WHERE zone_name = 'PrimarySync'")[0]

    def _failing_delta(self, exc: Exception, *, page: int, chunk: int, fail_from: int = 1) -> tuple[FakeZone, EventSink]:
        """6 new photos that need a lookup (12 change records) plus a deletion, with lookups failing
        from the Nth on."""
        zone = FakeZone(count=250, changes_page=page)
        self.sync_once(zone)
        zone.remove_permanently([100])
        zone.add_new_without_fields(6)
        lookups = 0

        def hook(kind: str, offset: int) -> None:
            nonlocal lookups
            if kind == "lookup":
                lookups += 1
                if lookups >= fail_from:
                    raise exc

        zone.fault_hook = hook
        with patch.object(reading_mod, "CHANGES_APPLY_CHUNK", chunk):
            sink = self.sync_once(zone)
        zone.fault_hook = None
        return zone, sink

    def test_failed_lookup_keeps_changes_pending_until_the_next_sync(self) -> None:
        cases = [
            # page, chunk: several pages in one flush, a chunk ending mid-page, one page for all
            (exc, page, chunk)
            for exc in (PhotosApiError("HTTP 503", status=503), PhotosAuthError("HTTP 401: unauthorized"))
            for page, chunk in ((3, 500), (3, 4), (200, 500))
        ]
        for exc, page, chunk in cases:
            with self.subTest(exc=str(exc), page=page, chunk=chunk):
                self.tearDown()
                self.setUp()
                zone, sink = self._failing_delta(exc, page=page, chunk=chunk)
                self.assertEqual(zone.token_pos(self._token()), 0, "nothing was applied")
                auth = isinstance(exc, PhotosAuthError)
                states = [e["state"] for name, e in sink.order if name == "auth_state"]
                self.assertEqual("session_expired" in states, auth)
                # The UI must not take the failure for a finished sync.
                self.assertEqual(any(name == "error" for name, _ in sink.order), not auth)
                queries = zone.rpc_counts["query"]
                self.sync_once(zone)
                self.assert_matches_remote(zone)
                self.assertEqual(zone.rpc_counts["query"], queries, "recovered without a crawl")

    def test_failure_after_an_applied_chunk_resumes_at_its_checkpoint(self) -> None:
        # Lookups 1-2 apply the first chunk; the second chunk fails.
        zone, _ = self._failing_delta(PhotosApiError("HTTP 503", status=503), page=3, chunk=2, fail_from=3)
        pos = zone.token_pos(self._token())
        assert pos is not None
        self.assertGreater(pos, 0)
        applied = {name for name, _, _ in zone.changes[:pos] if name.startswith("A")} - {zone.asset_name(100)}
        self.assertLessEqual(applied, db_active_names(self.db), "only applied pages are checkpointed")
        self.sync_once(zone)
        self.assert_matches_remote(zone)

    def test_record_throttled_inside_a_successful_lookup_stays_pending(self) -> None:
        zone = self._crawled(250)
        zone.add_new_without_fields(1)
        srv, _, service = make_server(self.tmp, [zone])
        client = service.library("PrimarySync").all._client
        try:
            throttled = SimpleNamespace(records=[SimpleNamespace(recordName="A0000250", serverErrorCode="THROTTLED")])
            with patch.object(client, "lookup", return_value=throttled):
                srv._run_sync("incremental")
            self.assertEqual(zone.token_pos(self._token()), 0)
            srv._run_sync("incremental")
        finally:
            srv.shutdown()
        self.assert_matches_remote(zone)

    def test_shutdown_during_a_lookup_does_not_skip_the_rest_of_the_delta(self) -> None:
        zone = self._crawled(250)
        zone.add_new_without_fields(60)  # three lookup batches
        srv, _, _ = make_server(self.tmp, [zone])
        zone.fault_hook = lambda kind, offset: srv._stop_event.set() if kind == "lookup" else None
        try:
            srv._run_sync("incremental")
        finally:
            srv.shutdown()
        zone.fault_hook = None
        self.sync_once(zone)
        self.assert_matches_remote(zone)

    def test_unreachable_icloud_is_not_a_stale_token(self) -> None:
        # A crawl replaces the token and cannot see what was deleted since the old one.
        offline = PhotosApiError("Request failed to iCloud")
        offline.__cause__ = requests.ConnectionError()
        for exc in (PhotosApiError("HTTP 503", status=503), offline):
            with self.subTest(exc=str(exc)):
                self.tearDown()
                self.setUp()
                zone = self._crawled(250)
                zone.remove_permanently([7])
                queries = zone.rpc_counts["query"]

                def hook(kind: str, offset: int, exc: Exception = exc) -> None:
                    if kind == "changes":
                        raise exc

                zone.fault_hook = hook
                sink = self.sync_once(zone)
                self.assertTrue(any(name == "error" for name, _ in sink.order))
                self.assertEqual(zone.rpc_counts["query"], queries, "no crawl")
                zone.fault_hook = None
                self.sync_once(zone)
                self.assert_matches_remote(zone)

    def test_mass_delete_is_held_then_applied_in_short_transactions(self) -> None:
        zone = self._crawled(3000)
        victims = zone.random_live_keys(random.Random(4), 1800)  # 60% of the library
        zone.remove_permanently(victims)
        srv, sink, _ = make_server(self.tmp, [zone])
        try:
            srv.db.reset_txn_stats()
            srv._run_sync("incremental")
            self.assertEqual(sum(d for _, d in _all_rows(self.db)), 0, "held by the mass-delete guard")
            srv._write_apply_deletions(srv.db.held_deletions()[1])
            stats = srv.db.txn_stats()
        finally:
            srv.shutdown()
        self.assert_matches_remote(zone)
        rows = _all_rows(self.db)
        self.assertEqual(len(rows), 3000, "rows are kept and marked deleted, never removed")
        self.assertEqual(sum(d for _, d in rows), 1800)
        self.assertEqual(sum(b["deleted"] for b in sink.batches), 1800, "each asset counted once")
        # 3600 tombstones (asset + master, untyped) in transactions of at most 500 names
        # (~4 ms of write lock each at 300k), not a few long write-lock holds.
        self.assertLessEqual(db_mod.TOMBSTONE_TXN_ROWS, 500)
        self.assertGreaterEqual(stats["count"], 3600 // 500)

    def test_deleted_master_records_mark_their_assets_deleted(self) -> None:
        zone = self._crawled(1200)
        victims = zone.random_live_keys(random.Random(6), 400)  # below the mass-delete guard
        zone.remove_permanently(victims, typed_masters=True)
        self.sync_once(zone)
        self.assert_matches_remote(zone)
        self.assertEqual(sum(d for _, d in _all_rows(self.db)), 400)

    def test_held_back_changes_go_out_while_later_pages_change_nothing(self) -> None:
        # A re-crawl where only the two newest pages hold changes: the second page's
        # change must not wait for the end of a long run of unchanged pages.
        zone = FakeZone(count=600)
        # Serial pages: the tail's delay is what gives the coalesce interval time to fire.
        # Overlapped fetches would sleep together and finish the tail inside one interval.
        with patch.object(reading_mod, "CRAWL_PAGE_SIZE", 50), patch.object(reading_mod, "DB_COMMIT_BATCH_SIZE", 50), \
                patch.object(reading_mod, "CRAWL_IN_FLIGHT", 1):
            self.sync_once(zone)
            zone.edit([539, 349])  # ranks 60 and 250: two separate early flushes
            seen_at_slow_page: list[int] = []
            sink = EventSink()

            def slow_old_pages(kind: str, offset: int) -> None:
                if kind == "query" and offset >= 300:
                    time.sleep(0.15)
                    seen_at_slow_page.append(len(sink.batches))

            zone.fault_hook = slow_old_pages
            with patch.object(server_mod, "CATALOG_BATCH_MIN_INTERVAL_SEC", 0.2):
                srv, sink, _ = make_server(self.tmp, [zone], sink)
                try:
                    srv._run_sync("full")
                finally:
                    srv.shutdown()
        self.assertEqual(sum(b["inserted"] for b in sink.batches), 2)
        # Both changes were sent before the crawl reached its last slow page.
        self.assertEqual(sum(b["inserted"] for b in sink.batches[: seen_at_slow_page[-1]]), 2)

    def _stand_in_delta(self, zone: FakeZone, *, fault_on_page: int = 0) -> tuple[list[str], list[tuple]]:
        """One incremental sync: the names it looked up, and the records it skipped."""
        srv, _, service = make_server(self.tmp, [zone])
        client = service.library("PrimarySync").all._client
        pages = 0

        def hook(kind: str, offset: int) -> None:
            nonlocal pages
            if kind == "changes":
                pages += 1
                if pages == fault_on_page:
                    raise Fault("network down")

        zone.fault_hook = hook
        try:
            with patch.object(client, "lookup", wraps=client.lookup) as lookup, \
                    patch.object(reading_mod.recording, "skipped") as skipped:
                srv._run_sync("incremental")
        finally:
            srv.shutdown()
            zone.fault_hook = None
        return [n for c in lookup.call_args_list for n in c.kwargs["record_names"]], skipped.call_args_list

    def test_stand_ins_of_shared_library_photos_are_not_looked_up(self) -> None:
        # Apple's devices keep changing the Personal zone's stand-ins of Shared Library photos (#793).
        zone = self._crawled(250)
        before = sorted(_all_rows(self.db))
        zone.touch_stand_ins([f"SHARED-{i}" for i in range(60)] * 2)
        looked_up, skipped = self._stand_in_delta(zone)
        self.assertEqual(looked_up, [])
        self.assertEqual(skipped, [], "not counted as photos iCloud didn't find")
        self.assertEqual(sorted(_all_rows(self.db)), before)
        self.assertEqual(self._token(), zone.token(), "the delta was read to its end")

    def test_a_stand_ins_tombstone_still_removes_the_photo_stored_in_the_personal_zone(self) -> None:
        # The photo moved to the Shared Library; the catalog still has it under PrimarySync (#741).
        zone = self._crawled(250)
        moved = zone.asset_name(7)
        zone.touch_stand_ins([moved, moved])
        zone.purge_stand_ins([moved])
        _, skipped = self._stand_in_delta(zone)  # its lookups are the deletion's own check
        self.assertEqual(skipped, [])
        self.assertEqual(_query_one(self.db, f"SELECT is_deleted, zone_name FROM assets WHERE asset_id = '{moved}'"),
                         (1, "PrimarySync"))
        self.assert_matches_remote(zone)

    def test_pages_mixing_stand_ins_and_photos_look_up_only_the_photos_and_checkpoint_as_before(self) -> None:
        zone = FakeZone(count=250, changes_page=10)
        self.sync_once(zone)
        zone.touch_stand_ins([f"SHARED-{i}" for i in range(15)])
        # Its asset and master records are the 16th and 17th, and need a lookup.
        (new,) = zone.add_new_without_fields(1)
        zone.touch_stand_ins([f"SHARED-{i}" for i in range(15, 30)])
        with patch.object(reading_mod, "CHANGES_APPLY_CHUNK", 5):
            # The 4th page request fails: pages 1-3 were read, page 2 is the last read in full.
            looked_up, _ = self._stand_in_delta(zone, fault_on_page=4)
            self.assertEqual(zone.token_pos(self._token()), 20)
            self.assertIn(zone.asset_name(new), db_active_names(self.db))
            self.assertEqual(set(looked_up), {zone.asset_name(new), zone.master_name(new)})
            looked_up, skipped = self._stand_in_delta(zone)
        self.assertEqual(looked_up, [], "the photo was applied before the checkpoint")
        self.assertEqual(skipped, [])
        self.assertEqual(self._token(), zone.token())
        self.assert_matches_remote(zone)

    def _assert_flushed_before_idle(self, sink: EventSink, rows: int) -> None:
        # The UI reloads when sync goes idle: no change may be held back past that point.
        self.assertEqual(sum(b["inserted"] for b in sink.batches), rows)
        idle_at = max(i for i, (name, ev) in enumerate(sink.order) if name == "sync_progress" and ev.get("phase") == "idle")
        last_batch = max(i for i, (name, _) in enumerate(sink.order) if name == "catalog_batch")
        self.assertLess(last_batch, idle_at)

    def test_catalog_batch_coalesced_and_flushed_before_idle(self) -> None:
        zone = FakeZone(count=900)
        with patch.object(reading_mod, "CRAWL_PAGE_SIZE", 50), patch.object(reading_mod, "DB_COMMIT_BATCH_SIZE", 50):
            sink = self.sync_once(zone)
        self.assertLessEqual(len(sink.batches), 3, "crawl pages are coalesced")
        self._assert_flushed_before_idle(sink, 900)

    def test_catalog_batch_flushed_before_idle_when_crawl_fails(self) -> None:
        zone = FakeZone(count=900)
        zone.fault_hook = lambda kind, offset: (_ for _ in ()).throw(Fault("down")) if kind == "query" and offset > 400 else None
        with patch.object(reading_mod, "CRAWL_PAGE_SIZE", 50), patch.object(reading_mod, "DB_COMMIT_BATCH_SIZE", 50):
            sink = self.sync_once(zone)
        self._assert_flushed_before_idle(sink, len(_all_rows(self.db)))


class DownloadQueueTests(_Tmp):
    """Thumbnail backfill: on-screen first, newest first, bounded, cancellable."""

    def _server(self, zone: FakeZone, workers: int = 8):
        self.sync_once(zone)
        zone.downloads.clear()
        zone.rpc_counts = {k: 0 for k in zone.rpc_counts}
        with patch.object(downloader_mod, "DOWNLOAD_WORKERS", workers), patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            srv, sink, _ = make_server(self.tmp, [zone])
        return srv, sink

    @staticmethod
    def _wait_drained(srv, timeout: float = 30.0) -> None:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline and srv._downloader.fetches_pending():
            time.sleep(0.01)

    def test_on_screen_request_preempts_backlog_including_already_queued_items(self) -> None:
        zone = FakeZone(count=2000)
        srv, sink = self._server(zone)
        try:
            zone.download_latency = 0.004
            zone.rpc_latency = 0.01
            rng = random.Random(1)
            backlog = [zone.asset_name(k) for k in rng.sample(range(1000), 600)]
            srv.handle_command({"cmd": "fetch_assets", "tier": "thumb", "priority": "normal", "asset_ids": backlog})
            time.sleep(0.05)
            # On screen now: 6 fresh assets and 6 already sitting in the backlog.
            fresh = [zone.asset_name(k) for k in range(1500, 1506)]
            viewport = fresh + backlog[-6:]
            t0 = time.monotonic()
            srv.handle_command({"cmd": "fetch_assets", "tier": "thumb", "priority": "high", "asset_ids": viewport})
            done = sink.wait_ready(set(viewport), 30)
            self.assertIsNotNone(done)
            backlog_done = sum(1 for t, aid, _ in sink.ready if t <= done and aid not in viewport)
            # 8 workers at ~4 ms per download: the viewport is served within a few rounds,
            # not after the 600-item backlog (old behaviour: ~590 backlog items first).
            self.assertLess(backlog_done, 150, f"viewport waited for {backlog_done} backlog downloads")
            self.assertLess(done - t0, 2.0)
            self._wait_drained(srv)
            # Resolved near the head of the queue only, so each asset is looked up once
            # (asset + master record) in batches. Resolving the whole backlog up front lets
            # the 200-entry live-asset cache evict them, and they get looked up again.
            self.assertLessEqual(zone.lookup_names, 2 * len(zone.downloads) + 16)
            # Batch size depends on how many downloads finish during one resolver round,
            # which is thread scheduling: ~40 RPCs here usually, 139 once on a loaded CI
            # runner. Evicted lookups fall back to about one RPC per download (>= 600), so
            # the bound sits between the two regimes instead of at the typical value.
            self.assertLess(zone.rpc_counts["lookup"], len(zone.downloads) // 2,
                            "lookups are no longer batched")
        finally:
            srv.shutdown()

    def test_backfill_runs_newest_first(self) -> None:
        zone = FakeZone(count=800)
        srv, sink = self._server(zone, workers=1)
        try:
            ids = [zone.asset_name(k) for k in random.Random(2).sample(range(800), 200)]
            srv._auth_ready.clear()  # hold the worker so the whole backlog is queued first
            srv.handle_command({"cmd": "fetch_assets", "tier": "thumb", "priority": "normal", "asset_ids": ids})
            srv._auth_ready.set()
            self._wait_drained(srv)
            order = [aid for _, aid, _ in sink.ready]
            self.assertEqual(sorted(order), sorted(ids))
            self.assertEqual(order, sorted(ids, reverse=True), "newest capture first")
        finally:
            srv.shutdown()

    def test_cancel_under_load_drops_queued_work_and_state(self) -> None:
        zone = FakeZone(count=5000)
        srv, sink = self._server(zone)
        try:
            zone.download_latency = 0.002
            ids = [zone.asset_name(k) for k in range(4999, 999, -1)]  # 4000 queued
            srv.handle_command({"cmd": "fetch_assets", "tier": "thumb", "priority": "normal", "asset_ids": ids})
            keep = ids[:100]
            srv.handle_command({"cmd": "cancel_fetches", "tier": "thumb", "asset_ids": ids[100:]})
            # A cancelled asset that scrolls back into view is fetched again.
            srv.handle_command({"cmd": "fetch_assets", "tier": "thumb", "priority": "high", "asset_ids": [ids[-1]]})
            self._wait_drained(srv)
            ready = {aid for _, aid, _ in sink.ready}
            self.assertTrue(set(keep) <= ready)
            self.assertIn(ids[-1], ready)
            self.assertLess(len(zone.downloads), 100 + 1 + 8 * 4, "cancelled work must not be downloaded")
            # Per-key state is released and the heap compacted: nothing grows with history.
            self.assertEqual(srv._downloader.fetches_pending(), 0)
            self.assertLess(len(srv._downloader._dl_heap), downloader_mod.QUEUE_COMPACT_MIN_STALE + 1)
            self.assertEqual(len(srv._downloader._dl_active), 0)
        finally:
            srv.shutdown()


if __name__ == "__main__":
    unittest.main()
