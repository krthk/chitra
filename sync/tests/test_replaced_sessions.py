"""A request refused under a session that a newer sign-in replaced (#273).

The refusal says nothing about the newer session: it stays signed in, and the work that
made the request ends quietly or runs again under it. A refusal of the session that is
still current ends it, as before.

Each refused request is a fake CloudKit call that signs in again first, so the newer
session is open (or its sign-in under way) by the time the refusal is reported. The tests
wait on threads, the download condition and events, never on a timer.
"""

from __future__ import annotations

import ast
import datetime as dt
import io
import tempfile
import threading
import unittest
from pathlib import Path
from typing import Any, Callable
from unittest.mock import patch

from pyicloud.services.photos.exceptions import PhotosAuthError, PhotosRateLimited
from test_server import _FakeAsset, _FakeLibrary, _FakeService, _parse_events

from chitra_sync import records as records_mod
from chitra_sync import reading as reading_mod
from chitra_sync import server as server_mod
from chitra_sync.server import SyncServer

SRC = Path(server_mod.__file__).parent

HANG_GUARD_SEC = 10  # a guard against a hang, not a timing assertion


class ReplacedSessionTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        root = Path(self._tmp.name)
        base = dt.datetime(2026, 12, 9, 18, 0, tzinfo=dt.timezone.utc)
        self.assets = [_FakeAsset(f"a{i}", f"IMG_{i:04d}.HEIC", base - dt.timedelta(minutes=i)) for i in range(4)]
        # Two sign-ins to the same library: each session opens its own library objects.
        self.old_lib = _FakeLibrary("PrimarySync", list(self.assets))
        self.new_lib = _FakeLibrary("PrimarySync", list(self.assets))
        self.old, self.new = _FakeService({"root": self.old_lib}), _FakeService({"root": self.new_lib})
        self.out = io.StringIO()
        self.srv = SyncServer(
            db_path=root / "catalog.db",
            cache_dir=root / "cache",
            session_dir=root / "sess",
            out_stream=self.out,
            err_stream=io.StringIO(),
            service_factory=lambda *a, **kw: self.old,
            load_apple_id_fn=lambda: "alice@example.com",
            save_apple_id_fn=lambda _: True,
        )
        self.srv.handle_command({"id": 1, "cmd": "hello", "protocol": 8, "icloud_writes": True})
        self._sign_in(self.old)

    def tearDown(self) -> None:
        self.srv.shutdown()
        self._tmp.cleanup()

    # --- helpers ---------------------------------------------------------------------

    def _sign_in(self, service: _FakeService) -> None:
        self.srv._factory = lambda *a, **kw: service
        self.srv._do_auth_resume("alice@example.com")
        discovery = self.srv._discovery_thread
        if discovery is not None and discovery is not threading.current_thread():
            discovery.join(HANG_GUARD_SEC)

    def _sign_in_again(self) -> None:
        self._sign_in(self.new)

    def _refuse_lookups(self, lib: _FakeLibrary, before: Callable[[], None] = lambda: None) -> threading.Event:
        """Make ``lib``'s next records/lookup run ``before`` and then come back refused."""
        client, refused = lib.all._client, threading.Event()
        real = client.lookup

        def lookup(**kwargs: Any) -> Any:
            if refused.is_set():
                return real(**kwargs)
            before()
            refused.set()
            raise PhotosAuthError("401 Unauthorized")
        client.lookup = lookup
        return refused

    def _events(self, name: str) -> list[dict]:
        return [e for e in _parse_events(self.out) if e.get("event") == name]

    def _states(self) -> list[str]:
        return [e["state"] for e in self._events("auth_state")]

    def _assert_new_session_signed_in(self) -> None:
        self.assertEqual(self._states(), ["authenticated", "authenticated"])
        self.assertIs(self.srv._api, self.new)
        self.assertTrue(self.srv._auth_ready.is_set())
        self.assertTrue(self._events("capabilities")[-1]["canFavorite"])

    def _assert_session_ended(self) -> None:
        self.assertEqual(self._states(), ["authenticated", "session_expired"])
        self.assertFalse(self.srv._auth_ready.is_set())

    def _catalog(self) -> None:
        self.srv.db.upsert_asset_batch([records_mod._asset_to_row(a, "PrimarySync") for a in self.assets])

    def _wait_for_fetches(self, done: Callable[[], bool]) -> None:
        with self.srv._downloader._cond:
            self.assertTrue(self.srv._downloader._cond.wait_for(done, timeout=HANG_GUARD_SEC))

    # --- sync ------------------------------------------------------------------------

    def _refuse_crawl(self, before: Callable[[], None], lib: _FakeLibrary | None = None,
                      failure: Exception | None = None) -> None:
        """Make the first crawl page of ``lib`` (the old session's) run ``before``, then fail."""
        album, fired = (lib or self.old_lib).all, []
        real = album._get_photos_at

        def get_at(offset: int, direction: Any, page_size: int) -> Any:
            if not fired:
                fired.append(offset)
                before()
                raise failure or PhotosAuthError("401 Unauthorized")
            yield from real(offset, direction, page_size)
        album._get_photos_at = get_at

    def _sync(self) -> None:
        self.srv.handle_command({"id": 2, "cmd": "sync_start", "mode": "full"})
        thread = self.srv._sync_thread
        assert thread is not None
        thread.join(HANG_GUARD_SEC)
        self.assertFalse(thread.is_alive())

    def test_a_sync_refused_under_a_replaced_session_runs_again_under_the_new_one(self) -> None:
        self._refuse_crawl(self._sign_in_again)
        self._sync()
        self._assert_new_session_signed_in()
        # The sync_start that came with the new session found this sync running; it ran
        # again for it, and read the whole library through the new session.
        self.assertTrue(self.new_lib.all.get_at_calls)
        self.assertEqual(self.srv.db.count_zone_assets("PrimarySync"), len(self.assets))
        self.assertEqual(self._events("error"), [])

    def test_a_sync_that_opened_a_newer_sessions_libraries_runs_under_that_session(self) -> None:
        # A sign-in lands between the sync's start and its discovery, which so opens the new
        # session's libraries. Their refusal is the new session's: it ends that session.
        current, signed_in = self.srv._current_session, []

        def sign_in_after_capture() -> Any:
            session = current()
            if not signed_in:
                signed_in.append(True)
                self._sign_in_again()
            return session
        self._refuse_crawl(lambda: None, lib=self.new_lib)
        with patch.object(self.srv, "_current_session", side_effect=sign_in_after_capture):
            self._sync()
        self.assertEqual(self._states(), ["authenticated", "authenticated", "session_expired"])
        self.assertFalse(self.srv._auth_ready.is_set())
        self.assertFalse(self.old_lib.all.get_at_calls)
        self.assertFalse(self.new_lib.all.get_at_calls)  # refused once, never asked again

    def test_a_sync_whose_discovery_fails_for_a_newer_session_reports_it_once(self) -> None:
        # A sign-in lands between the sync's start and its discovery, which then fails for
        # the new session (offline). That is the new session's own sync failing: one error,
        # and no second discovery right after it.
        current, signed_in = self.srv._current_session, []
        discover, opened = server_mod._discover_libraries, []

        def sign_in_after_capture() -> Any:
            session = current()
            if not signed_in:
                signed_in.append(True)
                self._sign_in_again()
            return session

        def offline_for_the_new_session(photos: Any, previous: Any = None, *_) -> Any:
            if photos is self.new.photos and signed_in:
                opened.append(threading.current_thread() is self.srv._sync_thread)
                raise ConnectionError("network unreachable")
            return discover(photos)
        with patch.object(self.srv, "_current_session", side_effect=sign_in_after_capture), \
                patch.object(server_mod, "_discover_libraries", side_effect=offline_for_the_new_session):
            self._sync()
        self.assertEqual(opened.count(True), 1)  # the sync's discovery, not run again
        self.assertEqual(len(self._events("error")), 1)
        self._assert_new_session_signed_in()

    def test_a_sync_failing_under_a_replaced_session_reports_nothing_and_runs_again(self) -> None:
        # A sign-in replaces the session while the old one's crawl is in flight; the crawl
        # then fails for another reason (offline, a server error). The failure is the old
        # session's: no error shows under the new one, and the sync_start the sign-in sent,
        # dropped while this sync ran, still gets its sync.
        def sign_in_and_sync() -> None:
            self._sign_in_again()
            self.srv.handle_command({"id": 3, "cmd": "sync_start", "mode": "incremental"})
        self._refuse_crawl(sign_in_and_sync, failure=ConnectionError("connection reset"))
        self._sync()
        self._assert_new_session_signed_in()
        self.assertEqual(self._events("error"), [])
        self.assertTrue(self.new_lib.all.get_at_calls)
        self.assertEqual(self.srv.db.count_zone_assets("PrimarySync"), len(self.assets))

    def test_a_crawl_throttled_when_the_session_is_replaced_asks_nothing_more(self) -> None:
        # A sign-in replaces the session while the crawl waits out a 429: the old session's
        # crawl stops quietly, without asking for the throttled page again.
        album, asked, replaced_after, wait_ends = self.old_lib.all, [], [], []
        real = album._get_photos_at

        def throttle_first(offset: int, direction: Any, page_size: int) -> Any:
            asked.append(offset)
            if len(asked) == 1:
                raise PhotosRateLimited("slow down", retry_after=7.0)
            yield from real(offset, direction, page_size)
        album._get_photos_at = throttle_first

        def wait(stopping: Any, seconds: float) -> bool:
            if not replaced_after:
                self._sign_in_again()
                replaced_after.append(len(asked))
                # The sign-in ends the wait: the old crawl doesn't sleep out the 429 first.
                wait_ends.append(stopping())
            return True

        with patch.object(reading_mod, "_wait_unless", wait):
            self._sync()
        self.assertEqual(replaced_after, [1])
        self.assertEqual(wait_ends, [True], "a sign-in did not end the old crawl's wait")
        self.assertEqual(asked, [0], "the old session's crawl asked iCloud again after the sign-in")
        self._assert_new_session_signed_in()
        self.assertEqual(self._events("error"), [])

    def test_a_sign_in_while_a_sync_runs_gets_its_sync(self) -> None:
        # Nothing fails: the old session's sync finishes, and the sync_start that came with
        # the sign-in, dropped while it ran, still syncs under the new session.
        album, signed_in = self.old_lib.all, []
        real = album._get_photos_at

        def sign_in_first(offset: int, direction: Any, page_size: int) -> Any:
            if not signed_in:
                signed_in.append(True)
                self._sign_in_again()
                self.srv.handle_command({"id": 3, "cmd": "sync_start", "mode": "incremental"})
            yield from real(offset, direction, page_size)
        album._get_photos_at = sign_in_first
        self._sync()
        self._assert_new_session_signed_in()
        self.assertEqual(self._events("error"), [])
        self.assertEqual(self.new_lib.iter_changes_called, 1)  # the incremental sync it asked for

    def test_a_sync_refused_under_the_current_session_ends_it(self) -> None:
        self._refuse_crawl(lambda: None)
        self._sync()
        self._assert_session_ended()
        self.assertFalse(self.new_lib.all.get_at_calls)

    def test_a_sign_in_just_after_a_refusal_ends_the_session_still_syncs(self) -> None:
        # The refusal ends the old session; the user signs in again before the sync stops,
        # and the UI's sync_start finds the old sync still running.
        report, signed_in = self.srv._report_refused, []

        def report_then_sign_in(session: Any, exc: Exception) -> bool:
            ended = report(session, exc)
            if not signed_in:
                signed_in.append(True)
                self._sign_in_again()
                self.srv.handle_command({"id": 3, "cmd": "sync_start", "mode": "incremental"})
            return ended
        self._refuse_crawl(lambda: None)
        with patch.object(self.srv, "_report_refused", side_effect=report_then_sign_in):
            self._sync()
        self.assertEqual(self._states(), ["authenticated", "session_expired", "authenticated"])
        self.assertTrue(self.new_lib.all.get_at_calls)  # synced under the new session
        self.assertEqual(self.srv.db.count_zone_assets("PrimarySync"), len(self.assets))

    def test_a_refresh_while_a_refused_sync_stops_waits_for_a_sign_in(self) -> None:
        # The refusal ended the session and is stopping the sync; the user presses R meanwhile.
        refused, refreshed, opened_after = self.srv._sync_lost_session, [], []
        discover = server_mod._discover_libraries

        def refuse_then_refresh(exc: Exception) -> bool:
            stopping = refused(exc)
            if not refreshed:
                refreshed.append(True)
                self.srv.handle_command({"id": 3, "cmd": "sync_start", "mode": "incremental"})
            return stopping

        def discover_counted(photos: Any, previous: Any = None, *_) -> Any:
            if refreshed:
                opened_after.append(photos)
            return discover(photos)
        self._refuse_crawl(lambda: None)
        with patch.object(self.srv, "_sync_lost_session", side_effect=refuse_then_refresh), \
                patch.object(server_mod, "_discover_libraries", side_effect=discover_counted):
            self._sync()
        self._assert_session_ended()
        # Nothing more went out under the refused session: no second run opened the libraries.
        self.assertEqual(opened_after, [])

    def test_a_paused_sync_refused_under_a_replaced_session_stays_paused(self) -> None:
        def pause_then_sign_in() -> None:
            self.srv.handle_command({"id": 3, "cmd": "sync_stop"})
            self._sign_in_again()
        self._refuse_crawl(pause_then_sign_in)
        self._sync()
        self.assertIs(self.srv._api, self.new)
        self.assertNotIn("session_expired", self._states())
        self.assertFalse(self.new_lib.all.get_at_calls)

    def test_an_album_lookup_refused_under_a_replaced_session_keeps_the_album(self) -> None:
        # The listing leaves an album out (#272), and looking it up by name is refused.
        from chitra_sync.db import AlbumRow
        self.old_lib.albums, self.new_lib.albums = {}, {}
        self.srv.db.sync_albums_metadata("icloud", [AlbumRow("icloud", "ALBUM-1", "PrimarySync", "album", "Trip",
                                                             sync_tag="t1")])
        looked_up: list[Any] = []

        def records_gone(lib: Any, zone_name: str, names: list[str]) -> dict[str, bool]:
            looked_up.append(lib)
            if lib is self.old_lib:
                self._sign_in_again()
                raise PhotosAuthError("401 Unauthorized")
            return dict.fromkeys(names, False)
        with patch.object(reading_mod, "_records_gone", side_effect=records_gone):
            self._sync()
        self._assert_new_session_signed_in()
        self.assertEqual(looked_up, [self.old_lib, self.new_lib])
        self.assertEqual(set(self.srv.db.get_album_sync_tags("icloud")), {"ALBUM-1"})

    # --- writes ----------------------------------------------------------------------

    def _write(self, cmd: dict[str, Any], thread_attr: str, result: str) -> dict:
        self._catalog()
        self.srv.handle_command(cmd)
        thread = getattr(self.srv, thread_attr)
        thread.join(HANG_GUARD_SEC)
        self.assertFalse(thread.is_alive())
        return self._events(result)[-1]

    FAVORITE = ({"id": 4, "cmd": "set_favorite", "source_id": "icloud", "asset_ids": ["a1"], "favorite": True},
                "_asset_write_thread", "favorite_result", "favorite_failed")
    DELETE = ({"id": 5, "cmd": "delete_asset", "source_id": "icloud", "asset_ids": ["a1"]},
              "_asset_write_thread", "delete_result", "delete_failed")

    def _check_replaced_write(self, cmd: dict[str, Any], thread_attr: str, result: str, code: str) -> None:
        self._refuse_lookups(self.old_lib, self._sign_in_again)
        # Never sent again by itself: the user acted under the old session.
        self.assertEqual(self._write(cmd, thread_attr, result)["code"], code)
        self._assert_new_session_signed_in()

    def _check_current_write(self, cmd: dict[str, Any], thread_attr: str, result: str, code: str) -> None:
        self._refuse_lookups(self.old_lib)
        self.assertEqual(self._write(cmd, thread_attr, result)["code"], code)
        self._assert_session_ended()

    def test_a_favorite_refused_under_a_replaced_session_leaves_the_new_one_signed_in(self) -> None:
        self._check_replaced_write(*self.FAVORITE)

    def test_a_delete_refused_under_a_replaced_session_leaves_the_new_one_signed_in(self) -> None:
        self._check_replaced_write(*self.DELETE)

    def test_a_favorite_refused_under_the_current_session_ends_it(self) -> None:
        self._check_current_write(*self.FAVORITE)

    def test_a_delete_refused_under_the_current_session_ends_it(self) -> None:
        self._check_current_write(*self.DELETE)

    # --- downloads -------------------------------------------------------------------

    def _fetch(self, asset_id: str) -> None:
        self._catalog()
        self.srv.handle_command({"cmd": "fetch_assets", "tier": "display", "asset_ids": [asset_id]})

    def test_a_download_refused_under_a_replaced_session_downloads_under_the_new_one(self) -> None:
        self._refuse_lookups(self.old_lib, self._sign_in_again)
        self._fetch("a2")
        self._wait_for_fetches(lambda: not self.srv._downloader._fetch_state)
        self._assert_new_session_signed_in()
        self.assertEqual(self._events("asset_failed"), [])
        self.assertEqual([(e["asset_id"], e["tier"]) for e in self._events("asset_ready")], [("a2", "display")])
        self.assertTrue(self.new_lib.all._client.lookup_calls)

    def test_a_download_refused_while_a_new_sign_in_is_under_way_waits_for_it(self) -> None:
        guard: list[Any] = []
        refused = self._refuse_lookups(self.old_lib, lambda: guard.append(self.srv._claim_session(self.new)))
        self._fetch("a2")
        self.assertTrue(refused.wait(HANG_GUARD_SEC))
        # Held, queued again, while the sign-in that claimed the session checks it.
        self._wait_for_fetches(lambda: ("a2", "display") in self.srv._downloader._fetch_state
                               and not self.srv._downloader._fetch_state[("a2", "display")].active)
        self.assertFalse(self.srv._auth_ready.is_set())
        self.assertEqual(self._events("asset_failed"), [])
        self.assertEqual(self._states(), ["authenticated"])
        self.srv._open_session(self.new, guard[0])
        self._wait_for_fetches(lambda: not self.srv._downloader._fetch_state)
        self._assert_new_session_signed_in()
        self.assertEqual([e["asset_id"] for e in self._events("asset_ready")], ["a2"])
        self.assertEqual(self._events("asset_failed"), [])

    def test_a_download_refused_under_the_current_session_ends_it(self) -> None:
        self._refuse_lookups(self.old_lib)
        self._fetch("a2")
        self._wait_for_fetches(lambda: not self.srv._downloader._fetch_state)
        self._assert_session_ended()
        self.assertEqual([e["asset_id"] for e in self._events("asset_failed")], ["a2"])

    def test_a_batch_resolve_refused_under_a_replaced_session_leaves_the_new_one_signed_in(self) -> None:
        self._catalog()
        self._refuse_lookups(self.old_lib, self._sign_in_again)
        self.srv._resolve_batch(["a3"], set())
        self._assert_new_session_signed_in()

    def test_a_batch_resolve_refused_under_the_current_session_ends_it(self) -> None:
        self._catalog()
        self._refuse_lookups(self.old_lib)
        self.srv._resolve_batch(["a3"], set())
        self._assert_session_ended()

    def test_a_batch_resolver_that_cannot_open_the_libraries_carries_on(self) -> None:
        # Raising here ended the resolver thread for good: every thumbnail then waited out
        # RESOLVE_WAIT_SEC before its worker looked it up alone.
        self._catalog()
        with patch.object(self.srv, "_ensure_libraries", side_effect=ConnectionError("no network")):
            self.srv._resolve_batch(["a3"], set())
        self.assertEqual(self._states(), ["authenticated"])


class OneReportTests(unittest.TestCase):
    def test_only_report_refused_ends_a_session_for_a_refused_request(self) -> None:
        # Each call site used to end the session itself, and most never checked whose
        # session it was. A new one must go through _report_refused with its work's session.
        enders = {"_emit_session_expired", "_emit_adp_blocked"}
        callers = set()
        for path in sorted(SRC.glob("*.py")):
            tree = ast.parse(path.read_text(encoding="utf-8"))
            for func in ast.walk(tree):
                if not isinstance(func, (ast.FunctionDef, ast.AsyncFunctionDef)):
                    continue
                for node in ast.walk(func):
                    if (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)
                            and node.func.attr in enders and func.name not in enders):
                        callers.add((path.name, func.name))
        self.assertEqual(callers, {("server.py", "_report_refused")})


if __name__ == "__main__":
    unittest.main()
