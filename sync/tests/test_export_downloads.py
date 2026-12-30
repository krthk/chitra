"""Downloads for commands (`chitra export`, the image index): how many run at once, what they ask of
iCloud, and what goes before them (#826)."""

from __future__ import annotations

import dataclasses
import datetime as dt
import io
import tempfile
import threading
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from typing import Any, Callable
from unittest import mock

import requests
from pyicloud.exceptions import PyiCloudAPIResponseException
from pyicloud.services.photos.client import _raise_from_session_error
from pyicloud.services.photos.exceptions import PhotosRateLimited
from test_server import _FakeAlbum, _FakeAsset, _FakeLibrary, _FakeService

from chitra_sync import records as records_mod
from chitra_sync import server as server_mod
from chitra_sync.downloader import EXPORT_DOWNLOADS, THUMB_DOWNLOAD_WORKERS, ExportsHeldError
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


def _throttle(status: int, retry_after: float) -> PyiCloudAPIResponseException:
    """As pyicloud's session raises it."""
    response = requests.Response()
    response.status_code = status
    response.headers["Retry-After"] = str(retry_after)
    return PyiCloudAPIResponseException("Slow down", status, response=response)


def _photos_client_throttle(status: int, retry_after: float) -> Exception:
    """As pyicloud's Photos client, which looks records up, raises it."""
    try:
        _raise_from_session_error(_throttle(status, retry_after), _throttle(status, retry_after))
    except Exception as exc:
        return exc


class Photo(_FakeAsset):
    def __init__(self, service: Any, name: str, n: int, suffix: str = "JPG") -> None:
        super().__init__(name, f"{name}.{suffix}", dt.datetime(2026, 12, 9, tzinfo=dt.timezone.utc) - dt.timedelta(minutes=n))
        self._service = service

    def download_url(self, version: str) -> str:
        return f"https://cvws.icloud-content.com/{self.asset_id}/{version}"


class ExportDownloadTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.cdn = Cdn()
        self.api = api = _FakeService({})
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

    def held(self) -> bool:
        return time.monotonic() < self.srv._downloader._exports_from

    def running_exports(self) -> list[tuple[str, str]]:
        with self.srv._downloader._cond:
            return self.srv._downloader._running_exports_locked()

    def again(self) -> None:
        """Start afresh, for the next subtest."""
        self.tearDown()
        self.doCleanups()
        self.setUp()

    def shared_album(self, count: int, *, gone: int = 0) -> tuple[list[str], _FakeAlbum]:
        """A Shared Album's photos, all in the catalog. iCloud no longer has the last ``gone``."""
        names = [f"export-shared-{n:03d}" for n in range(count)]
        photos = [Photo(self.api, name, n) for n, name in enumerate(names)]
        self.srv.db.upsert_asset_batch(
            [records_mod._asset_to_row(photo, "SharedStream:trip", source_id="icloud_shared") for photo in photos])
        album = _FakeAlbum(photos[:count - gone])
        self.srv._shared_stream_albums["trip"] = album
        return names, album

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
                    self.again()
                    self.srv._app_here = app_here
                    self.hold_exports()
                    for n, tier in enumerate(tiers):
                        self.fetch(self.exports[n * 40:(n + 1) * 40], tier, client=f"command-{n}")
                    if app_here:
                        self.fetch(self.others, "thumb", "high", client=None)
                    self.wait(lambda: self.cdn.exports_running() == 4, "four exports")
                    self.release.set()
                    self.wait_for_files(self.exports + (self.others if app_here else []))
                    self.assertEqual(self.cdn.peak[True], 4)

    def test_fifty_images_take_few_lookups(self) -> None:
        for tier in ("display", "original", "thumb"):
            with self.subTest(tier=tier):
                self.again()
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
        # One export at most beside the photo that the user waits for.
        self.assertEqual([t and t[0] for t in thumbs], [*self.others[:4], self.exports[0], None])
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
            self.assertEqual(len(downloads._running_exports_locked()), 4)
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

    def test_one_thumbnail_export_at_most_while_the_user_waits(self) -> None:
        for running in (False, True):
            with self.subTest(running=running):
                self.again()
                self.srv._auth_ready.clear()
                self.fetch(self.exports[:20], "thumb")
                self.fetch(self.others[:1], "display", "high", client=None)
                downloads = self.srv._downloader
                with downloads._cond:
                    if running:
                        self.assertEqual(downloads._pop_fetch_locked(viewer_only=True)[0], self.others[0])
                    taken = [downloads._pop_fetch_locked() for _ in range(3)]
                    self.assertEqual([t and t[0] for t in taken], [self.exports[0], None, None])
                    del downloads._fetch_state[self.others[0], "display"]  # it has arrived
                    self.assertEqual(downloads._pop_fetch_locked()[0], self.exports[1])

    def test_what_the_window_leaves_to_a_command_is_an_export(self) -> None:
        downloads, photo = self.srv._downloader, self.others[0]
        for others, may_start in ((3, 0), (4, 0), (2, 1)):
            with self.subTest(others=others):
                self.again()
                downloads = self.srv._downloader
                self.srv._auth_ready.clear()
                self.fetch([photo], "display", "high", client=None)
                with downloads._cond:
                    self.assertEqual(downloads._pop_fetch_locked(viewer_only=True)[0], photo)
                self.fetch([photo])
                self.srv.handle_command({"cmd": "fetch_assets", "tier": "display", "asset_ids": self.exports[:20],
                                         "priority": "export"}, "command")
                with downloads._cond:
                    # The window waits for the photo, so these come from elsewhere than its thumbnail workers.
                    for name in self.exports[:others]:
                        downloads._start_locked(name, "display", downloads._fetch_state[name, "display"], viewer_only=False)
                self.assertFalse(downloads.admit_request(photo, "display"))  # the window's: it just goes
                self.srv.handle_command({"cmd": "cancel_fetches", "tier": "display", "asset_ids": [photo]}, None)
                with downloads._cond:
                    self.assertEqual(sum(downloads._pop_fetch_locked() is not None for _ in range(4)), may_start)
                if others == 4:  # one too many: whichever has a request to send steps back
                    with self.assertRaises(ExportsHeldError) as caught:
                        downloads.admit_request(photo, "display")
                    self.assertFalse(caught.exception.own)
                else:
                    self.assertTrue(downloads.admit_request(photo, "display"))

    def test_what_only_the_window_wanted_is_no_export_once_cancelled(self) -> None:
        self.srv._auth_ready.clear()
        downloads, photo = self.srv._downloader, self.others[0]
        for leaving, export in (([None], False), (["command", None], False), ([None, "command"], True)):
            with self.subTest(leaving=leaving):
                for client in leaving:
                    self.fetch([photo], "display", "high", client=client)
                with downloads._cond:
                    self.assertEqual(downloads._pop_fetch_locked(viewer_only=True)[0], photo)
                for client in leaving:
                    self.srv.handle_command({"cmd": "cancel_fetches", "tier": "display", "asset_ids": [photo]}, client)
                self.assertEqual(self.running_exports(), [(photo, "display")] if export else [])
                self.assertEqual(downloads.admit_request(photo, "display"), export)
                with downloads._cond:  # as the worker does when it has ended
                    del downloads._dl_active[photo], downloads._fetch_state[photo, "display"]

    def test_a_cancelled_export_still_takes_its_thumbnail_worker(self) -> None:
        self.srv._auth_ready.clear()
        self.fetch(self.exports[:4], "display")
        downloads = self.srv._downloader
        with downloads._cond:
            self.assertEqual([downloads._pop_fetch_locked()[1] for _ in range(4)], ["display"] * 4)
        self.srv.handle_command({"cmd": "cancel_fetches", "tier": "display", "asset_ids": self.exports[:4]}, "command")
        self.fetch(self.others[:5], "preview_source", "normal", client=None)
        with downloads._cond:
            self.assertEqual([(downloads._pop_fetch_locked() or [None])[0] for _ in range(2)], [self.others[0], None])

    def test_the_resolver_sees_the_window_behind_many_exports(self) -> None:
        self.srv._auth_ready.clear()
        self.fetch([f"export-many-{n}" for n in range(900)], "thumb")
        self.fetch(self.others, "thumb", "normal", client=None)
        self.assertEqual(self.srv._downloader.queue_head_ids(100), self.others)
        self.assertEqual(self.srv._downloader.queue_head_ids(10), self.others[:10])

    def test_a_photo_the_window_opens_leaves_the_exports_lookup_queue(self) -> None:
        asked: list[str] = []  # whose turn it was

        def lookup(**kwargs: Any) -> Any:
            if len(kwargs["record_names"]) > 2:  # the exports' batch
                asked.append(kwargs["record_names"][0])
                self.release.wait(GUARD_SEC)
            return self.real_lookup(**kwargs)

        self.icloud.lookup = lookup
        self.fetch(self.exports[:20])
        self.wait(lambda: len(self.running_exports()) == 4 and asked, "three that wait")
        photo = next(name for name, _ in self.running_exports() if name != asked[0])
        self.fetch([photo], "display", "high", client=None)
        self.wait(lambda: photo in self.ended(), "the photo")
        self.assertEqual(set(self.ended()), {photo})
        self.release.set()
        self.wait_for_files(self.exports[:20])

    def test_a_throttled_record_of_the_windows_request_starts_no_wait(self) -> None:
        self.srv._auth_ready.clear()
        downloads, photo = self.srv._downloader, self.exports[0]
        self.icloud.lookup = lambda **_: SimpleNamespace(
            records=[SimpleNamespace(recordName=photo, serverErrorCode="THROTTLED")])
        for window, held in ((True, False), (False, True)):
            with self.subTest(window=window):
                self.fetch([photo])
                with downloads._cond:
                    gen = downloads._pop_fetch_locked()[2]
                if window:  # it came to want the photo after its lookup had its turn
                    self.fetch([photo], "display", "high", client=None)
                try:
                    self.srv._lookup_for_export(photo, force_refresh=False, tier="display", gen=gen)
                except ExportsHeldError:
                    self.assertFalse(window)
                self.assertEqual(self.held(), held)
                with downloads._cond:
                    downloads._fetch_state.clear()
                    downloads._dl_active.clear()

    def test_a_shared_album_photo_is_looked_up_alone(self) -> None:
        self.srv._auth_ready.clear()  # the workers take nothing
        names, album = self.shared_album(400, gone=1)
        self.fetch([names[0], names[-1], *names[1:10]])
        with self.srv._downloader._cond:
            name, tier, gen = self.srv._downloader._pop_fetch_locked()
        self.assertEqual(name, names[0])
        self.assertIsNotNone(self.srv._lookup_for_export(name, force_refresh=False, tier=tier, gen=gen))
        self.assertEqual(len(album.get_at_calls), 1)  # no scan for the one that is gone

    def test_thumbnail_workers_leave_originals_alone(self) -> None:
        self.srv._auth_ready.clear()
        self.fetch(self.exports[:20], "original")
        self.fetch(self.exports[20:40], "display", client="other")
        downloads = self.srv._downloader
        with downloads._cond:
            taken = [downloads._pop_fetch_locked() for _ in range(THUMB_DOWNLOAD_WORKERS)]
            self.assertEqual([t and t[1] for t in taken], ["display"] * 4 + [None] * 2)
            self.assertEqual({tier for _, tier in downloads._running_exports_locked()}, {"display"})

    def test_a_throttled_download_is_waited_out_then_one_at_a_time(self) -> None:
        for status in (429, 503):
            with self.subTest(status=status):
                self.again()
                throttled: list[float] = []

                def answer(asset: str, size: str) -> Any:
                    if asset == self.exports[0] and not throttled:
                        self.wait(lambda: self.cdn.exports_running() == 4, "four exports")
                        throttled.append(time.monotonic())
                        return _answer(status, {"Retry-After": str(WAIT_S)})
                    if not throttled:
                        self.wait(self.held, "the throttle")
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
        for wait_s in (WAIT_S, 0.0):  # after 0 s, those that waited for the lookup still go one at a time
            with self.subTest(wait_s=wait_s):
                self.again()
                asked: list[float] = []

                def lookup(**kwargs: Any) -> Any:
                    asked.append(time.monotonic())
                    if len(asked) == 1:
                        self.wait(lambda: len(self.running_exports()) == 4, "three that wait for this lookup")
                        raise PhotosRateLimited("slow down", retry_after=wait_s)
                    return self.real_lookup(**kwargs)

                self.icloud.lookup = lookup
                self.cdn.answer = lambda asset, size: time.sleep(0.002)
                self.fetch(self.exports[:40])
                self.wait_for_files(self.exports[:40])
                self.assertGreaterEqual(asked[1], asked[0] + wait_s)
                self.assertLessEqual(len(asked), 4)
                self.assertGreaterEqual(self.cdn.log[0][0], asked[1])
                self.assertEqual(self.cdn.peak[True], 1)

    def test_every_request_for_an_export_obeys_a_throttle(self) -> None:
        """Whatever iCloud throttles: nothing goes out until the wait is over, then one request at a time.
        Only the photo whose request it was has used up its retry, and the window goes on."""
        kinds = ("library", "lookup", "album list", "album page", "cached link", "adjusted video", "photo")
        for kind, status in [(kind, status) for kind in kinds for status in (429, 503)] + [("record", 200)]:
            with self.subTest(kind=kind, status=status):
                self.again()
                self.throttle_once(kind, status)

    def throttle_once(self, kind: str, status: int) -> None:
        downloads = self.srv._downloader
        requests_sent: list[list[Any]] = []  # for exports: when each began and was answered
        throttled: list[str] = []
        charged: list[str] = []
        lock = threading.Lock()
        tier, ids, at_once = "display", self.exports[:12], 4
        in_answer = {"record", "library", "lookup", "album list", "album page"}  # one of these at a time

        def sent(what: str, send: Callable[[], Any], refusal: Callable[[], Any]) -> Any:
            """One request for an export; the first one of ``kind`` is throttled, with the others under way."""
            entry = [time.monotonic(), None]
            with lock:
                requests_sent.append(entry)
                first = what == kind and not throttled
                if first:
                    throttled.append(what)
            try:
                if first:
                    self.wait(lambda: len(self.running_exports()) == at_once if kind in in_answer
                              else self.cdn.exports_running() == at_once, "the others")
                    return refusal()
                if what not in in_answer:
                    self.wait(lambda: downloads._exports_slow, "the throttle")
                return send()
            finally:
                entry[1] = time.monotonic()

        def raising(exc: Exception) -> Callable[[], Any]:
            def refuse() -> Any:
                raise exc
            return refuse

        def busy_record() -> Any:
            answer = self.real_lookup(record_names=asked_names, zone_id=asked_zone)
            answer.records[0] = SimpleNamespace(recordName=asked_names[0], serverErrorCode="THROTTLED")
            return answer

        asked_names: list[str] = []
        asked_zone: Any = None

        def lookup(*, record_names: list[str], zone_id: Any) -> Any:
            nonlocal asked_names, asked_zone
            if record_names[0].startswith("window"):
                return self.real_lookup(record_names=record_names, zone_id=zone_id)
            asked_names, asked_zone = record_names, zone_id
            return sent("record" if kind == "record" else "lookup",
                        lambda: self.real_lookup(record_names=record_names, zone_id=zone_id),
                        busy_record if kind == "record" else raising(_photos_client_throttle(status, 60)))

        self.icloud.lookup = lookup
        self.srv._discovery_thread.join(GUARD_SEC)  # the sign-in's, which sets the libraries replaced below
        real_discover = server_mod._discover_libraries
        if kind == "library":
            self.srv._libraries = {}
        # Only an export finds no libraries here: the window's requests come after they were found.
        discover = mock.patch.object(server_mod, "_discover_libraries", lambda *args: sent(
            "library", lambda: real_discover(*args), raising(_photos_client_throttle(status, 60))))
        discover.start()
        self.addCleanup(discover.stop)
        if kind in ("album list", "album page", "cached link"):
            ids, album = self.shared_album(12)
            real_page = album._get_photos_at
            album._get_photos_at = lambda *args: sent(
                "album page", lambda: list(real_page(*args)), raising(_throttle(status, 60)))
            if kind == "album list":
                album.id = "trip"
                self.srv._shared_stream_albums.clear()

                class Library:
                    albums = property(lambda _: sent("album list", lambda: [album], raising(_throttle(status, 60))))

                self.srv._shared_stream_lib = Library()
            elif kind == "cached link":
                self.srv._shared_stream_service = self.api
                self.srv._shared_stream_urls.update(
                    {name: {"medium": f"https://cvws.icloud-content.com/{name}/medium"} for name in ids})
        elif kind == "adjusted video":
            tier, at_once = "video", 2  # as many as there are viewer workers
            self.srv._app_here = False
            adjusted = mock.patch.object(self.srv, "_adjusted_video_urls", lambda asset: [
                ("resVidMedRes", f"https://cvws.icloud-content.com/{asset.asset_id}/adjusted")])
            adjusted.start()
            self.addCleanup(adjusted.stop)
        get_kind = kind if kind not in in_answer else "photo"

        def answer(asset: str, size: str) -> Any:
            if asset.startswith("export"):
                return sent(get_kind, lambda: None, lambda: _answer(status, {"Retry-After": "60"}))

        self.cdn.answer = answer
        requeue = downloads._requeue_once

        def requeued(key: tuple[str, str], gen: int, met: str, *, own: bool) -> bool:
            if own:
                charged.append(key[0])
            return requeue(key, gen, met, own=own)

        downloads._requeue_once = requeued
        self.fetch(ids, tier)
        self.wait(lambda: self.held() and not self.running_exports(), "the throttle")
        before = len(requests_sent)
        self.assertEqual(len(charged), 1)
        self.assertGreater(downloads._exports_from - time.monotonic(), server_mod.CRAWL_THROTTLE_WAIT_S - GUARD_SEC)
        if kind != "library":
            self.srv._app_here = True
            self.fetch(self.others[:10], "thumb", "high", client=None)
            self.fetch(self.others[10:11], "display", "high", client=None)
            self.wait(lambda: set(self.others[:11]) <= set(self.ended()), "what the window wants")
        self.assertEqual(len(requests_sent), before)
        with downloads._cond:  # the wait is over
            downloads._exports_from = 0.0
            downloads._cond.notify_all()
        self.wait(lambda: set(ids) <= set(self.ended()) | set(self.ended("asset_failed")), "the exports")
        self.assertEqual(self.ended("asset_failed"), {})
        self.assertEqual(len(charged), 1)
        after = requests_sent[before:]
        self.assertGreater(len(after), 0)
        for (_, ended), (began, _) in zip(after, after[1:]):
            self.assertGreaterEqual(began, ended)

    def test_the_window_never_starts_a_wait(self) -> None:
        self.icloud.lookup = mock.Mock(side_effect=lambda **_: (_ for _ in ()).throw(_photos_client_throttle(429, 60)))
        self.cdn.answer = lambda asset, size: _answer(429, {"Retry-After": "60"})
        names, album = self.shared_album(5)
        album._get_photos_at = mock.Mock(side_effect=_throttle(429, 60))
        for ids, tier in ((self.others[:5], "thumb"), (self.others[5:6], "display"), (names[:4], "thumb"), (names[4:], "display")):
            self.fetch(ids, tier, "high", client=None)
        self.wait(lambda: len(self.ended("asset_failed")) == 11, "the window's downloads")
        self.assertTrue(album._get_photos_at.called)
        self.assertEqual(self.srv._downloader._exports_from, 0.0)

    def test_one_throttled_record_costs_only_its_photo(self) -> None:
        busy = self.exports[7]

        def lookup(**kwargs: Any) -> Any:
            answer = self.real_lookup(**kwargs)
            answer.records = [SimpleNamespace(recordName=busy, serverErrorCode="THROTTLED")
                              if rec.recordName == busy else rec for rec in answer.records]
            return answer

        self.icloud.lookup = lookup
        with mock.patch.object(server_mod, "CRAWL_THROTTLE_WAIT_S", 0.05):
            self.fetch(self.exports[:20])
            self.wait(lambda: len(self.ended()) + len(self.ended("asset_failed")) == 20, "the downloads")
        self.assertEqual(set(self.ended("asset_failed")), {busy})
        names = [name for call, _ in self.icloud.lookup_calls for name in call]
        self.assertEqual({name for name in names if names.count(name) > 1}, {busy, f"M_{busy}"})

    def test_nothing_follows_a_throttled_record_until_the_wait_is_over(self) -> None:
        """A lookup that asks for a photo's new master record after (the catalog had an old one) waits too."""
        busy, stale, fine = self.exports[:3]
        for asked, own in ((fine, None), (busy, True)):
            with self.subTest(asked=busy if own else fine):
                self.again()
                self.srv._auth_ready.clear()  # the workers take nothing
                self.srv.db.upsert_asset_batch([dataclasses.replace(
                    records_mod._asset_to_row(Photo(self.api, stale, 1), "PrimarySync"), master_id=f"M_old_{stale}")])

                def lookup(**kwargs: Any) -> Any:
                    answer = self.real_lookup(**kwargs)
                    answer.records = [SimpleNamespace(recordName=busy, serverErrorCode="THROTTLED")
                                      if rec.recordName == busy else rec for rec in answer.records]
                    return answer

                self.icloud.lookup = lookup
                self.fetch([asked])
                downloads = self.srv._downloader
                with downloads._cond:
                    name, tier, gen = downloads._pop_fetch_locked(viewer_only=True)
                self.assertEqual(name, asked)
                self.fetch([stale, busy if asked == fine else fine])  # they wait, so the lookup asks for them too
                if own:  # its own record was throttled: that counts, however the lookup ended
                    with self.assertRaises(ExportsHeldError) as caught:
                        self.srv._lookup_for_export(asked, force_refresh=False, tier=tier, gen=gen)
                    self.assertTrue(caught.exception.own)
                else:
                    self.assertIsNotNone(self.srv._lookup_for_export(asked, force_refresh=False, tier=tier, gen=gen))
                self.assertTrue(self.held())
                self.assertEqual(len(self.icloud.lookup_calls), 1, "a request went out during the wait")

    def test_a_photo_throttled_twice_fails_and_the_rest_go_on(self) -> None:
        self.cdn.answer = lambda asset, size: (_answer(429, {"Retry-After": "0.05"}) if asset == self.exports[3] else None)
        self.fetch(self.exports[:20])
        self.wait(lambda: len(self.ended()) + len(self.ended("asset_failed")) == 20, "the downloads")
        self.assertEqual(set(self.ended("asset_failed")), {self.exports[3]})
        self.assertEqual([a for _, a, _, _ in self.cdn.log].count(self.exports[3]), 2)

    def test_the_window_goes_on_while_exports_wait(self) -> None:
        self.cdn.answer = lambda asset, size: (_answer(429, {"Retry-After": "60"}) if asset.startswith("export") else None)
        self.fetch(self.exports[:20], "thumb")
        self.wait(self.held, "the throttle")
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
            for key in downloads._running_exports_locked():
                del downloads._dl_active[key[0]], downloads._fetch_state[key]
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
            unwrapped = PyiCloudAPIResponseException("Unavailable", 503, response=response)
            with self.subTest(header=header), self.assertRaises(Exception) as caught:
                _raise_from_session_error(unwrapped, unwrapped)
            self.assertEqual(_asked_to_wait_s(caught.exception), wait_s)
            self.assertEqual(_asked_to_wait_s(unwrapped), wait_s)  # as a Shared Album's page raises it


if __name__ == "__main__":
    unittest.main()
