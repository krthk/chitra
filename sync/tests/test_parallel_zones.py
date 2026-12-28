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

from chitra_sync import reading as reading_mod
from chitra_sync import server as server_mod
from chitra_sync.probe import _discover_libraries
from chitra_sync.server import SyncServer
from fake_cloudkit import FakeZone
from scale_harness import make_server
from test_libraries import CloudKitHosts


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

            # A failed zone delta invalidates cached discovery so the next focus sync refreshes.
            hosts.requests.clear()
            hosts.failures["changes/zone"] = [(500, {"serverErrorCode": "INTERNAL_ERROR"})]
            srv._sync_trigger = "focus"
            srv._run_sync("incremental")
            self.assertEqual(len(hosts.sent("/zones/list")), 0)
            hosts.requests.clear()
            srv._sync_trigger = "focus"
            srv._run_sync("incremental")
            self.assertEqual(len(hosts.sent("/zones/list")), 2)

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
        self.assertGreaterEqual(changes_events["PrimarySync"][0], 3)
        self.assertGreaterEqual(changes_events["SharedSync-1"][0], 2)
        self.assertIsNone(changes_events["PrimarySync"][1])
        self.assertIsNone(changes_events["SharedSync-1"][1])

    def test_recently_deleted_runs_in_parallel_across_due_zones(self) -> None:
        primary = FakeZone(count=20, name="PrimarySync", prefix="P")
        shared = FakeZone(count=15, name="SharedSync-1", prefix="S")
        srv, _, _ = make_server(self.root, [primary, shared])
        self.addCleanup(srv.shutdown)
        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            srv._run_sync("incremental")

            primary.soft_delete([1, 2])
            shared.soft_delete([3])

            barrier = threading.Barrier(2, timeout=5.0)
            orig_rd = reading_mod._recently_deleted

            def barrier_rd(lib: object) -> object:
                album = orig_rd(lib)
                orig_get_at = album._get_photos_at

                def wrapped_get_at(*args: object, **kwargs: object):
                    if args and args[0] == 0:
                        barrier.wait()
                    return orig_get_at(*args, **kwargs)

                return SimpleNamespace(_get_photos_at=wrapped_get_at)

            with patch.object(reading_mod, "_recently_deleted", side_effect=barrier_rd):
                srv._run_sync("incremental")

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
