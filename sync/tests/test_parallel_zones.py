"""Parallel zone discovery, focus zones/list caching, and parallel multi-zone sync."""

from __future__ import annotations

import contextlib
import io
import sqlite3
import tempfile
import threading
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

from pyicloud.services.photos.exceptions import PhotosAuthError

from chitra_sync import reading as reading_mod
from chitra_sync import server as server_mod
from chitra_sync.probe import _discover_libraries
from chitra_sync.server import SyncServer
from fake_cloudkit import FakeZone
from scale_harness import make_server
from test_libraries import CloudKitHosts, OWNER, _zone


class ParallelZonesTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.root = Path(self._tmp.name)

    def test_discover_libraries_lists_private_and_shared_in_parallel(self) -> None:
        hosts = CloudKitHosts(str(self.root / "cookies"))
        barrier = threading.Barrier(2, timeout=5.0)
        orig_private = hosts.photos._private_client.zones_list
        orig_shared = hosts.photos._shared_client.zones_list

        def slow_private() -> object:
            barrier.wait()
            return orig_private()

        def slow_shared() -> object:
            barrier.wait()
            return orig_shared()

        with (
            patch.object(hosts.photos._private_client, "zones_list", side_effect=slow_private),
            patch.object(hosts.photos._shared_client, "zones_list", side_effect=slow_shared),
        ):
            libs = _discover_libraries(hosts.photos)

        self.assertEqual(set(libs), {"root", "shared:SharedSync-A", "shared:SharedSync-B"})

    def test_discover_libraries_private_refusal_does_not_wait_for_stalled_shared_scope(self) -> None:
        hosts = CloudKitHosts(str(self.root / "cookies"))
        shared_started = threading.Event()
        shared_done = threading.Event()
        release_shared = threading.Event()
        self.addCleanup(release_shared.set)

        def refuse_private() -> object:
            self.assertTrue(shared_started.wait(timeout=5.0))
            raise PhotosAuthError("401")

        def stalled_shared() -> object:
            shared_started.set()
            release_shared.wait(timeout=10.0)
            shared_done.set()
            return SimpleNamespace(zones=[])

        with (
            patch.object(hosts.photos._private_client, "zones_list", side_effect=refuse_private),
            patch.object(hosts.photos._shared_client, "zones_list", side_effect=stalled_shared),
        ):
            with self.assertRaises(PhotosAuthError):
                _discover_libraries(hosts.photos)
            self.assertFalse(shared_done.is_set())
        release_shared.set()
        self.assertTrue(shared_done.wait(timeout=5.0))

    def test_focus_sync_reuses_zones_list_within_ttl_and_refreshes_when_required(self) -> None:
        hosts = CloudKitHosts(str(self.root / "cookies"))
        hosts.photos_in["PrimarySync"] = ["P1"]
        hosts.photos_in["SharedSync-A"] = ["SA1"]
        hosts.photos_in["SharedSync-B"] = ["SB1"]
        out = io.StringIO()
        srv = SyncServer(
            db_path=self.root / "catalog.db",
            cache_dir=self.root / "cache",
            session_dir=self.root / "session",
            out_stream=out,
            err_stream=io.StringIO(),
        )
        self.addCleanup(srv.shutdown)
        srv.db.claim_library("", "synthetic")
        srv._api = SimpleNamespace(photos=hosts.photos)
        srv._auth_ready.set()

        now = [1000.0]

        def clock() -> float:
            return now[0]

        with (
            patch.object(reading_mod, "_boottime_sec", side_effect=clock),
            patch.object(server_mod, "_boottime_sec", side_effect=clock),
            patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0),
        ):
            # Initial manual sync discovers zones.
            srv._sync_trigger = "manual"
            srv._run_sync("incremental")
            self.assertEqual(len(hosts.sent("/zones/list")), 2)

            # Focus sync within TTL reuses cached libraries (0 zones/list calls).
            hosts.requests.clear()
            now[0] += reading_mod.LIBRARIES_REFRESH_TTL_SEC - 1.0
            srv._sync_trigger = "focus"
            srv._run_sync("incremental")
            self.assertEqual(len(hosts.sent("/zones/list")), 0)
            self.assertEqual(len(hosts.sent("/changes/zone")), 3)

            # Focus sync once TTL expires refreshes zones/list.
            hosts.requests.clear()
            now[0] += 2.0
            srv._sync_trigger = "focus"
            srv._run_sync("incremental")
            self.assertEqual(len(hosts.sent("/zones/list")), 2)

            # Manual sync within TTL still refreshes zones/list.
            hosts.requests.clear()
            srv._sync_trigger = "manual"
            srv._run_sync("incremental")
            self.assertEqual(len(hosts.sent("/zones/list")), 2)

            # Full sync on focus still refreshes zones/list.
            hosts.requests.clear()
            srv._sync_trigger = "focus"
            srv._run_sync("full")
            self.assertEqual(len(hosts.sent("/zones/list")), 2)

            # Partial discovery failure forces refresh on the next focus sync.
            hosts.requests.clear()
            hosts.zones_list_failing = {"shared"}
            srv._sync_trigger = "manual"
            srv._run_sync("incremental")
            self.assertIsNotNone(srv._scope_unlisted)
            hosts.zones_list_failing = set()
            hosts.requests.clear()
            srv._sync_trigger = "focus"
            srv._run_sync("incremental")
            self.assertEqual(len(hosts.sent("/zones/list")), 2)
            self.assertIsNone(srv._scope_unlisted)

            # A failed zone delta invalidates cached discovery even if paused before result processing.
            hosts.requests.clear()
            hosts.failures["changes/zone"] = [(500, {"serverErrorCode": "INTERNAL_ERROR"})]
            srv._sync_trigger = "focus"
            srv._run_sync("incremental")
            self.assertEqual(len(hosts.sent("/zones/list")), 0)
            self.assertIsNone(srv._libraries_discovered_at)
            hosts.requests.clear()
            srv._sync_trigger = "focus"
            srv._run_sync("incremental")
            self.assertEqual(len(hosts.sent("/zones/list")), 2)

            # Waiting album adds force fresh discovery on focus sync inside the TTL.
            hosts.requests.clear()
            with srv.db._write() as cur:
                cur.execute(
                    "INSERT INTO album_adds_waiting (album_id, asset_id, queued_epoch_ms) VALUES ('ALB', 'P1', 1000)"
                )
            with patch.object(srv, "_add_waiting"):
                srv._sync_trigger = "focus"
                srv._run_sync("incremental")
            self.assertEqual(len(hosts.sent("/zones/list")), 2)
            srv.db.clear_waiting_adds()

            # Waiting Shared Album posts force fresh discovery on focus sync inside the TTL.
            hosts.requests.clear()
            srv.db.wait_again("SH_ALB", "P1", 1000)
            with patch.object(srv, "_start_post_waiting"):
                srv._sync_trigger = "focus"
                srv._run_sync("incremental")
            self.assertEqual(len(hosts.sent("/zones/list")), 2)
            srv.db.drop_waiting_posts("SH_ALB")

    def test_cached_focus_stale_token_refreshes_discovery_before_crawl_and_skips_removed_zone(self) -> None:
        hosts = CloudKitHosts(str(self.root / "cookies"))
        hosts.photos_in["PrimarySync"] = ["P1"]
        hosts.photos_in["SharedSync-A"] = ["SA1"]
        hosts.shared_zones = []
        srv = SyncServer(
            db_path=self.root / "catalog.db",
            cache_dir=self.root / "cache",
            session_dir=self.root / "session",
            out_stream=io.StringIO(),
            err_stream=io.StringIO(),
        )
        self.addCleanup(srv.shutdown)
        srv.db.claim_library("", "synthetic")
        srv._api = SimpleNamespace(photos=hosts.photos)
        srv._auth_ready.set()

        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            srv._sync_trigger = "manual"
            srv._run_sync("incremental")

            # Simulate PrimarySync token expiring and SharedSync-A being removed from iCloud.
            # On the cached focus sync, stale tokens queue a clean discovery-backed rerun which
            # refreshes zones/list, saves the fresh token on crawl, and skips the removed zone.
            hosts.private_zones = [_zone("PrimarySync", OWNER, "tok-fresh-after-stale")]
            hosts.failures["changes/zone"] = [
                (400, {"serverErrorCode": "BAD_REQUEST", "reason": "stale token"}),
                (400, {"serverErrorCode": "BAD_REQUEST", "reason": "zone deleted"}),
                (400, {"serverErrorCode": "BAD_REQUEST", "reason": "stale token"}),
            ]
            hosts.requests.clear()
            srv.handle_command({"cmd": "sync_start", "mode": "incremental", "trigger": "focus"})
            srv._sync_thread.join(timeout=5.0)

        # Discovery ran before fallback crawl, saved the fresh token, and skipped removed SharedSync-A.
        self.assertEqual(len(hosts.sent("/zones/list")), 2)
        self.assertEqual(srv.db.get_zone_state("PrimarySync").sync_token, "tok-fresh-after-stale")
        queried_zones = {
            body["zoneID"]["zoneName"]
            for _, body in hosts.sent("/records/query")
            if body["query"]["recordType"] == "CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted"
        }
        self.assertEqual(queried_zones, {"PrimarySync"})

    def test_parallel_delta_refusal_ends_session_once_without_settling_deletions(self) -> None:
        primary = FakeZone(count=20, name="PrimarySync", prefix="P")
        shared = FakeZone(count=15, name="SharedSync-1", prefix="S")
        srv, sink, _ = make_server(self.root, [primary, shared])
        self.addCleanup(srv.shutdown)
        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            srv._run_sync("incremental")
            primary.remove_permanently([1])
            shared.add_new(1)
            srv._libraries_discovered_at = reading_mod._boottime_sec()

            barrier = threading.Barrier(2, timeout=5.0)
            orig_zone_changes = reading_mod._zone_changes

            def refusing_changes(lib: object, since: str):
                barrier.wait()
                zone_name = getattr(lib, "zone_id", {}).get("zoneName", "")
                if zone_name == "SharedSync-1":
                    raise PhotosAuthError("401 Unauthorized")
                yield from orig_zone_changes(lib, since)

            with patch.object(reading_mod, "_zone_changes", side_effect=refusing_changes):
                srv.handle_command({"cmd": "sync_start", "mode": "incremental"})
                srv._sync_thread.join(timeout=5.0)

        expired = [e for kind, e in sink.order if kind == "auth_state" and e.get("state") == "session_expired"]
        self.assertEqual(len(expired), 1)
        self.assertIsNone(srv._libraries_discovered_at)
        with contextlib.closing(sqlite3.connect(str(self.root / "catalog.db"))) as conn:
            deleted = conn.execute(
                "SELECT is_deleted FROM assets WHERE asset_id = ?", (primary.asset_name(1),)
            ).fetchone()[0]
        self.assertEqual(deleted, 0)

    def test_overlapping_manual_and_guest_sync_during_cached_focus_queues_fresh_discovery(self) -> None:
        hosts = CloudKitHosts(str(self.root / "cookies"))
        hosts.photos_in["PrimarySync"] = ["P1"]
        hosts.shared_zones = []
        out_events: list[tuple[object, dict[str, object]]] = []
        out_lock = threading.Lock()

        def send_event(payload: dict[str, object], clients: object) -> None:
            with out_lock:
                out_events.append((clients, dict(payload)))

        srv = SyncServer(
            db_path=self.root / "catalog.db",
            cache_dir=self.root / "cache",
            session_dir=self.root / "session",
            outlet=SimpleNamespace(send=send_event),
            err_stream=io.StringIO(),
        )
        self.addCleanup(srv.shutdown)
        srv.db.claim_library("", "synthetic")
        srv._api = SimpleNamespace(photos=hosts.photos)
        srv._auth_ready.set()

        in_focus_changes = threading.Event()
        release_focus = threading.Event()
        self.addCleanup(release_focus.set)
        orig_answer = hosts.answer
        blocked_once = [False]

        def gated_answer(request: object) -> object:
            if not blocked_once[0] and str(getattr(request, "url", "")).endswith("/changes/zone"):
                blocked_once[0] = True
                in_focus_changes.set()
                release_focus.wait(timeout=5.0)
            return orig_answer(request)

        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            # Initial sync populates cache so focus sync will reuse libraries.
            srv._run_sync("incremental")
            hosts.requests.clear()

            # Start a focus sync via handle_command and hold it inside changes/zone.
            hosts.answer = gated_answer  # type: ignore[method-assign]
            srv.handle_command({"cmd": "sync_start", "mode": "incremental", "trigger": "focus"})
            self.assertTrue(in_focus_changes.wait(timeout=5.0))

            # While cached focus sync is still reading, both a manual R and a guest sync arrive.
            guest = object()
            srv.handle_command({"cmd": "sync_start", "mode": "incremental"})
            srv.handle_command({"cmd": "sync_start", "id": 42}, guest)

            # Guest must not have been answered yet by the cached focus run.
            with out_lock:
                guest_early = [m for c, m in out_events if c == (guest,) and m.get("event") == "sync_ended"]
            self.assertEqual(guest_early, [])

            release_focus.set()
            srv._sync_thread.join(timeout=5.0)

        # The queued discovery-backed run executed zones/list and answered the guest afterward.
        self.assertGreaterEqual(len(hosts.sent("/zones/list")), 2)
        with out_lock:
            guest_done = [m for c, m in out_events if c == (guest,) and m.get("event") == "sync_ended"]
        self.assertEqual(len(guest_done), 1)
        self.assertTrue(guest_done[0]["ok"])

    def test_incremental_changes_zone_runs_in_parallel_across_zones(self) -> None:
        primary = FakeZone(count=20, name="PrimarySync", prefix="P")
        shared = FakeZone(count=15, name="SharedSync-1", prefix="S")
        srv, _, _ = make_server(self.root, [primary, shared])
        self.addCleanup(srv.shutdown)
        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            srv._run_sync("incremental")

            primary.add_new(3)
            shared.add_new(2)

            barrier = threading.Barrier(2, timeout=5.0)
            orig_zone_changes = reading_mod._zone_changes

            def barrier_changes(lib: object, since: str):
                barrier.wait()
                yield from orig_zone_changes(lib, since)

            recorded: list[tuple[str, str, int, object]] = []

            def capture_timed(ev: str, began: int, **fields: object) -> None:
                if ev == "zone":
                    recorded.append((
                        str(fields.get("zone", "")),
                        str(fields.get("how", "")),
                        int(fields.get("seen", 0) or 0),
                        fields.get("complete"),
                    ))

            with (
                patch.object(reading_mod, "_zone_changes", side_effect=barrier_changes),
                patch.object(reading_mod.recording, "clock", return_value=1),
                patch.object(reading_mod.recording, "timed", side_effect=capture_timed),
            ):
                srv._run_sync("incremental")

        with contextlib.closing(sqlite3.connect(str(self.root / "catalog.db"))) as conn:
            counts = dict(
                conn.execute(
                    "SELECT zone_name, COUNT(*) FROM assets WHERE is_deleted = 0 GROUP BY zone_name"
                ).fetchall()
            )
        self.assertEqual(counts, {"PrimarySync": 23, "SharedSync-1": 17})

        changes_events = {z: (seen, complete) for z, how, seen, complete in recorded if how == "changes"}
        self.assertEqual(set(changes_events), {"PrimarySync", "SharedSync-1"})
        # FakeZone.add_new() logs both CPLAsset and CPLMaster per photo (3*2=6 and 2*2=4).
        self.assertEqual(changes_events["PrimarySync"][0], 6)
        self.assertEqual(changes_events["SharedSync-1"][0], 4)
        self.assertIsNone(changes_events["PrimarySync"][1])
        self.assertIsNone(changes_events["SharedSync-1"][1])

    def test_recently_deleted_runs_in_parallel_across_due_zones(self) -> None:
        primary = FakeZone(count=20, name="PrimarySync", prefix="P")
        shared = FakeZone(count=15, name="SharedSync-1", prefix="S")
        srv, _, _ = make_server(self.root, [primary, shared])
        self.addCleanup(srv.shutdown)
        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            srv._run_sync("incremental")

            # Use log=False deletes plus an addition so the deletions come strictly from the
            # Recently Deleted listing (not from changes/zone), and both zones are due.
            primary.soft_delete([1, 2], log=False)
            primary.add_new(1)
            shared.soft_delete([3], log=False)
            shared.add_new(1)

            barrier = threading.Barrier(2, timeout=5.0)
            barrier_lock = threading.Lock()
            barrier_passed = [0]
            orig_rd = reading_mod._recently_deleted

            def barrier_rd(lib: object) -> object:
                album = orig_rd(lib)
                orig_get_at = album._get_photos_at

                def wrapped_get_at(*args: object, **kwargs: object):
                    if args and args[0] == 0:
                        barrier.wait()
                        with barrier_lock:
                            barrier_passed[0] += 1
                    return orig_get_at(*args, **kwargs)

                return SimpleNamespace(_get_photos_at=wrapped_get_at)

            with patch.object(reading_mod, "_recently_deleted", side_effect=barrier_rd):
                srv._run_sync("incremental")

        self.assertEqual(barrier_passed[0], 2)
        self.assertTrue(srv.db.get_zone_state("PrimarySync:RecentlyDeleted").initial_crawl_done)
        self.assertTrue(srv.db.get_zone_state("SharedSync-1:RecentlyDeleted").initial_crawl_done)
        with contextlib.closing(sqlite3.connect(str(self.root / "catalog.db"))) as conn:
            deleted = {
                (z, aid)
                for z, aid in conn.execute(
                    "SELECT zone_name, asset_id FROM assets WHERE is_deleted = 1 AND in_recently_deleted = 1"
                ).fetchall()
            }
        self.assertEqual(
            deleted,
            {
                ("PrimarySync", primary.asset_name(1)),
                ("PrimarySync", primary.asset_name(2)),
                ("SharedSync-1", shared.asset_name(3)),
            },
        )


if __name__ == "__main__":
    unittest.main()
