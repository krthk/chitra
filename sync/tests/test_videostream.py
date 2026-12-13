"""Exercise production streaming transport against a synthetic HTTP CDN."""
import threading
import io
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.error import HTTPError
from urllib.request import Request, urlopen

import requests
from fake_cloudkit import FakeTransport, real_session

from chitra_sync.videostream import VideoStream


class VideoStreamTests(unittest.TestCase):
    def setUp(self):
        self.payload = bytes(range(256)) * 8192
        self.ranges = []
        self.mode = "range"
        self.stalled = threading.Event()
        self.release = threading.Event()
        owner = self

        class CDN(BaseHTTPRequestHandler):
            def log_message(self, *_args):
                pass

            def do_GET(self):
                requested = self.headers.get("Range", "bytes=0-")
                owner.ranges.append(requested)
                if owner.mode == "expired":
                    self.send_error(403)
                    return
                left, right = requested[6:].split("-")
                size = len(owner.payload)
                start = int(left) if left else max(0, size - int(right))
                end = min(size - 1, int(right)) if left and right else size - 1
                if owner.mode == "ignore":
                    start, end = 0, size - 1
                self.send_response(200 if owner.mode == "ignore" else 206)
                self.send_header("Content-Length", str(end - start + 1))
                self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
                self.end_headers()
                if owner.mode == "stall":
                    owner.stalled.set()
                    owner.release.wait(5)
                try:
                    self.wfile.write(owner.payload[start:end + 1])
                except (BrokenPipeError, ConnectionResetError):
                    pass

        self.cdn = ThreadingHTTPServer(("127.0.0.1", 0), CDN)
        self.thread = threading.Thread(target=self.cdn.serve_forever, daemon=True)
        self.thread.start()
        self.failures = []
        self.stream = VideoStream(
            lambda byte_range: requests.get(
                f"http://127.0.0.1:{self.cdn.server_port}/video",
                headers={"Range": byte_range}, stream=True, timeout=(3, 30)),
            self.failures.append,
        )

    def tearDown(self):
        self.stream.close()
        self.release.set()
        self.cdn.shutdown()
        self.cdn.server_close()

    def read(self, byte_range):
        return urlopen(Request(self.stream.url, headers={"Range": byte_range}), timeout=3)

    def test_first_and_tail_ranges_do_not_fetch_complete_video(self):
        with self.read("bytes=0-1023") as response:
            self.assertEqual(response.status, 206)
            self.assertEqual(response.read(), self.payload[:1024])
            self.assertEqual(response.headers["Content-Range"], f"bytes 0-1023/{len(self.payload)}")
        with self.read("bytes=-512") as response:
            self.assertEqual(response.read(), self.payload[-512:])
        self.assertEqual(self.ranges, ["bytes=0-1023", "bytes=-512"])
        self.assertEqual(self.failures, [])

    def test_token_and_malformed_range_never_reach_cdn(self):
        for url, value, status in [(self.stream.url + "wrong", "bytes=0-1", 404),
                                   (self.stream.url, "bytes=0-1,3-4", 416)]:
            with self.assertRaises(HTTPError) as caught:
                urlopen(Request(url, headers={"Range": value}), timeout=3)
            self.assertEqual(caught.exception.code, status)
            caught.exception.close()
        self.assertEqual(self.ranges, [])

    def test_ignored_range_and_expiry_fail_without_serving_wrong_bytes(self):
        for mode in ["ignore", "expired"]:
            self.mode = mode
            with self.assertRaises(HTTPError) as caught:
                self.read("bytes=1024-2047")
            self.assertEqual(caught.exception.code, 502)
            caught.exception.close()
        self.assertTrue(self.failures)

    def test_close_revokes_endpoint(self):
        self.stream.close()
        with self.assertRaises((OSError, HTTPError)):
            self.read("bytes=0-1")

    def test_cancel_interrupts_a_stalled_upstream_read(self):
        self.mode = "stall"
        finished = threading.Event()

        def read():
            try:
                with self.read("bytes=0-1023") as response:
                    response.read()
            except OSError:
                pass
            finally:
                finished.set()

        thread = threading.Thread(target=read, daemon=True)
        thread.start()
        self.assertTrue(self.stalled.wait(3))
        closed = threading.Event()

        def close():
            self.stream.close()
            closed.set()

        closer = threading.Thread(target=close, daemon=True)
        closer.start()
        try:
            self.assertTrue(closed.wait(3), "cancellation waited for the upstream body")
        finally:
            self.release.set()
        self.assertTrue(finished.wait(3), "cancelled HTTP body read did not terminate")
        thread.join(timeout=3)
        closer.join(timeout=3)
        acquired = 0
        try:
            for _ in range(4):
                self.assertTrue(self.stream._server.slots.acquire(timeout=3), "stream handler retained a slot")
                acquired += 1
        finally:
            for _ in range(acquired):
                self.stream._server.slots.release()

    def test_head_reports_size_without_fetching_the_body(self):
        with urlopen(Request(self.stream.url, method="HEAD"), timeout=3) as response:
            self.assertEqual(response.status, 200)
            self.assertEqual(int(response.headers["Content-Length"]), len(self.payload))
            self.assertEqual(response.read(), b"")
        self.assertEqual(self.ranges, ["bytes=0-0"])


