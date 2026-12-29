"""Network error propagation, transient retries, and offline download-queue backoff."""

from __future__ import annotations

import socket
import ssl
import tempfile
import time
import unittest
from pathlib import Path
from unittest.mock import patch

import requests
import urllib3.exceptions
from pyicloud.services.photos.exceptions import PhotosAuthError

from chitra_sync import downloader as downloader_mod
from chitra_sync import reading as reading_mod
from chitra_sync import server as server_mod
from chitra_sync.probe import _discover_libraries
from fake_cloudkit import FakeZone
from scale_harness import make_server
from test_libraries import CloudKitHosts


def _dns_error() -> requests.ConnectionError:
    cause = urllib3.exceptions.NameResolutionError(None, "ck.invalid", socket.gaierror(-3, "Temporary failure in name resolution"))
    return requests.ConnectionError(urllib3.exceptions.MaxRetryError(None, "/records/lookup", reason=cause))


class NetworkResilienceTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.root = Path(self._tmp.name)

    def test_error_classification(self) -> None:
        dns = _dns_error()
        self.assertTrue(reading_mod._is_dns_or_offline_error(dns))
        self.assertTrue(reading_mod._is_network_error(dns))
        self.assertFalse(reading_mod._is_transient_transport_error(dns))

        for transient in (
            requests.exceptions.SSLError(ssl.SSLEOFError("EOF occurred in violation of protocol")),
            requests.ReadTimeout("read timed out"),
            requests.ConnectionError(ConnectionResetError("Connection reset by peer")),
        ):
            self.assertFalse(reading_mod._is_dns_or_offline_error(transient))
            self.assertTrue(reading_mod._is_network_error(transient))
            self.assertTrue(reading_mod._is_transient_transport_error(transient))

        auth = PhotosAuthError("401 Unauthorized")
        self.assertFalse(reading_mod._is_dns_or_offline_error(auth))
        self.assertFalse(reading_mod._is_network_error(auth))
        self.assertFalse(reading_mod._is_transient_transport_error(auth))

    def test_batch_lookup_propagates_network_errors_instead_of_returning_empty(self) -> None:
        zone = FakeZone(count=5)
        srv, _, _ = make_server(self.root, [zone])
        self.addCleanup(srv.shutdown)
        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            srv._run_sync("incremental")
        lib = srv._ensure_libraries()["root"]
        aid = zone.asset_name(0)
        mid = zone.master_name(0)

        # Non-strict _batch_lookup_assets must propagate network errors instead of returning {}.
        with (
            patch.object(reading_mod, "TRANSIENT_RETRY_BACKOFF_S", (0.0,)),
            patch.object(lib.all._client, "lookup", side_effect=requests.ReadTimeout("timed out")),
        ):
            with self.assertRaises(requests.ReadTimeout):
                srv._batch_lookup_assets(lib, "PrimarySync", [(aid, mid)], strict=False)

    def test_failed_download_surfaces_real_network_error_not_no_data(self) -> None:
        zone = FakeZone(count=5)
        srv, sink, _ = make_server(self.root, [zone])
        self.addCleanup(srv.shutdown)
        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            srv._run_sync("incremental")
        lib = srv._ensure_libraries()["root"]
        aid = zone.asset_name(0)
        srv._live_assets.clear()
        srv._pinned_head_assets.clear()

        with (
            patch.object(reading_mod, "TRANSIENT_RETRY_BACKOFF_S", (0.0,)),
            patch.object(server_mod, "TRANSIENT_RETRY_BACKOFF_S", (0.0,)),
            patch.object(lib.all._client, "lookup", side_effect=requests.ReadTimeout("lookup timed out")),
        ):
            srv._downloader.download_one(aid, "display")

        self.assertEqual(len(sink.failed), 1)
        self.assertNotIn("Download returned no data", sink.failed[0]["reason"])
        self.assertIn("lookup timed out", sink.failed[0]["reason"])

    def test_transient_retries_recover_lookup_zones_list_and_changes_zone(self) -> None:
        hosts = CloudKitHosts(str(self.root / "cookies"))
        hosts.photos_in["PrimarySync"] = ["P1"]
        hosts.shared_zones = []
        hosts.private_zones = hosts.private_zones[:1]

        # 1. zones/list recovers after transient SSLError.
        attempts_zl = [0]
        orig_zl = hosts.photos._private_client.zones_list

        def flaky_zl() -> object:
            attempts_zl[0] += 1
            if attempts_zl[0] == 1:
                raise requests.exceptions.SSLError(ssl.SSLEOFError("EOF"))
            return orig_zl()

        recorded_attempts: list[tuple[int, float]] = []
        orig_attempt = reading_mod.recording.attempt

        def spy_attempt(n: int, backoff_ms: float):
            recorded_attempts.append((n, backoff_ms))
            return orig_attempt(n, backoff_ms)

        with (
            patch.object(reading_mod, "TRANSIENT_RETRY_BACKOFF_S", (0.01, 0.02)),
            patch.object(reading_mod.recording, "attempt", side_effect=spy_attempt),
            patch.object(hosts.photos._private_client, "zones_list", side_effect=flaky_zl),
        ):
            libs = _discover_libraries(hosts.photos)
        self.assertIn("root", libs)
        self.assertEqual(attempts_zl[0], 2)
        self.assertEqual(recorded_attempts, [(2, 10.0)])

        # 2. changes/zone first page recovers after ConnectionResetError.
        zone = FakeZone(count=10)
        srv, _, _ = make_server(self.root, [zone])
        self.addCleanup(srv.shutdown)
        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            srv._run_sync("incremental")
            zone.add_new(2)

            attempts_cz = [0]
            orig_zc = reading_mod._zone_changes

            def flaky_zc(lib: object, since: str):
                attempts_cz[0] += 1
                if attempts_cz[0] <= 2:
                    raise requests.ConnectionError(ConnectionResetError("reset by peer"))
                yield from orig_zc(lib, since)

            recorded_attempts.clear()
            with (
                patch.object(reading_mod, "TRANSIENT_RETRY_BACKOFF_S", (0.01, 0.02)),
                patch.object(reading_mod.recording, "attempt", side_effect=spy_attempt),
                patch.object(reading_mod, "_zone_changes", side_effect=flaky_zc),
            ):
                srv._run_sync("incremental")

        self.assertEqual(attempts_cz[0], 3)
        self.assertEqual(recorded_attempts, [(2, 10.0), (3, 20.0)])
        self.assertEqual(srv.db.count_zone_assets("PrimarySync"), 12)

    def test_offline_dns_blip_pauses_queue_and_recovers_all_queued_thumbs(self) -> None:
        zone = FakeZone(count=12)
        srv, sink, _ = make_server(self.root, [zone])
        self.addCleanup(srv.shutdown)
        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            srv._run_sync("incremental")
        lib = srv._ensure_libraries()["root"]
        srv._live_assets.clear()
        srv._pinned_head_assets.clear()

        offline = [True]
        lookup_calls = [0]
        orig_lookup = lib.all._client.lookup

        def dns_flaky_lookup(**kwargs: object) -> object:
            lookup_calls[0] += 1
            if offline[0]:
                raise _dns_error()
            return orig_lookup(**kwargs)

        ids = [zone.asset_name(i) for i in range(10)]
        with (
            patch.object(downloader_mod, "OFFLINE_BACKOFF_INITIAL_S", 0.15),
            patch.object(downloader_mod, "OFFLINE_BACKOFF_MAX_S", 0.30),
            patch.object(lib.all._client, "lookup", side_effect=dns_flaky_lookup),
        ):
            srv._downloader.queue_fetches(tier="thumb", asset_ids=ids, priority=downloader_mod.PRIO_VIEWPORT_THUMB)
            # Wait briefly while offline hold is active: queue must NOT storm-fail all 10 items.
            deadline = time.monotonic() + 2.0
            while srv._downloader.offline_hold_left() is None and time.monotonic() < deadline:
                time.sleep(0.01)
            self.assertIsNotNone(srv._downloader.offline_hold_left())
            self.assertEqual(len(sink.failed), 0)

            # Connectivity recovers before the backoff expires: all 10 thumbnails succeed.
            offline[0] = False
            deadline = time.monotonic() + 5.0
            while len(sink.ready) < len(ids) and time.monotonic() < deadline:
                time.sleep(0.02)

        self.assertEqual(len(sink.ready), len(ids))
        self.assertEqual(len(sink.failed), 0)
        self.assertIsNone(srv._downloader.offline_hold_left())
        self.assertEqual(srv._downloader._offline_backoff_s, 0.0)

    def test_persistent_offline_fails_once_with_real_dns_error_and_caps_backoff(self) -> None:
        zone = FakeZone(count=3)
        srv, sink, _ = make_server(self.root, [zone])
        self.addCleanup(srv.shutdown)
        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            srv._run_sync("incremental")
        lib = srv._ensure_libraries()["root"]
        srv._live_assets.clear()
        srv._pinned_head_assets.clear()
        aid = zone.asset_name(0)

        with (
            patch.object(downloader_mod, "OFFLINE_BACKOFF_INITIAL_S", 0.05),
            patch.object(downloader_mod, "OFFLINE_BACKOFF_MAX_S", 0.10),
            patch.object(lib.all._client, "lookup", side_effect=lambda **kw: (_ for _ in ()).throw(_dns_error())),
        ):
            srv._downloader.queue_fetches(tier="display", asset_ids=[aid], priority=downloader_mod.PRIO_VIEWER_OR_EXPORT)
            deadline = time.monotonic() + 5.0
            while len(sink.failed) < 1 and time.monotonic() < deadline:
                time.sleep(0.02)

        self.assertEqual(len(sink.failed), 1)
        self.assertNotIn("Download returned no data", sink.failed[0]["reason"])
        self.assertIn("name resolution", sink.failed[0]["reason"].lower())
        self.assertLessEqual(srv._downloader._offline_backoff_s, 0.10)


if __name__ == "__main__":
    unittest.main()
