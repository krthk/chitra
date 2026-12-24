"""Exercise the production play-from-the-download transport against a synthetic CDN.

The fake CDN answers like Apple's (200 + full Content-Range for ``bytes=0-``, 206 for
everything else), records every requested range, and can hold delivery at chosen byte
positions so a test controls exactly how far the download has got. Tests wait on events
and conditions, never on sleeps; GUARD only keeps a lost wakeup from hanging the suite.
"""
import http.client
import io
import json
import os
import socket
import sqlite3
import tempfile
import threading
import unittest
from contextlib import closing
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch
from urllib.error import HTTPError
from urllib.request import Request, urlopen

import requests
from fake_cloudkit import FakeTransport, real_session

from chitra_sync import videostream
from chitra_sync.videostream import PlayableDownload, StreamError, VideoStream

GUARD = 10.0  # against a hang, not a timing assertion
MIB = 1024 * 1024


class Gate:
    """Holds every request that started below ``position`` once it has sent that many bytes."""

    def __init__(self, position):
        self.position = position
        self.reached = threading.Event()
        self.release = threading.Event()


class FakeCDN:
    def __init__(self):
        self.payload = bytes(range(256)) * (8 * MIB // 256)
        self.mode = "apple"  # apple | ignore | expired | error | changed | cut
        self.fail_first = 0  # answer this many requests with 503
        self.cut_at = 100_000  # "cut": first answer drops the connection after this many bytes
        self.ranges = []
        self.cond = threading.Condition()
        self.gates = []
        self.header_holds = {}  # range header -> Gate held before the answer's headers
        self.holds = {}  # range header -> Gate held before any body byte is sent
        self.stopping = False
        owner = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_args):
                pass

            def do_GET(self):
                owner.serve(self)

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def open_range(self, byte_range):
        return requests.get(f"http://127.0.0.1:{self.server.server_port}/video",
                            headers={"Range": byte_range}, stream=True, timeout=(3, 30))

    def gate(self, position):
        gate = Gate(position)
        self.gates.append(gate)
        return gate

    def hold(self, byte_range):
        gate = Gate(0)
        self.holds[byte_range] = gate
        self.gates.append(gate)
        return gate

    def hold_headers(self, byte_range):
        gate = Gate(0)
        self.header_holds[byte_range] = gate
        self.gates.append(gate)
        return gate

    def wait_for_requests(self, count):
        with self.cond:
            self.cond.wait_for(lambda: len(self.ranges) >= count, timeout=GUARD)
            return list(self.ranges)

    def serve(self, handler):
        requested = handler.headers.get("Range", "bytes=0-")
        with self.cond:
            self.ranges.append(requested)
            index = len(self.ranges)
            self.cond.notify_all()
        hold = self.header_holds.get(requested)
        if hold is not None:
            hold.reached.set()
            if not hold.release.wait(GUARD):
                return
        if self.mode == "expired":
            handler.send_error(403)
            return
        if self.mode == "error" or index <= self.fail_first:
            handler.send_error(503)
            return
        left, right = requested[6:].split("-")
        size = len(self.payload)
        start = int(left) if left else max(0, size - int(right))
        end = min(size - 1, int(right)) if left and right else size - 1
        if self.mode == "ignore":
            handler.send_response(200)  # a server that ignores Range: whole file, no Content-Range
            start, end = 0, size - 1
            handler.send_header("Content-Length", str(size))
        elif start == 0 and requested == "bytes=0-":
            handler.send_response(200)  # like Apple
            handler.send_header("Content-Length", str(end - start + 1))
            handler.send_header("Content-Range", f"bytes 0-{size - 1}/{size}")
        else:
            reported = size + 1 if self.mode == "changed" and index > 1 else size
            handler.send_response(206)
            handler.send_header("Content-Length", str(end - start + 1))
            handler.send_header("Content-Range", f"bytes {start}-{end}/{reported}")
        handler.send_header("Content-Type", "video/quicktime")
        handler.end_headers()
        hold = self.holds.get(requested)
        if hold is not None:
            hold.reached.set()
            if not hold.release.wait(GUARD):
                return
        origin = start
        stop_at = end + 1
        if self.mode == "cut" and index == self.fail_first + 1:
            stop_at = min(stop_at, start + self.cut_at)
        position = start
        try:
            while position < stop_at and not self.stopping:
                limit = stop_at
                for gate in self.gates:
                    if origin >= gate.position or gate in self.holds.values():
                        continue
                    if position >= gate.position:
                        gate.reached.set()
                        if not gate.release.wait(GUARD):
                            return
                    else:
                        limit = min(limit, gate.position)
                chunk_end = min(position + 64 * 1024, limit)
                handler.wfile.write(self.payload[position:chunk_end])
                position = chunk_end
            if self.mode == "cut" and index == self.fail_first + 1:
                handler.connection.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass

    def close(self):
        self.stopping = True
        for gate in self.gates:
            gate.release.set()
        self.server.shutdown()
        self.server.server_close()


class Tracked:
    """A response that notes when it was closed (the real one stays underneath)."""

    def __init__(self, response):
        self._response = response
        self.closed = threading.Event()

    def __getattr__(self, name):
        return getattr(self._response, name)

    def close(self):
        self.closed.set()
        self._response.close()


