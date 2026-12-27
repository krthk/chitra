"""Downloads for commands (`chitra export`, the image index): how many run at once, what they ask of
iCloud, and what goes before them (#826)."""

from __future__ import annotations

import datetime as dt
import io
import tempfile
import threading
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from typing import Any, Callable

import requests
from pyicloud.exceptions import PyiCloudAPIResponseException
from pyicloud.services.photos.client import _raise_from_session_error
from pyicloud.services.photos.exceptions import PhotosRateLimited
from test_server import _FakeAsset, _FakeLibrary, _FakeService

from chitra_sync import records as records_mod
from chitra_sync.downloader import EXPORT_DOWNLOADS, THUMB_DOWNLOAD_WORKERS, VIEWER_TIERS
from chitra_sync.server import SyncServer, _asked_to_wait_s

GUARD_SEC = 20.0  # against a hang, not a timing assertion
WAIT_S = 0.4  # what the fake iCloud asks a throttled request to wait


def _answer(status: int, headers: dict[str, str] | None = None, body: bytes = b"") -> SimpleNamespace:
    return SimpleNamespace(status_code=status, headers=headers or {}, close=lambda: None,
                           iter_content=lambda size: iter((body[:5], body[5:])))


class Cdn:
    """Answers the GETs. ``answer(asset, size)`` may block, raise, or give another answer than the file."""

    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.log: list[list[Any]] = []  # each GET: when it came, for which asset and size, when it was answered
        self.running: list[tuple[str, str]] = []
        self.peak: dict[bool, int] = {True: 0, False: 0}  # by whether the asset is an exported one
        self.answer: Callable[[str, str], Any] = lambda asset, size: None

    @staticmethod
    def body(asset: str, size: str) -> bytes:
        return f"the {size} file of {asset}".encode()

    def request_raw(self, method: str, url: str, **_: Any) -> Any:
        asset, size = url.rsplit("/", 2)[1:]
        exported = asset.startswith("export")
        with self.lock:
            get = [time.monotonic(), asset, size, None]
            self.log.append(get)
            self.running.append((asset, size))
            self.peak[exported] = max(self.peak[exported], sum(a.startswith("export") == exported for a, _ in self.running))
        try:
            return self.answer(asset, size) or _answer(200, body=self.body(asset, size))
        finally:
            with self.lock:
                self.running.remove((asset, size))
                get[3] = time.monotonic()

    def exports_running(self) -> int:
        with self.lock:
            return sum(asset.startswith("export") for asset, _ in self.running)


class Photo(_FakeAsset):
    def __init__(self, service: Any, name: str, n: int) -> None:
        super().__init__(name, f"{name}.JPG", dt.datetime(2026, 12, 9, tzinfo=dt.timezone.utc) - dt.timedelta(minutes=n))
        self._service = service

    def download_url(self, version: str) -> str:
        return f"https://cvws.icloud-content.com/{self.asset_id}/{version}"


class ExportDownloadTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.cdn = Cdn()
        api = _FakeService({})
        api.session.request_raw = self.cdn.request_raw
        self.exports = [f"export-{n:03d}" for n in range(120)]
        self.others = [f"window-{n:03d}" for n in range(60)]
        photos = [Photo(api, name, n) for n, name in enumerate(self.exports + self.others)]
        library = _FakeLibrary("PrimarySync", photos)
        api.photos.libraries["root"] = library
        self.icloud = library.all._client
        self.real_lookup = self.icloud.lookup
        self.events: list[dict[str, Any]] = []  # to whomever
        self.srv = SyncServer(db_path=self.root / "catalog.db", cache_dir=self.root / "cache",
                              session_dir=self.root / "session", err_stream=io.StringIO(),
                              outlet=SimpleNamespace(send=lambda event, clients: self.events.append(event)),
                              service_factory=lambda *a, **kw: api, load_apple_id_fn=lambda: "alice@example.com",
                              save_apple_id_fn=lambda _: True)
        self.addCleanup(self.srv.shutdown)
        self.srv.db.upsert_asset_batch([records_mod._asset_to_row(photo, "PrimarySync") for photo in photos])
        self.srv._do_auth_resume("alice@example.com")
        self.release = threading.Event()  # lets go of the GETs that hold_exports() holds
        self.addCleanup(self.release.set)

    def wait(self, condition: Callable[[], Any], what: str) -> None:
        deadline = time.monotonic() + GUARD_SEC
        while not condition():
            self.assertLess(time.monotonic(), deadline, f"timed out waiting for {what}")
            time.sleep(0.005)

    def fetch(self, ids: list[str], tier: str = "display", priority: str = "export", client: str | None = "command") -> None:
        self.srv.handle_command({"cmd": "fetch_assets", "tier": tier, "asset_ids": ids, "priority": priority}, client)

    def ended(self, event: str = "asset_ready") -> dict[str, dict]:
        return {e["asset_id"]: e for e in list(self.events) if e["event"] == event}

    def wait_for_files(self, ids: list[str]) -> None:
        self.wait(lambda: len(self.ended()) + len(self.ended("asset_failed")) >= len(ids), "the downloads")
        self.assertEqual(self.ended("asset_failed"), {})
        ready = self.ended()
        self.assertEqual(set(ready), set(ids))
        for asset in ids:
            size = {"thumb": "thumb", "display": "medium", "original": "original"}[ready[asset]["tier"]]
            self.assertEqual((self.root / "cache" / ready[asset]["rel_path"]).read_bytes(), Cdn.body(asset, size))

    def hold_exports(self) -> None:
        def answer(asset: str, size: str) -> None:
            if asset.startswith("export"):
                self.release.wait(GUARD_SEC)

        self.cdn.answer = answer

    def test_never_more_than_four_whoever_asks_and_whatever_size(self) -> None:
        self.assertEqual(EXPORT_DOWNLOADS, 4)
        for app_here in (True, False):
            for tiers in (("display",) * 3, ("thumb",) * 3, ("thumb", "display", "original")):
                with self.subTest(app_here=app_here, tiers=tiers):
                    self.tearDown()
                    self.doCleanups()
                    self.setUp()
                    self.srv._app_here = app_here
                    self.cdn.answer = lambda asset, size: time.sleep(0.003)
                    for n, tier in enumerate(tiers):
                        self.fetch(self.exports[n * 40:(n + 1) * 40], tier, client=f"command-{n}")
                    if app_here:
                        self.fetch(self.others, "thumb", "high", client=None)
                    self.wait_for_files(self.exports + (self.others if app_here else []))
                    self.assertEqual(self.cdn.peak[True], 4)

    def test_fifty_images_take_few_lookups(self) -> None:
        for tier in ("display", "original", "thumb"):
            with self.subTest(tier=tier):
                self.tearDown()
                self.doCleanups()
                self.setUp()
                self.fetch(self.exports[:50], tier)
                self.wait_for_files(self.exports[:50])
                names = [call[0] for call in self.icloud.lookup_calls]
                self.assertLessEqual(len(names), 3)
                self.assertLessEqual(max(map(len, names)), 50)  # 25 photos and their masters
                self.assertEqual(sum(map(len, names)), 100)  # each once
                self.assertEqual(len(self.cdn.log), 50)

    def test_one_lookup_at_a_time(self) -> None:
        running, peak = [0], [0]

        def lookup(**kwargs: Any) -> Any:
            running[0] += 1
            peak[0] = max(peak[0], running[0])
            time.sleep(0.01)
            running[0] -= 1
            return self.real_lookup(**kwargs)

        self.icloud.lookup = lookup
        self.fetch(self.exports)
        self.wait_for_files(self.exports)
        self.assertEqual(peak[0], 1)

    def test_what_is_on_screen_does_not_wait_for_exports(self) -> None:
        self.hold_exports()
        self.fetch(self.exports)
        self.wait(lambda: self.cdn.exports_running() == 4, "four exports")
        photo, neighbour, *screen = self.others
        self.fetch([photo], "display", "high", client=None)
        self.fetch(screen, "thumb", "high", client=None)
        self.wait(lambda: {photo, *screen} <= set(self.ended()), "the photo and the thumbnails")
        self.release.set()
        self.fetch([neighbour], "display", "normal", client=None)
        self.wait_for_files(self.exports + self.others)

    def test_the_window_goes_first_whoever_asked_first(self) -> None:
        self.srv._auth_ready.clear()  # the workers take nothing
        self.fetch(self.exports[:20], "thumb")
        self.fetch(self.exports[20:40], "display")
        self.fetch(self.others[:4], "thumb", "high", client=None)
        self.fetch(self.others[4:5], "display", "normal", client=None)
        self.fetch(self.others[5:6], "display", "high", client=None)
        downloads = self.srv._downloader
        with downloads._cond:
            thumbs = [downloads._pop_fetch_locked() for _ in range(THUMB_DOWNLOAD_WORKERS)]
            photo = downloads._pop_fetch_locked(viewer_only=True)
            neighbour = next(st for (asset, _), st in downloads._fetch_state.items() if asset == self.others[4])
            self.assertFalse(neighbour.active)  # the last viewer worker waits for the next step
            self.assertIsNone(downloads._pop_fetch_locked(viewer_only=True))
        self.assertEqual([t[0] for t in thumbs], self.others[:4] + self.exports[:2])
        self.assertEqual(photo[0], self.others[5])

    def test_a_worker_stays_free_beside_preview_sources(self) -> None:
        self.srv._auth_ready.clear()  # the workers take nothing
        self.fetch(self.others[:20], "preview_source", "normal", client=None)
        self.fetch(self.exports[:20], "thumb")
        downloads = self.srv._downloader
        with downloads._cond:
            taken = [downloads._pop_fetch_locked() for _ in range(THUMB_DOWNLOAD_WORKERS)]
        self.assertEqual([t and t[1] for t in taken], ["thumb"] * 4 + ["preview_source", None])

    def test_the_read_ahead_keeps_its_worker_while_thumbnail_workers_export(self) -> None:
        self.srv._auth_ready.clear()
        self.fetch(self.exports[:20], "display")
        self.fetch(self.others[:1], "display", "normal", client=None)
        downloads = self.srv._downloader
        with downloads._cond:
            for _ in range(THUMB_DOWNLOAD_WORKERS):
                downloads._pop_fetch_locked()
            self.assertEqual(len(downloads._exports), 4)
            self.assertEqual(downloads._pop_fetch_locked(viewer_only=True)[0], self.others[0])
            self.assertIsNone(downloads._pop_fetch_locked(viewer_only=True))

    def test_thumbnail_workers_start_no_export_while_the_user_waits(self) -> None:
        self.srv._auth_ready.clear()
        self.fetch(self.exports[:20], "display")
        self.fetch(self.others[:1], "display", "high", client=None)
        downloads = self.srv._downloader
        with downloads._cond:
            self.assertEqual(downloads._pop_fetch_locked(viewer_only=True)[0], self.others[0])
            self.assertIsNone(downloads._pop_fetch_locked())
            del downloads._fetch_state[self.others[0], "display"]  # it has arrived
            self.assertEqual(downloads._pop_fetch_locked()[0], self.exports[0])

    def test_thumbnail_workers_leave_originals_alone(self) -> None:
        self.srv._auth_ready.clear()
        self.fetch(self.exports[:20], "original")
        self.fetch(self.exports[20:40], "display", client="other")
        downloads = self.srv._downloader
        with downloads._cond:
            taken = [downloads._pop_fetch_locked() for _ in range(THUMB_DOWNLOAD_WORKERS)]
            self.assertEqual([t and t[1] for t in taken], ["display"] * 4 + [None] * 2)
            self.assertEqual({tier for _, tier in downloads._exports} & set(VIEWER_TIERS), {"display"})

    def test_a_throttled_download_is_waited_out_then_one_at_a_time(self) -> None:
        for status in (429, 503):
            with self.subTest(status=status):
                self.tearDown()
                self.doCleanups()
                self.setUp()
                throttled: list[float] = []

                def answer(asset: str, size: str) -> Any:
                    if asset == self.exports[0] and not throttled:
                        self.wait(lambda: self.cdn.exports_running() == 4, "four exports")
                        throttled.append(time.monotonic())
                        return _answer(status, {"Retry-After": str(WAIT_S)})
                    if not throttled:
                        self.wait(self.srv._downloader.exports_held, "the throttle")
                    return None

                self.cdn.answer = answer
                self.fetch(self.exports[:40])
                self.wait_for_files(self.exports[:40])
                before, after = self.cdn.log[:4], self.cdn.log[4:]
                self.assertGreaterEqual(after[0][0], throttled[0] + WAIT_S)
                self.assertEqual(len(after), 37)  # the throttled one again
                self.assertEqual({asset for _, asset, _, _ in before}, set(self.exports[:4]))
                for (_, _, _, ended), (began, _, _, _) in zip(after, after[1:]):
                    self.assertGreaterEqual(began, ended)
                self.assertLessEqual(len(self.icloud.lookup_calls), 3)

    def test_a_throttled_lookup_is_waited_out(self) -> None:
        asked: list[float] = []

        def lookup(**kwargs: Any) -> Any:
            asked.append(time.monotonic())
            if len(asked) == 1:
                self.wait(lambda: len(self.srv._downloader._exports) == 4, "three that wait for this lookup")
                raise PhotosRateLimited("slow down", retry_after=WAIT_S)
            return self.real_lookup(**kwargs)

        self.icloud.lookup = lookup
        self.fetch(self.exports[:40])
        self.wait_for_files(self.exports[:40])
        self.assertGreaterEqual(asked[1], asked[0] + WAIT_S)
        self.assertLessEqual(len(asked), 4)
        self.assertGreaterEqual(self.cdn.log[0][0], asked[1])
        self.assertEqual(self.cdn.peak[True], 1)

    def test_a_photo_throttled_twice_fails_and_the_rest_go_on(self) -> None:
        self.cdn.answer = lambda asset, size: (_answer(429, {"Retry-After": "0.05"}) if asset == self.exports[3] else None)
        self.fetch(self.exports[:20])
        self.wait(lambda: len(self.ended()) + len(self.ended("asset_failed")) == 20, "the downloads")
        self.assertEqual(set(self.ended("asset_failed")), {self.exports[3]})
        self.assertEqual([a for _, a, _, _ in self.cdn.log].count(self.exports[3]), 2)

    def test_the_window_goes_on_while_exports_wait(self) -> None:
        self.cdn.answer = lambda asset, size: (_answer(429, {"Retry-After": "60"}) if asset.startswith("export") else None)
        self.fetch(self.exports[:20], "thumb")
        self.wait(self.srv._downloader.exports_held, "the throttle")
        self.fetch(self.others, "thumb", "normal", client=None)  # behind the exports in the queue
        self.wait(lambda: set(self.others) <= set(self.ended()), "the window's thumbnails")
        self.assertLessEqual(len(self.cdn.log), len(self.others) + 4)

    def test_four_at_once_again_once_the_throttled_command_has_left(self) -> None:
        downloads = self.srv._downloader
        self.srv._auth_ready.clear()
        self.fetch(self.exports[:20])
        downloads.hold_exports(0.0)

        def may_run() -> int:
            with downloads._cond:
                return sum(downloads._pop_fetch_locked() is not None for _ in range(THUMB_DOWNLOAD_WORKERS))

        self.assertEqual(may_run(), 1)
        self.srv.client_left("command")
        with downloads._cond:  # as the worker does when it has ended
            for key in list(downloads._exports):
                del downloads._exports[key], downloads._fetch_state[key]
        self.fetch(self.exports[20:40], client="next")
        self.assertEqual(may_run(), 4)

    def test_a_dropped_lookup_costs_one_photo(self) -> None:
        dropped: list[int] = []

        def lookup(**kwargs: Any) -> Any:
            if not dropped:
                dropped.append(1)
                raise requests.ConnectionError("dropped")
            return self.real_lookup(**kwargs)

        self.icloud.lookup = lookup
        self.fetch(self.exports[:40])
        self.wait(lambda: len(self.ended()) + len(self.ended("asset_failed")) == 40, "the downloads")
        self.assertEqual(len(self.ended("asset_failed")), 1)

    def test_a_dropped_download_is_asked_for_again(self) -> None:
        dropped: set[str] = set()

        def answer(asset: str, size: str) -> Any:
            if asset in dropped or int(asset[-3:]) % 5:
                return None
            dropped.add(asset)

            def cut(_size: int) -> Any:
                yield b"the f"
                raise requests.ConnectionError("dropped")

            return SimpleNamespace(status_code=200, headers={}, close=lambda: None, iter_content=cut)

        self.cdn.answer = answer
        self.fetch(self.exports[:40])
        self.wait_for_files(self.exports[:40])
        self.assertEqual(len(dropped), 8)

    def test_a_503_is_a_throttle_when_it_says_how_long(self) -> None:
        for header, wait_s in (({"Retry-After": "7"}, 7.0), ({"Retry-After": "9999"}, 300.0), ({}, None)):
            response = requests.Response()
            response.status_code = 503
            response.headers.update(header)
            session_error = PyiCloudAPIResponseException("Unavailable", 503, response=response)
            with self.subTest(header=header), self.assertRaises(Exception) as caught:
                _raise_from_session_error(session_error, session_error)
            self.assertEqual(_asked_to_wait_s(caught.exception), wait_s)


if __name__ == "__main__":
    unittest.main()