class StreamProtocolTests(unittest.TestCase):
    def test_medium_rendition_is_streamed_without_cache_registration(self):
        from chitra_sync.server import SyncServer
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            output = io.StringIO()
            srv = SyncServer(db_path=root / "catalog.db", cache_dir=root / "cache",
                             session_dir=root / "session", out_stream=output, err_stream=io.StringIO(),
                             load_apple_id_fn=lambda: None)
            urls = []

            def get(_method, url, **_kwargs):
                urls.append(url)
                return SimpleNamespace(status_code=206,
                    headers={"Content-Range": "bytes 0-1/1000", "Content-Length": "2"},
                    iter_content=lambda _size: [b"OK"], close=lambda: None)

            asset = SimpleNamespace(versions={"medium": {"url": "https://cvws.icloud-content.com/medium"},
                                              "original": {"url": "https://cvws.icloud-content.com/original"},
                                              "thumb": {"url": "https://cvws.icloud-content.com/small"}},
                                    _service=SimpleNamespace(session=SimpleNamespace(request_raw=get)))
            try:
                with patch.object(srv, "_lookup_live_asset", return_value=("icloud", asset)) as lookup:
                    srv._prepare_video_stream("clip", 7, 0)
                    event = json.loads(output.getvalue().splitlines()[-1])
                    self.assertEqual(event["event"], "video_stream_ready")
                    self.assertEqual(event["request_id"], 7)
                    self.assertTrue(event["url"].startswith("http://127.0.0.1:"))
                    with urlopen(Request(event["url"], headers={"Range": "bytes=0-1"}), timeout=3) as response:
                        self.assertEqual(response.read(), b"OK")
                        self.assertEqual(response.headers.get("Content-Type"), "video/mp4")
                        self.assertEqual(response.headers.get("X-Content-Type-Options"), "nosniff")
                    # Browser-originated requests and foreign Host headers are rejected.
                    for bad_headers in (
                        {"Origin": "https://evil.example", "Range": "bytes=0-1"},
                        {"Sec-Fetch-Site": "cross-site", "Range": "bytes=0-1"},
                        {"Host": "attacker.example", "Range": "bytes=0-1"},
                    ):
                        with self.assertRaises(HTTPError) as denied:
                            urlopen(Request(event["url"], headers=bad_headers), timeout=3)
                        self.assertEqual(denied.exception.code, 403)
                        denied.exception.close()
                    self.assertEqual(urls, ["https://cvws.icloud-content.com/medium"])
                    lookup.assert_called_once_with("clip", wait_for_batch=False, tier="video")
                    self.assertFalse(list((root / "cache").rglob("*.mp4")))
            finally:
                stream = srv._video_stream
                srv.shutdown()
                if stream:
                    stream.close()

    def test_expired_link_falls_back_without_touching_the_session(self):
        from chitra_sync.server import SyncServer
        # 416 is an answer for the player (a seek past the end), not a failed stream.
        for status, answered, failed in ((401, 502, True), (410, 502, True), (416, 416, False)):
            with self.subTest(status=status), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                output = io.StringIO()
                srv = SyncServer(db_path=root / "catalog.db", cache_dir=root / "cache",
                                 session_dir=root / "session", out_stream=output, err_stream=io.StringIO(),
                                 load_apple_id_fn=lambda: None)
                transport = FakeTransport((status, b""))
                asset = SimpleNamespace(versions={"medium": {"url": "https://cvws.icloud-content.com/medium"}},
                                        _service=SimpleNamespace(session=real_session(tmp, transport)))
                try:
                    srv._auth_ready.set()
                    with patch.object(srv, "_lookup_live_asset", return_value=("icloud", asset)):
                        srv._prepare_video_stream("clip", 7, 0)
                    url = json.loads(output.getvalue().splitlines()[-1])["url"]
                    with self.assertRaises(HTTPError) as caught:
                        urlopen(Request(url, headers={"Range": "bytes=0-1"}), timeout=3)
                    self.assertEqual(caught.exception.code, answered)
                    caught.exception.close()
                    self.assertEqual("video_stream_failed" in output.getvalue(), failed)
                    self.assertTrue(srv._auth_ready.is_set())
                finally:
                    stream = srv._video_stream
                    srv.shutdown()
                    if stream:
                        stream.close()
                self.assertTrue(transport.responses[0].raw.closed)

    def test_cancelled_resolution_cannot_publish_a_stale_url(self):
        from chitra_sync.server import SyncServer
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            output = io.StringIO()
            srv = SyncServer(db_path=root / "catalog.db", cache_dir=root / "cache",
                             session_dir=root / "session", out_stream=output, err_stream=io.StringIO(),
                             load_apple_id_fn=lambda: None)
            try:
                with patch.object(srv, "_lookup_live_asset", side_effect=lambda *a, **k: srv._close_video()):
                    srv._prepare_video_stream("old-clip", 2, 0)
                self.assertEqual(output.getvalue(), "")
                self.assertIsNone(srv._video_stream)
            finally:
                srv.shutdown()


if __name__ == "__main__":
    unittest.main()