class DownloadCase(unittest.TestCase):
    def setUp(self):
        self.cdn = FakeCDN()
        self.tmp = tempfile.TemporaryDirectory()
        self.target = Path(self.tmp.name) / "videos" / "clip.mp4"
        self.completed = []
        self.completed_event = threading.Event()
        self.failures = []
        self.failed_event = threading.Event()
        self.responses = []
        self.opened = []
        self.closeables = []

    def tearDown(self):
        for closeable in self.closeables:
            closeable.close()
        self.cdn.close()
        self.tmp.cleanup()

    def on_complete(self, size):
        self.completed.append(size)
        self.completed_event.set()

    def on_failed(self, reason):
        self.failures.append(reason)
        self.failed_event.set()

    def open_range(self, byte_range):
        response = Tracked(self.cdn.open_range(byte_range))
        self.responses.append(response)
        return response

    def download(self):
        download = PlayableDownload(self.open_range, self.target, self.on_complete, self.on_failed)
        self.closeables.append(download)
        return download

    def stream(self, download=None):
        stream = VideoStream(download or self.download())
        self.closeables.append(stream)
        return stream

    def leftovers(self):
        return [p.name for p in self.target.parent.iterdir() if p.name.startswith(".chitra_")]

    def get(self, stream, byte_range=None, method="GET"):
        headers = {"Range": byte_range} if byte_range else {}
        return urlopen(Request(stream.url, headers=headers, method=method), timeout=GUARD)

    def rd(self, download, offset, limit):
        return download.read(offset, limit, abandoned=lambda: False)

    def read_exact(self, download, offset, count):
        data = b""
        while len(data) < count:
            data += self.rd(download, offset + len(data), count - len(data))
        return data


class PlayFromDownloadTests(DownloadCase):
    def test_apple_200_answer_to_open_range_plays(self):
        # Root cause of the old fallback: Apple answers "bytes=0-" with 200, not 206.
        stream = self.stream()
        with self.get(stream, "bytes=0-1023") as response:
            self.assertEqual(response.status, 206)
            self.assertEqual(response.read(), self.cdn.payload[:1024])
            self.assertEqual(response.headers["Content-Range"], f"bytes 0-1023/{len(self.cdn.payload)}")
            self.assertEqual(response.headers["Content-Type"], "video/quicktime")
        self.assertEqual(self.cdn.ranges[0], "bytes=0-")
        self.assertEqual(self.failures, [])

    def test_200_for_a_range_that_starts_above_zero_fails_the_stream(self):
        self.cdn.mode = "ignore"
        self.cdn.gate(512 * 1024)
        download = self.download()
        download.wait_total()
        with self.assertRaises(StreamError):
            self.rd(download, 6 * MIB, 10)  # a block fetch at 6 MiB gets a 200: the range was ignored
        self.assertTrue(self.failed_event.wait(GUARD))
        self.assertEqual(len(self.failures), 1)
        self.assertEqual(self.leftovers(), [])

    def test_first_bytes_are_served_while_the_rest_is_held_back(self):
        gate = self.cdn.gate(256 * 1024)
        stream = self.stream()
        with self.get(stream) as response:  # no Range header: a plain 200
            self.assertEqual(response.status, 200)
            self.assertEqual(int(response.headers["Content-Length"]), len(self.cdn.payload))
            self.assertEqual(response.read(1024), self.cdn.payload[:1024])
            self.assertTrue(gate.reached.wait(GUARD))
            self.assertEqual(self.completed, [])
            self.assertFalse(self.target.exists())
            gate.release.set()
            self.assertEqual(response.read(), self.cdn.payload[1024:])
        self.assertTrue(self.completed_event.wait(GUARD))

    def test_far_seek_is_one_block_then_the_main_download_follows_a_used_up_block(self):
        seek = 6 * MIB
        gate = self.cdn.gate(512 * 1024)
        self.cdn.gate(seek + MIB + 256 * 1024)  # holds the moved main download, or it goes on to the holes
        with patch.object(PlayableDownload, "HOT_SEC", float("inf")):
            download = self.download()
            total = download.wait_total()
            self.read_exact(download, 512 * 1024 - 1, 1)  # everything below the gate is on disk
            self.assertEqual(self.rd(download, seek, 100), self.cdn.payload[seek:seek + 100])
            self.read_exact(download, seek + MIB - 1, 1)  # the whole block is on disk
            self.assertEqual(self.cdn.ranges, ["bytes=0-", f"bytes={seek}-{seek + MIB - 1}"])
            self.assertFalse(self.completed)
            # A reader that is really waiting past the block pulls the main download there.
            self.assertEqual(self.read_exact(download, seek + MIB, 10),
                             self.cdn.payload[seek + MIB:seek + MIB + 10])
        self.assertEqual(self.cdn.ranges[2], f"bytes={seek + MIB}-")
        self.assertEqual(total, len(self.cdn.payload))
        self.assertEqual(len(self.cdn.ranges), 3)
        self.assertFalse(gate.release.is_set())

    def test_a_block_not_used_up_within_hot_seconds_does_not_move_the_main_download(self):
        self.cdn.gate(512 * 1024)
        with patch.object(PlayableDownload, "HOT_SEC", 0.0):
            download = self.download()
            download.wait_total()
            self.read_exact(download, 512 * 1024 - 1, 1)
            seek = 6 * MIB
            self.read_exact(download, seek, 1)
            self.read_exact(download, seek + MIB - 1, 1)
            self.read_exact(download, seek + MIB, 10)  # past the block, but it was not hot: another block
        self.assertEqual(self.cdn.ranges, ["bytes=0-", f"bytes={seek}-{seek + MIB - 1}",
                                           f"bytes={seek + MIB}-{seek + 2 * MIB - 1}"])

    def test_stray_reads_cost_one_request_each_and_leave_the_main_download_alone(self):
        gate = self.cdn.gate(512 * 1024)
        download = self.download()
        download.wait_total()
        self.read_exact(download, 512 * 1024 - 1, 1)
        offsets = [3 * MIB, 5 * MIB]
        for _ in range(3):
            for offset in offsets:
                self.assertEqual(self.rd(download, offset, 100), self.cdn.payload[offset:offset + 100])
                self.assertEqual(self.rd(download, offset + 300, 50), self.cdn.payload[offset + 300:offset + 350])
        self.assertEqual(self.cdn.ranges, ["bytes=0-"] + [f"bytes={o}-{o + MIB - 1}" for o in offsets])
        self.assertFalse(gate.release.is_set())

    def test_completion_fills_holes_and_replay_is_free(self):
        gate = self.cdn.gate(MIB)
        with patch.object(PlayableDownload, "HOT_SEC", float("inf")):
            download = self.download()
            total = download.wait_total()
            self.assertEqual(total, len(self.cdn.payload))
            # Held at 1 MiB with all of it on disk. Bytes only sent so far would be dropped when the
            # main download moves, and the hole's request would start below the gate and stop at it.
            self.read_exact(download, MIB - 1, 1)
            seek = 4 * MIB  # beyond what the held main download would reach on its own
            self.rd(download, seek, 10)
            self.read_exact(download, seek + MIB - 1, 1)
            # The block just used up is where playback is: the main download moves there and finishes the file.
            self.read_exact(download, seek + MIB, 10)
            self.assertTrue(
                self.completed_event.wait(GUARD),
                f"download did not complete; ranges={self.cdn.ranges!r} present={download._present!r} "
                f"failures={self.failures!r}",
            )
        self.assertEqual(self.completed, [total])
        self.assertEqual(self.target.read_bytes(), self.cdn.payload)
        self.assertEqual(self.leftovers(), [])
        self.assertEqual(self.cdn.ranges[0], "bytes=0-")
        self.assertEqual(self.cdn.ranges[1], f"bytes={seek}-{seek + MIB - 1}")
        self.assertEqual(self.cdn.ranges[2], f"bytes={seek + MIB}-")
        self.assertEqual(self.cdn.ranges[3], f"bytes={MIB}-{seek - 1}")  # the hole behind the seek
        self.assertEqual(len(self.cdn.ranges), 4)
        requests_before = len(self.cdn.ranges)
        stream = self.stream(download)
        with self.get(stream) as response:
            self.assertEqual(response.read(), self.cdn.payload)
        with self.get(stream, "bytes=-1000") as response:
            self.assertEqual(response.read(), self.cdn.payload[-1000:])
        self.assertEqual(len(self.cdn.ranges), requests_before)
        self.assertEqual(self.completed, [total])
        gate.release.set()

    def visit(self, stream, start, count):
        """One player connection: ask for ``bytes=start-``, read ``count`` bytes, leave it open.

        The endpoint speaks HTTP/1.0, so the socket belongs to the response: the caller keeps
        it and closes it when the player would."""
        port = int(stream.url.split(":")[2].split("/")[0])
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=GUARD)
        conn.request("GET", stream.url.split(str(port))[1], headers={"Range": f"bytes={start}-", "Connection": "close"})
        response = conn.getresponse()
        self.assertEqual(response.status, 206, f"request at {start} was refused")
        data = response.read(count)
        self.assertEqual(data, self.cdn.payload[start:start + count])
        return response

    def test_rapid_visits_to_two_far_tracks_never_move_the_main_download(self):
        # What FFmpeg does after a seek on Apple's files: one packet from the video data, one
        # from a metadata track far away, again and again, each on a new connection that is
        # opened before the previous one is closed. Nothing consumes a block, so the handler
        # must not run ahead of the few hundred bytes read: it would reach the end of the
        # block, which would look like playback using it up (SEND_BUFFER_BYTES prevents that).
        self.cdn.gate(512 * 1024)
        a, b = 3 * MIB, 5 * MIB
        download = self.download()
        download.wait_total()
        stream = self.stream(download)
        previous = None
        for i in range(40):
            conn = self.visit(stream, (a if i % 2 == 0 else b) + (i if i > 1 else 0), 300)
            if i < 2:
                self.read_exact(download, (a if i == 0 else b) + MIB - 1, 1)  # the whole block is on disk
            if previous is not None:
                previous.close()
            previous = conn
        previous.close()
        self.assertEqual([r for r in self.cdn.ranges if r.endswith("-")], ["bytes=0-"])  # main never moved
        for origin in (a, b):
            self.assertEqual(sum(r.startswith(f"bytes={origin}-") for r in self.cdn.ranges), 1)
        self.assertEqual(len(self.cdn.ranges), 3)

    def test_only_the_region_that_uses_up_its_block_gets_the_main_download(self):
        # After a seek the player needs three far-apart regions at once. One is consumed fast
        # (short connections that each advance), two are visited with tiny reads. The main
        # download must go once, to the end of the consumed block, and not to the others.
        self.cdn.gate(512 * 1024)
        self.cdn.gate(4 * MIB + 256 * 1024)  # holds the redirected main download part way
        fast, slow = 3 * MIB, (5 * MIB, 7 * MIB)
        with patch.object(PlayableDownload, "HOT_SEC", float("inf")):
            download = self.download()
            download.wait_total()
            stream = self.stream(download)
            step = 64 * 1024
            previous = None
            for position in range(fast, fast + MIB, step):
                conns = [self.visit(stream, position, step)]
                conns += [self.visit(stream, origin + (position - fast) // 16, 100) for origin in slow]
                for conn in [previous] if previous else []:
                    conn.close()
                previous = conns[0]
                for conn in conns[1:]:
                    conn.close()
            last = self.visit(stream, fast + MIB, 100)  # playback runs on past the block
            last.close()
            previous.close()
        blocks = {f"bytes={origin}-{origin + MIB - 1}" for origin in (fast,) + slow}
        # The one redirect is the hole right behind the consumed block, up to the next data on disk.
        self.assertEqual(self.cdn.ranges[0], "bytes=0-")
        self.assertEqual(set(self.cdn.ranges[1:4]), blocks)
        self.assertEqual(self.cdn.ranges[4:], [f"bytes={fast + MIB}-{slow[0] - 1}"])

    def test_a_client_that_hangs_up_while_waiting_costs_no_slot_and_no_redirect(self):
        self.cdn.gate(512 * 1024)
        offset = 5 * MIB
        held = self.cdn.hold(f"bytes={offset}-{offset + MIB - 1}")
        stream = self.stream()
        port = int(stream.url.split(":")[2].split("/")[0])
        path = stream.url.split(str(port))[1]
        gone = socket.create_connection(("127.0.0.1", port), timeout=GUARD)
        gone.sendall(f"GET {path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nRange: bytes={offset}-\r\n\r\n".encode())
        self.assertTrue(held.reached.wait(GUARD))  # its block is being fetched; the reader waits
        gone.close()
        with self.get(stream, "bytes=0-10") as response:  # another request nudges the waiting reader
            self.assertEqual(response.read(), self.cdn.payload[:11])
        acquired = 0
        try:
            for _ in range(videostream._SLOT_COUNT):  # the abandoned handler lets go of its slot
                self.assertTrue(stream._server.slots.acquire(timeout=GUARD), "abandoned handler kept its slot")
                acquired += 1
        finally:
            for _ in range(acquired):
                stream._server.slots.release()
        self.assertEqual(self.cdn.ranges, ["bytes=0-", f"bytes={offset}-{offset + MIB - 1}"])

    def test_paused_player_does_not_fail_the_stream(self):
        # A client that stops reading must not hit the request timeout while the body is
        # written. The wait below is the one unavoidable one: the timeout can only fire
        # (in the broken version) once that much time has passed.
        self.cdn.payload = bytes(range(256)) * (16 * MIB // 256)
        with patch.object(videostream, "REQUEST_TIMEOUT", 0.2):
            stream = self.stream()
        port = int(stream.url.split(":")[2].split("/")[0])
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=GUARD)
        conn.sock = socket.socket()
        conn.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 64 * 1024)  # before connecting
        conn.sock.settimeout(GUARD)
        conn.sock.connect(("127.0.0.1", port))
        conn.request("GET", stream.url.split(str(port))[1])
        response = conn.getresponse()
        self.assertEqual(response.status, 200)
        self.assertTrue(self.completed_event.wait(GUARD))  # the whole file is on disk; the writer is stuck
        threading.Event().wait(1.0)  # five times the request timeout
        data = response.read()
        conn.close()
        self.assertEqual(data, self.cdn.payload)
        self.assertEqual(self.failures, [])

    def test_close_before_completion_leaves_nothing(self):
        gate = self.cdn.gate(256 * 1024)
        download = self.download()
        download.wait_total()
        self.read_exact(download, 256 * 1024 - 1, 1)
        outcome = []

        def reader():
            try:
                self.rd(download, 300_000, 10)  # just past the gate: waits for the main download
                outcome.append("data")
            except StreamError:
                outcome.append("released")

        thread = threading.Thread(target=reader, daemon=True)
        thread.start()
        download.close()
        thread.join(GUARD)
        self.assertEqual(outcome, ["released"])
        self.assertTrue(all(r.closed.is_set() for r in self.responses))
        self.assertTrue(download.retired.wait(GUARD))
        self.assertFalse(self.target.exists())
        self.assertEqual(self.leftovers(), [])
        self.assertEqual(self.completed, [])
        with self.assertRaises(StreamError):
            self.rd(download, 0, 1)
        download.close()  # idempotent
        gate.release.set()

    def test_close_returns_while_a_worker_waits_for_headers(self):
        held = self.cdn.hold_headers("bytes=0-")
        download = self.download()
        self.assertTrue(held.reached.wait(GUARD))  # the main worker has no response to interrupt
        download.close()
        self.assertFalse(download.retired.is_set())  # close() returned; cleanup waits for the worker
        held.release.set()
        self.assertTrue(download.retired.wait(GUARD))
        self.assertEqual(self.leftovers(), [])
        self.assertFalse(self.target.exists())
        self.assertEqual(self.completed, [])
        self.assertEqual(self.failures, [])

    def test_halted_during_the_retry_delay_makes_no_further_request(self):
        self.cdn.mode = "error"
        waiting = threading.Event()

        class Delays:
            def __getitem__(self, _index):
                waiting.set()  # asked under the lock just before the worker waits out the delay
                return GUARD

        with patch.object(PlayableDownload, "RETRY_DELAYS", Delays()):
            download = self.download()
            self.assertTrue(waiting.wait(GUARD))
            download.close()  # takes the lock only once the worker is waiting
            self.assertTrue(download.retired.wait(GUARD))
        self.assertEqual(self.cdn.ranges, ["bytes=0-"])
        self.assertEqual(self.failures, [])

    def test_short_writes_still_produce_the_whole_file(self):
        real = os.pwrite

        def short(fd, data, offset):
            return real(fd, bytes(data[:1000]), offset)

        with patch.object(videostream.os, "pwrite", short):
            self.download()
            self.assertTrue(self.completed_event.wait(GUARD))
        self.assertEqual(self.target.read_bytes(), self.cdn.payload)

    def test_close_keeps_a_finished_file(self):
        download = self.download()
        self.assertTrue(self.completed_event.wait(GUARD))
        download.close()
        self.assertEqual(self.target.read_bytes(), self.cdn.payload)

    def test_transient_errors_are_retried(self):
        self.cdn.fail_first = 1
        self.cdn.mode = "cut"  # and the first good answer drops the connection part way
        with patch.object(PlayableDownload, "RETRY_DELAYS", (0, 0)):
            self.download()
            self.assertTrue(self.completed_event.wait(GUARD))
        self.assertEqual(self.target.read_bytes(), self.cdn.payload)
        self.assertEqual(self.failures, [])
        self.assertEqual(self.cdn.ranges[:2], ["bytes=0-", "bytes=0-"])
        resumed = self.cdn.ranges[2]
        self.assertTrue(0 <= int(resumed[6:-1]) <= self.cdn.cut_at)  # resumed from where it got to

    def test_persistent_error_fails_once_and_releases_readers(self):
        self.cdn.mode = "error"
        with patch.object(PlayableDownload, "RETRY_DELAYS", (0, 0)):
            download = self.download()
            with self.assertRaises(StreamError):
                self.rd(download, 0, 10)
            with self.assertRaises(StreamError):
                download.wait_total()
        self.assertTrue(self.failed_event.wait(GUARD))
        self.assertEqual(len(self.failures), 1)
        self.assertNotIn("http://", self.failures[0])
        self.assertEqual(self.cdn.ranges, ["bytes=0-"] * PlayableDownload.MAX_ATTEMPTS)
        self.assertFalse(self.target.exists())
        self.assertEqual(self.leftovers(), [])

    def test_expired_link_fails_without_retry(self):
        self.cdn.mode = "expired"
        download = self.download()
        with self.assertRaises(StreamError):
            self.rd(download, 0, 10)
        self.assertTrue(self.failed_event.wait(GUARD))
        self.assertEqual(self.cdn.ranges, ["bytes=0-"])
        self.assertEqual(len(self.failures), 1)

    def test_changed_total_fails(self):
        self.cdn.mode = "changed"
        self.cdn.gate(512 * 1024)
        download = self.download()
        download.wait_total()
        with self.assertRaises(StreamError):
            self.rd(download, 6 * MIB, 10)  # the block answer reports a different total
        self.assertTrue(self.failed_event.wait(GUARD))
        self.assertEqual(len(self.failures), 1)
        self.assertEqual(self.leftovers(), [])


class VideoStreamHttpTests(DownloadCase):
    def test_token_range_and_origin_checks(self):
        stream = self.stream()
        for url, value, status in [(stream.url + "wrong", "bytes=0-1", 404),
                                   (stream.url, "bytes=0-1,3-4", 416),
                                   (stream.url, "bytes=5-2", 416),
                                   (stream.url, f"bytes={len(self.cdn.payload)}-", 416)]:
            with self.assertRaises(HTTPError) as caught:
                urlopen(Request(url, headers={"Range": value}), timeout=GUARD)
            self.assertEqual(caught.exception.code, status)
            if status == 416 and value.endswith("-") and "," not in value:
                self.assertEqual(caught.exception.headers["Content-Range"], f"bytes */{len(self.cdn.payload)}")
            caught.exception.close()
        for bad in ({"Origin": "https://evil.example"}, {"Sec-Fetch-Site": "cross-site"},
                    {"Host": "attacker.example"}):
            with self.assertRaises(HTTPError) as denied:
                urlopen(Request(stream.url, headers={"Range": "bytes=0-1", **bad}), timeout=GUARD)
            self.assertEqual(denied.exception.code, 403)
            denied.exception.close()

    def test_a_client_that_hangs_up_before_the_first_answer_frees_its_slot(self):
        held = self.cdn.hold_headers("bytes=0-")
        stream = self.stream()
        port = int(stream.url.split(":")[2].split("/")[0])
        path = stream.url.split(str(port))[1]
        gone = socket.create_connection(("127.0.0.1", port), timeout=GUARD)
        gone.sendall(f"GET {path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nRange: bytes=0-9\r\n\r\n".encode())
        self.assertTrue(held.reached.wait(GUARD))  # the first answer is still held
        gone.close()
        acquired = 0
        try:
            for _ in range(videostream._SLOT_COUNT):  # the handler lets go before any header arrives
                self.assertTrue(stream._server.slots.acquire(timeout=GUARD), "waiting handler kept its slot")
                acquired += 1
        finally:
            for _ in range(acquired):
                stream._server.slots.release()
        stayed = []
        thread = threading.Thread(target=lambda: stayed.append(self.get(stream, "bytes=0-9").read()), daemon=True)
        thread.start()
        held.release.set()
        thread.join(GUARD)
        self.assertEqual(stayed, [self.cdn.payload[:10]])

    def test_head_reports_size_without_a_body(self):
        stream = self.stream()
        with self.get(stream, method="HEAD") as response:
            self.assertEqual(response.status, 200)
            self.assertEqual(int(response.headers["Content-Length"]), len(self.cdn.payload))
            self.assertEqual(response.headers["Accept-Ranges"], "bytes")
            self.assertEqual(response.read(), b"")

    def test_suffix_and_tail_ranges(self):
        stream = self.stream()
        with self.get(stream, "bytes=-512") as response:
            self.assertEqual(response.status, 206)
            self.assertEqual(response.read(), self.cdn.payload[-512:])
        start = len(self.cdn.payload) - 100
        with self.get(stream, f"bytes={start}-") as response:
            self.assertEqual(response.read(), self.cdn.payload[start:])

    def test_failed_download_answers_502(self):
        self.cdn.mode = "expired"
        stream = self.stream()
        with self.assertRaises(HTTPError) as caught:
            self.get(stream, "bytes=0-1")
        self.assertEqual(caught.exception.code, 502)
        caught.exception.close()

    def test_close_revokes_endpoint(self):
        stream = self.stream()
        stream.close()
        with self.assertRaises((OSError, HTTPError)):
            self.get(stream, "bytes=0-1")

    def test_close_interrupts_a_client_waiting_on_held_bytes(self):
        self.cdn.gate(256 * 1024)
        stream = self.stream()
        waiting = threading.Event()
        schedule = PlayableDownload._schedule

        def schedule_and_signal(download, offset):
            waiting.set()  # the lock is held until the reader waits, so close() comes after it blocks
            return schedule(download, offset)

        finished = threading.Event()

        def read():
            try:
                with self.get(stream, "bytes=300000-300100") as response:
                    response.read()
            except OSError:
                pass
            finally:
                finished.set()

        with patch.object(PlayableDownload, "_schedule", schedule_and_signal):
            thread = threading.Thread(target=read, daemon=True)
            thread.start()
            self.assertTrue(waiting.wait(GUARD))
            stream.close()
            self.assertTrue(finished.wait(GUARD), "closing did not end the waiting HTTP read")
        acquired = 0
        try:
            for _ in range(videostream._SLOT_COUNT):  # no handler is left holding a slot
                self.assertTrue(stream._server.slots.acquire(timeout=GUARD), "stream handler retained a slot")
                acquired += 1
        finally:
            for _ in range(acquired):
                stream._server.slots.release()


class StreamProtocolTests(unittest.TestCase):
    def make_server(self, root):
        from chitra_sync.server import SyncServer
        output = io.StringIO()
        srv = SyncServer(db_path=root / "catalog.db", cache_dir=root / "cache",
                         session_dir=root / "session", out_stream=output, err_stream=io.StringIO(),
                         load_apple_id_fn=lambda: None)
        return srv, output

    @staticmethod
    def range_getter(payload, urls):
        def get(_method, url, **kwargs):
            urls.append(url)
            requested = kwargs["headers"]["Range"]
            left, right = requested[6:].split("-")
            end = min(len(payload) - 1, int(right)) if right else len(payload) - 1
            start = int(left)
            body = payload[start:end + 1]
            headers = {"Content-Range": f"bytes {start}-{end}/{len(payload)}", "Content-Length": str(len(body))}
            return SimpleNamespace(status_code=200 if requested == "bytes=0-" else 206, headers=headers,
                                   iter_content=lambda _size: [body], close=lambda: None)
        return get

    @staticmethod
    def watch(srv, *names):
        """Events by name, signalled as they are emitted."""
        seen = {name: threading.Event() for name in names}
        real = srv._emit

        def emit(event):
            real(event)
            if event.get("event") in seen:
                seen[event["event"]].set()

        srv._emit = emit
        return seen

    def test_medium_rendition_is_streamed_and_then_cached(self):
        payload = bytes(range(250)) * 4
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            srv, output = self.make_server(root)
            seen = self.watch(srv, "asset_ready")
            urls = []
            asset = SimpleNamespace(versions={"medium": {"url": "https://cvws.icloud-content.com/medium"},
                                              "original": {"url": "https://cvws.icloud-content.com/original"},
                                              "thumb": {"url": "https://cvws.icloud-content.com/small"}},
                                    _service=SimpleNamespace(session=SimpleNamespace(
                                        request_raw=self.range_getter(payload, urls))))
            try:
                with patch.object(srv, "_lookup_live_asset", return_value=("icloud", asset)) as lookup:
                    srv._prepare_video_stream("clip", 7, 0)
                    events = [json.loads(line) for line in output.getvalue().splitlines()]
                    ready = next(e for e in events if e["event"] == "video_stream_ready")
                    self.assertEqual(ready["request_id"], 7)
                    self.assertTrue(ready["url"].startswith("http://127.0.0.1:"))
                    with urlopen(Request(ready["url"], headers={"Range": "bytes=0-1"}), timeout=GUARD) as response:
                        self.assertEqual(response.read(), payload[:2])
                        self.assertEqual(response.headers.get("Content-Type"), "video/mp4")
                        self.assertEqual(response.headers.get("X-Content-Type-Options"), "nosniff")
                    for bad_headers in (
                        {"Origin": "https://evil.example", "Range": "bytes=0-1"},
                        {"Sec-Fetch-Site": "cross-site", "Range": "bytes=0-1"},
                        {"Host": "attacker.example", "Range": "bytes=0-1"},
                    ):
                        with self.assertRaises(HTTPError) as denied:
                            urlopen(Request(ready["url"], headers=bad_headers), timeout=GUARD)
                        self.assertEqual(denied.exception.code, 403)
                        denied.exception.close()
                    self.assertTrue(seen["asset_ready"].wait(GUARD))
                    self.assertEqual(set(urls), {"https://cvws.icloud-content.com/medium"})
                    lookup.assert_called_once_with("clip", wait_for_batch=False, tier="video")
                events = [json.loads(line) for line in output.getvalue().splitlines()]
                cached = next(e for e in events if e["event"] == "asset_ready")
                self.assertEqual((cached["asset_id"], cached["tier"], cached["source_id"]),
                                 ("clip", "video", "icloud"))
                self.assertEqual((root / "cache" / cached["rel_path"]).read_bytes(), payload)
                with closing(sqlite3.connect(root / "catalog.db")) as check:
                    rows = check.execute("SELECT tier, rel_path, size_bytes FROM cache_entries WHERE cache_key = ?",
                                         (cached["cache_key"],)).fetchall()
                self.assertEqual(rows, [("video", cached["rel_path"], len(payload))])
            finally:
                stream = srv._video_stream
                srv.shutdown()
                if stream:
                    stream.close()

    def test_already_cached_video_is_announced_without_a_stream(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            srv, output = self.make_server(root)
            asset = SimpleNamespace(versions={"medium": {"url": "https://cvws.icloud-content.com/medium"}},
                                    _service=SimpleNamespace(session=SimpleNamespace(
                                        request_raw=lambda *a, **k: self.fail("downloaded a cached video"))))
            try:
                with patch.object(srv, "_lookup_live_asset", return_value=("icloud", asset)):
                    cached = root / "cache" / "videos" / "x.mp4"
                    cached.parent.mkdir(parents=True)
                    cached.write_bytes(b"data")
                    with patch("chitra_sync.server.sharded_rel_path", return_value="videos/x.mp4"):
                        srv._prepare_video_stream("clip", 8, 0)
                events = [json.loads(line) for line in output.getvalue().splitlines()]
                self.assertEqual(events[-1]["event"], "asset_ready")
                self.assertEqual(events[-1]["rel_path"], "videos/x.mp4")
                self.assertEqual([e["event"] for e in events], ["asset_ready"])
            finally:
                srv.shutdown()

    def test_cached_video_whose_entry_cannot_be_recorded_reports_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            srv, output = self.make_server(root)
            asset = SimpleNamespace(versions={"medium": {"url": "https://cvws.icloud-content.com/medium"}},
                                    _service=SimpleNamespace(session=SimpleNamespace(request_raw=None)))
            try:
                cached = root / "cache" / "videos" / "x.mp4"
                cached.parent.mkdir(parents=True)
                cached.write_bytes(b"data")
                with patch.object(srv, "_lookup_live_asset", return_value=("icloud", asset)), \
                        patch("chitra_sync.server.sharded_rel_path", return_value="videos/x.mp4"), \
                        patch.object(srv.db, "record_cache_entry", side_effect=RuntimeError("closed")):
                    srv._prepare_video_stream("clip", 8, 0)
                events = [json.loads(line) for line in output.getvalue().splitlines()]
                self.assertEqual([e["event"] for e in events], ["video_stream_failed"])
                self.assertEqual(events[0]["request_id"], 8)
            finally:
                srv.shutdown()

    def test_expired_link_falls_back_without_touching_the_session(self):
        for status in (401, 410):
            with self.subTest(status=status), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                srv, output = self.make_server(root)
                seen = self.watch(srv, "video_stream_failed")
                transport = FakeTransport(lambda _request: (status, b""))
                asset = SimpleNamespace(versions={"medium": {"url": "https://cvws.icloud-content.com/medium"}},
                                        _service=SimpleNamespace(session=real_session(tmp, transport)))
                try:
                    srv._auth_ready.set()
                    with patch.object(srv, "_lookup_live_asset", return_value=("icloud", asset)):
                        srv._prepare_video_stream("clip", 7, 0)
                        self.assertTrue(seen["video_stream_failed"].wait(GUARD))  # the lookup runs while patched
                    url = json.loads(output.getvalue().splitlines()[0])["url"]
                    with self.assertRaises(HTTPError) as caught:
                        urlopen(Request(url, headers={"Range": "bytes=0-1"}), timeout=GUARD)
                    self.assertEqual(caught.exception.code, 502)
                    caught.exception.close()
                    self.assertTrue(srv._auth_ready.is_set())
                    self.assertEqual(len(transport.requests), 2)  # the link, then one lookup's link; no more
                    self.assertFalse(list((root / "cache").rglob(".chitra_*")))
                finally:
                    stream = srv._video_stream
                    srv.shutdown()
                    if stream:
                        stream.close()
                self.assertTrue(all(r.raw.closed for r in transport.responses))

    def test_cancelled_resolution_cannot_publish_a_stale_url(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            srv, output = self.make_server(root)
            try:
                with patch.object(srv, "_lookup_live_asset", side_effect=lambda *a, **k: srv._close_video()):
                    srv._prepare_video_stream("old-clip", 2, 0)
                self.assertEqual(output.getvalue(), "")
                self.assertIsNone(srv._video_stream)
            finally:
                srv.shutdown()


class StreamLinkRefreshTests(DownloadCase):
    """A refused link is looked up again once, but only before any answer was accepted."""

    def setUp(self):
        super().setUp()
        self.root = Path(self.tmp.name)
        self.srv, self.output = StreamProtocolTests.make_server(self, self.root)
        self.seen = StreamProtocolTests.watch(self.srv, "video_stream_failed", "asset_ready")
        self.requested = []  # (url, range)
        self.lookups = []  # force_refresh of each lookup
        self.refused_closed = []

    def tearDown(self):
        stream = self.srv._video_stream
        self.srv.shutdown()
        if stream:
            stream.close()
        super().tearDown()

    def asset(self, url, refuse=lambda byte_range: False, first=()):
        script = list(first)  # statuses answered to the first requests, before the usual behaviour

        def request_raw(_method, requested_url, **kwargs):
            byte_range = kwargs["headers"]["Range"]
            self.requested.append((requested_url, byte_range))
            if script:
                return SimpleNamespace(status_code=script.pop(0), headers={}, close=lambda: None)
            if refuse(byte_range):
                refused = SimpleNamespace(status_code=403 if byte_range != "bytes=0-" else 401, headers={},
                                          close=lambda: self.refused_closed.append(requested_url))
                return refused
            return self.cdn.open_range(byte_range)
        session = SimpleNamespace(request_raw=request_raw)
        return SimpleNamespace(versions={"medium": {"url": url}}, _service=SimpleNamespace(session=session))

    def prepare(self, cached, fresh):
        def lookup(_asset_id, force_refresh=False, **_kwargs):
            self.lookups.append(force_refresh)
            return ("icloud", fresh if force_refresh else cached)

        # Patched for the whole test: the lookup runs later, on the download thread.
        patcher = patch.object(self.srv, "_lookup_live_asset", side_effect=lookup)
        patcher.start()
        self.addCleanup(patcher.stop)
        self.srv._prepare_video_stream("clip", 7, 0)
        events = [json.loads(line) for line in self.output.getvalue().splitlines()]
        return next(e for e in events if e["event"] == "video_stream_ready")

    def test_a_refused_cached_link_is_looked_up_again_once(self):
        cached = self.asset("https://cvws.icloud-content.com/stale", refuse=lambda _r: True)
        fresh = self.asset("https://cvws.icloud-content.com/fresh")
        ready = self.prepare(cached, fresh)
        with urlopen(Request(ready["url"], headers={"Range": "bytes=0-99"}), timeout=GUARD) as response:
            self.assertEqual(response.read(), self.cdn.payload[:100])
        self.assertTrue(self.seen["asset_ready"].wait(GUARD))
        self.assertFalse(self.seen["video_stream_failed"].is_set())
        self.assertEqual(self.lookups, [False, True])
        self.assertEqual([u for u, _ in self.requested].count("https://cvws.icloud-content.com/stale"), 1)
        self.assertEqual(self.refused_closed, ["https://cvws.icloud-content.com/stale"])
        events = [json.loads(line) for line in self.output.getvalue().splitlines()]
        done = next(e for e in events if e["event"] == "asset_ready")
        self.assertEqual((self.root / "cache" / done["rel_path"]).read_bytes(), self.cdn.payload)

    def test_a_retryable_error_does_not_use_up_the_lookup(self):
        cached = self.asset("https://cvws.icloud-content.com/stale", refuse=lambda _r: True, first=(503,))
        fresh = self.asset("https://cvws.icloud-content.com/fresh")
        with patch.object(PlayableDownload, "RETRY_DELAYS", (0, 0)):
            ready = self.prepare(cached, fresh)
            with urlopen(Request(ready["url"], headers={"Range": "bytes=0-99"}), timeout=GUARD) as response:
                self.assertEqual(response.read(), self.cdn.payload[:100])
            self.assertTrue(self.seen["asset_ready"].wait(GUARD))
        self.assertFalse(self.seen["video_stream_failed"].is_set())
        self.assertEqual(self.lookups, [False, True])  # the 503 did not fix the link; the 401 after it was looked up

    def test_a_link_that_is_refused_again_fails_after_one_lookup(self):
        cached = self.asset("https://cvws.icloud-content.com/stale", refuse=lambda _r: True)
        fresh = self.asset("https://cvws.icloud-content.com/also-stale", refuse=lambda _r: True)
        self.prepare(cached, fresh)
        self.assertTrue(self.seen["video_stream_failed"].wait(GUARD))
        self.assertEqual(self.lookups, [False, True])
        self.assertEqual(len(self.requested), 2)

    def test_a_refusal_after_the_first_answer_is_not_looked_up_again(self):
        self.cdn.gate(512 * 1024)
        link = self.asset("https://cvws.icloud-content.com/medium", refuse=lambda r: r != "bytes=0-")
        fresh = self.asset("https://cvws.icloud-content.com/fresh")
        self.prepare(link, fresh)
        download = self.srv._video_stream._download
        download.wait_total()
        with self.assertRaises(StreamError):
            self.rd(download, 6 * MIB, 10)  # a block fetch: its link is now refused
        self.assertTrue(self.seen["video_stream_failed"].wait(GUARD))
        self.assertEqual(self.lookups, [False])
        self.assertFalse(self.seen["asset_ready"].is_set())



if __name__ == "__main__":
    unittest.main()
