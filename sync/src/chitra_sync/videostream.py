"""Play a video while it downloads.

``PlayableDownload`` fetches a video into the cache and keeps every byte it gets;
``VideoStream`` serves a player from that growing file over loopback HTTP. No Apple
URLs, cache files or decoded media reach Qt.
"""
from __future__ import annotations

from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import hmac
import os
import re
import secrets
import select
import socket
import tempfile
import threading
import time
from typing import Any, Callable

from .db import PARTIAL_PREFIX


REQUEST_TIMEOUT = 10  # seconds a client may take to send its request; never applies to the body
# What a handler has passed to its socket must track what the player has really read, to
# within the socket buffers and well under PlayableDownload.BLOCK_BYTES. A handler that
# pushed a whole block into the kernel would make every one-packet visit to a far-away
# track look like playback consuming that block.
SEND_BUFFER_BYTES = 64 * 1024
SERVE_CHUNK_BYTES = 64 * 1024


_SLOT_COUNT = 16  # handlers hold no upstream connection: cheap
_NETWORK_SLOTS = threading.BoundedSemaphore(_SLOT_COUNT)


def _abort_response(response: Any) -> None:
    # requests/urllib3 can hold its read lock in iter_content. Interrupt the
    # socket before close(), otherwise navigation can wait for the read timeout.
    raw = getattr(response, "raw", None)
    connection = getattr(raw, "_connection", None)
    sock = getattr(connection, "sock", None)
    if sock is None:
        fp = getattr(getattr(raw, "_fp", None), "fp", None)
        sock = getattr(getattr(fp, "raw", None), "_sock", None)
    if sock is not None:
        try:
            sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
    response.close()


class _BoundedServer(ThreadingHTTPServer):
    daemon_threads = True
    block_on_close = False

    def __init__(self, handler):
        # One budget for every stream: a retiring listener's handlers still count
        # until they unwind.
        self.slots = _NETWORK_SLOTS
        super().__init__(("127.0.0.1", 0), handler)

    def process_request(self, request, client_address):
        if not self.slots.acquire(blocking=False):
            self.shutdown_request(request)
            return
        try:
            super().process_request(request, client_address)
        except Exception:
            self.slots.release()
            raise

    def process_request_thread(self, request, client_address):
        try:
            super().process_request_thread(request, client_address)
        finally:
            self.slots.release()


class StreamError(Exception):
    """The download failed or was closed, so the bytes will never arrive."""


class _Fatal(Exception):
    """Fails the whole download at once (expired link, bad answer, changed file)."""


class _Retry(Exception):
    """A failure worth another attempt (network error, unexpected status)."""


class _Req:
    """One upstream request: next byte to write, exclusive end (None until known)."""

    __slots__ = ("pos", "end", "open", "main", "response")

    def __init__(self, pos: int, end: int | None, *, open_ended: bool, main: bool):
        self.pos = pos
        self.end = end
        self.open = open_ended  # asked as "bytes=N-"
        self.main = main
        self.response: Any = None


class PlayableDownload:
    """Downloads one video into ``target`` while readers consume it at any offset.

    A main thread downloads sequentially. A reader that needs a byte far from it gets a
    short block fetch. Only a region that uses up a whole fetched block within seconds
    ("hot": that is where playback is) gets the main download moved behind it, so a
    player visiting far-away tracks one packet at a time never drags it around. Every
    byte fetched is kept, so seeking back or replaying is free.
    It only ever uses the ``open_range`` it was given: never splice in a new URL.
    """

    BLOCK_BYTES = 1024 * 1024
    MAX_BLOCK_FETCHES = 2
    NEAR_BYTES = 2 * 1024 * 1024
    CHUNK_BYTES = 64 * 1024
    ABANDON_CHECK_SEC = 0.25  # how soon a starved reader notices its player hung up
    HOT_SEC = 5.0  # a block used up within this long marks the region playback is in
    MAX_ATTEMPTS = 3
    RETRY_DELAYS = (0.5, 1.5)

    def __init__(self, open_range: Callable[[str], Any], target: Path,
                 on_complete: Callable[[int], None], on_failed: Callable[[str], None]):
        self._open_range = open_range
        self.target = Path(target)
        self._on_complete = on_complete
        self._on_failed = on_failed
        self.target.parent.mkdir(parents=True, exist_ok=True)
        self._fd, self._tmp = tempfile.mkstemp(prefix=PARTIAL_PREFIX, dir=str(self.target.parent))
        self._cond = threading.Condition()
        self.retired = threading.Event()  # set once close() has finished cleaning up
        # Everything below is guarded by _cond.
        self.total: int | None = None
        self.content_type = "video/mp4"
        self._present: list[tuple[int, int]] = []  # sorted, disjoint, non-touching [a, b)
        self._closed = self._failed = self._complete = self._finishing = False
        self._main: _Req | None = None
        self._redirect: int | None = None
        self._blocks: list[_Req] = []
        self._hot: dict[int, float] = {}  # end of a block fetched in full -> when it completed
        self._threads: list[threading.Thread] = []
        self._start(self._run_main, "chitra-video-main")

    # -- public ---------------------------------------------------------------

    def wait_total(self, abandoned: Callable[[], bool] | None = None) -> int:
        """The video's size, once the first answer is in. ``abandoned`` as for ``read``."""
        with self._cond:
            while self.total is None and not (self._failed or self._closed):
                if abandoned is not None and abandoned():
                    raise StreamError("reader gone")
                self._cond.wait(self.ABANDON_CHECK_SEC if abandoned is not None else None)
            if self.total is None:
                raise StreamError("download failed" if self._failed else "download closed")
            return self.total

    def nudge(self) -> None:
        """Wake every waiting reader so it re-checks whether its client is still there."""
        with self._cond:
            self._cond.notify_all()

    def read(self, offset: int, limit: int, *, abandoned: Callable[[], bool]) -> bytes:
        """Up to ``limit`` bytes at ``offset``, waiting until the first one is on disk.

        ``abandoned`` says whether whoever wants the bytes has gone away: a player drops
        its connection on every seek, and a reader left waiting for it must not steer the
        download.
        """
        while True:
            interrupt = None
            with self._cond:
                if self._failed:
                    raise StreamError("download failed")
                if self._closed:
                    raise StreamError("download closed")
                end = self._present_end(offset)
                if end is not None:
                    try:
                        return os.pread(self._fd, min(limit, end - offset), offset)
                    except OSError as exc:
                        raise StreamError("download unreadable") from exc
                if self.total is not None and offset >= self.total:
                    return b""
                if abandoned():
                    raise StreamError("reader gone")
                interrupt = self._schedule(offset)
                if interrupt is None:
                    self._cond.wait(self.ABANDON_CHECK_SEC)
            if interrupt is not None:
                _abort_response(interrupt)

    def close(self) -> None:
        """Stop at once; a short-lived thread finishes the cleanup (see ``retired``)."""
        with self._cond:
            if self._closed:
                return
            self._closed = True
            responses = self._inflight()
            threads = list(self._threads)
            self._cond.notify_all()
        for response in responses:
            _abort_response(response)
        threading.Thread(target=self._retire, args=(threads,), daemon=True, name="chitra-video-retire").start()

    def _retire(self, workers: list[threading.Thread]) -> None:
        # A worker may still be waiting for response headers, which cannot be interrupted.
        # It writes nothing once closed (it checks under the lock), so the file goes only
        # after the last worker is gone.
        for worker in workers:
            worker.join()
        with self._cond:
            try:
                os.close(self._fd)
            except OSError:
                pass
            complete = self._complete
        if not complete:
            self._unlink_tmp()
        self.retired.set()

    # -- deciding how to get a missing byte (lock held) ------------------------

    def _main_covers(self, offset: int) -> bool:
        """Is the main download (or its pending redirect) fetching ``offset``, or about to?"""
        if self._redirect is not None:
            pos, end = self._redirect, None
        elif self._main is not None:
            pos, end = self._main.pos, self._main.end
        else:
            return True  # between requests: the next one notifies
        return pos <= offset < pos + self.NEAR_BYTES and (end is None or offset < end)

    def _redirect_main(self, offset: int) -> Any:
        self._redirect = offset
        response = self._main.response if self._main is not None else None
        self._cond.notify_all()
        return response

    def _schedule(self, offset: int) -> Any:
        """Make sure someone is fetching ``offset``. Returns a response to interrupt."""
        if self._main_covers(offset):
            return None  # ordinary buffering
        if any(b.pos <= offset < b.end for b in self._blocks):
            return None
        completed = self._hot.pop(offset, None)
        if completed is not None and time.monotonic() - completed < self.HOT_SEC:
            # The block before this point was used up within seconds: playback is here.
            return self._redirect_main(offset)
        if self.total is None or len(self._blocks) >= self.MAX_BLOCK_FETCHES:
            return None
        end = min(offset + self.BLOCK_BYTES, self.total)
        for start, _ in self._present:
            if start > offset:
                end = min(end, start)
                break
        req = _Req(offset, end, open_ended=False, main=False)
        self._blocks.append(req)
        self._start(lambda: self._run_block(req), "chitra-video-block")
        return None

    def _start(self, target: Callable[[], None], name: str) -> None:
        thread = threading.Thread(target=target, daemon=True, name=name)
        self._threads.append(thread)
        thread.start()

    # -- byte bookkeeping (lock held) ------------------------------------------

    def _present_end(self, offset: int) -> int | None:
        for start, end in self._present:
            if start <= offset < end:
                return end
        return None

    def _add(self, a: int, b: int) -> None:
        merged: list[tuple[int, int]] = []
        placed = False
        for start, end in self._present:
            if end < a:
                merged.append((start, end))
            elif start > b:
                if not placed:
                    merged.append((a, b))
                    placed = True
                merged.append((start, end))
            else:
                a, b = min(a, start), max(b, end)
        if not placed:
            merged.append((a, b))
        self._present = merged

    def _hole_from(self, pos: int) -> tuple[int, int | None] | None:
        """The first missing range at or after ``pos`` (end None: size unknown)."""
        if self.total is None:
            return (0, None)
        for start, end in self._present:
            if end <= pos:
                continue
            if start <= pos:
                pos = end
                continue
            return (pos, start)
        return (pos, self.total) if pos < self.total else None

    def _inflight(self) -> list[Any]:
        reqs = ([self._main] if self._main is not None else []) + self._blocks
        return [r.response for r in reqs if r.response is not None]

    def _halted(self, req: _Req) -> bool:
        return (self._closed or self._failed or self._finishing or self._complete
                or (req.main and self._redirect is not None))

    def _claim_finish(self) -> bool:
        if (self.total is not None and self._present == [(0, self.total)]
                and not (self._finishing or self._closed or self._failed)):
            self._finishing = True
            return True
        return False

    # -- fetching ----------------------------------------------------------------

    def _run_main(self) -> None:
        pos = 0
        try:
            while True:
                with self._cond:
                    if self._closed or self._failed or self._finishing:
                        return
                    start = pos if self._redirect is None else self._redirect
                    self._redirect = None
                    hole = self._hole_from(start) or self._hole_from(0)
                    if hole is None:
                        finish = self._claim_finish()
                        break
                    end = hole[1]
                    req = _Req(hole[0], end, open_ended=end is None or end == self.total, main=True)
                    self._main = req
                    self._cond.notify_all()
                finish = self._fetch(req)
                with self._cond:
                    self._main = None
                if finish:
                    break
                pos = req.pos
            if finish:
                self._finish()
        except _Fatal as exc:
            self._fail(str(exc))
        except Exception as exc:
            self._fail(f"internal error ({type(exc).__name__})")

    def _run_block(self, req: _Req) -> None:
        finish = False
        try:
            finish = self._fetch(req)
        except _Fatal as exc:
            self._fail(str(exc))
        except Exception as exc:
            self._fail(f"internal error ({type(exc).__name__})")
        with self._cond:
            self._blocks.remove(req)
            self._cond.notify_all()
        if finish:
            self._finish()

    def _fetch(self, req: _Req) -> bool:
        """Fetch ``req`` with retries. True when this thread completed the file."""
        failures = 0
        while True:
            before = req.pos
            try:
                return self._attempt(req)
            except _Fatal:
                raise
            except Exception as exc:
                with self._cond:
                    if self._halted(req):
                        return False  # interrupted on purpose
                failures = 1 if req.pos > before else failures + 1
                if failures >= self.MAX_ATTEMPTS:
                    detail = str(exc) if isinstance(exc, _Retry) else type(exc).__name__
                    raise _Fatal(f"upstream failed ({detail})") from exc
                with self._cond:
                    if self._cond.wait_for(lambda: self._halted(req), timeout=self.RETRY_DELAYS[failures - 1]):
                        return False

    def _attempt(self, req: _Req) -> bool:
        rng = f"bytes={req.pos}-" if req.open else f"bytes={req.pos}-{req.end - 1}"
        response = self._open_range(rng)
        with self._cond:
            stale = self._halted(req)
            if not stale:
                req.response = response
        if stale:
            _abort_response(response)
            return False
        try:
            answer_end, total, content_type = self._validate(response, req)
            with self._cond:
                if self.total is None:
                    self.total = total
                    self.content_type = content_type
                    self._cond.notify_all()
                elif self.total != total:
                    raise _Fatal("video changed during download")
                req.end = answer_end
            for chunk in response.iter_content(self.CHUNK_BYTES):
                if not chunk:
                    continue
                with self._cond:
                    if self._halted(req):
                        return False
                    if req.pos + len(chunk) > req.end:
                        raise _Fatal("video range exceeded its declared length")
                    try:
                        written = 0
                        while written < len(chunk):  # a write may be short (disk nearly full)
                            count = os.pwrite(self._fd, memoryview(chunk)[written:], req.pos + written)
                            if count <= 0:
                                raise OSError("no progress")
                            written += count
                    except OSError as exc:
                        raise _Fatal("could not write the video cache file") from exc
                    self._add(req.pos, req.pos + len(chunk))
                    req.pos += len(chunk)
                    if not req.main and req.pos == req.end:
                        now = time.monotonic()
                        self._hot = {e: t for e, t in self._hot.items() if now - t < self.HOT_SEC}
                        self._hot[req.end] = now
                    finish = self._claim_finish()
                    self._cond.notify_all()
                if finish:
                    return True
            with self._cond:
                if req.pos < req.end and not self._halted(req):
                    raise _Retry("interrupted body")
            return False
        finally:
            with self._cond:
                req.response = None
            try:
                response.close()
            except Exception:
                pass

    def _validate(self, response: Any, req: _Req) -> tuple[int, int, str]:
        """Check an upstream answer; returns (exclusive end it covers, total, content type)."""
        status = response.status_code
        if status in (401, 403, 410):
            raise _Fatal(f"upstream link refused (HTTP {status})")
        if status not in (200, 206):
            raise _Retry(f"HTTP {status}")
        headers = response.headers
        content_range = headers.get("Content-Range") or ""
        match = re.fullmatch(r"bytes (\d+)-(\d+)/(\d+)", content_range)
        if status == 206:
            if not match:
                raise _Fatal("invalid range answer")
            first, last, total = map(int, match.groups())
            wanted_last = total - 1 if req.open else req.end - 1
            if first != req.pos or last != wanted_last or last >= total:
                raise _Fatal("invalid range answer")
        else:
            # Apple answers "bytes=0-" with 200 and the whole file. Anything else that is
            # 200 means the server ignored the range.
            if req.pos != 0:
                raise _Fatal("upstream ignored the byte range")
            if match:
                first, last, total = map(int, match.groups())
                if first != 0 or last != total - 1:
                    raise _Fatal("invalid range answer")
            elif content_range:
                raise _Fatal("invalid range answer")
            else:
                try:
                    total = int(headers.get("Content-Length", ""))
                except ValueError:
                    raise _Fatal("upstream answered without a size") from None
                first, last = 0, total - 1
        length = headers.get("Content-Length")
        try:
            bad_length = length is not None and int(length) != last - first + 1
        except ValueError:
            bad_length = True
        if total <= 0 or bad_length:
            raise _Fatal("invalid range answer")
        content_type = (headers.get("Content-Type", "") or "").split(";", 1)[0].strip().lower()
        return last + 1, total, content_type if content_type.startswith("video/") else "video/mp4"

    # -- ending ------------------------------------------------------------------

    def _finish(self) -> None:
        try:
            os.fsync(self._fd)
            with self._cond:
                if self._closed:
                    return  # closed meanwhile: nothing is published
                os.replace(self._tmp, self.target)
        except OSError:
            with self._cond:
                closed = self._closed
            if not closed:
                self._fail("could not finish the video cache file")
            return
        with self._cond:
            self._complete = True
            total = self.total
            self._cond.notify_all()
        self._on_complete(total)

    def _fail(self, reason: str) -> None:
        with self._cond:
            if self._failed or self._closed or self._complete:
                return
            self._failed = True
            responses = self._inflight()
        for response in responses:
            _abort_response(response)
        self._unlink_tmp()
        try:
            self._on_failed(reason)
        finally:
            with self._cond:
                self._cond.notify_all()

    def _unlink_tmp(self) -> None:
        try:
            os.unlink(self._tmp)
        except OSError:
            pass


class VideoStream:
    """Loopback HTTP endpoint that serves one token-protected URL from a PlayableDownload."""

    def __init__(self, download: PlayableDownload):
        self._download = download
        self._stop = threading.Event()
        self._lock = threading.Lock()
        self._clients: set[Any] = set()
        token = "/" + secrets.token_urlsafe(32)
        owner = self

        class Handler(BaseHTTPRequestHandler):
            timeout = REQUEST_TIMEOUT

            def setup(self):
                super().setup()
                with owner._lock:
                    owner._clients.add(self.connection)

            def finish(self):
                try:
                    super().finish()
                finally:
                    with owner._lock:
                        owner._clients.discard(self.connection)

            def log_message(self, *_args):
                pass  # Never log the token, asset URL or request path.

            def do_HEAD(self):
                self._serve(head=True)

            def do_GET(self):
                self._serve(head=False)

            def _client_gone(self):
                # A player sends nothing after its request: readable means it hung up.
                try:
                    if not select.select([self.connection], [], [], 0)[0]:
                        return False
                    return self.connection.recv(1, socket.MSG_PEEK | socket.MSG_DONTWAIT) == b""
                except BlockingIOError:
                    return False
                except (OSError, ValueError):
                    return True

            def _serve(self, *, head):
                if owner._stop.is_set() or not hmac.compare_digest(self.path, token):
                    self.send_error(404)
                    return
                host = self.headers.get("Host")
                if host is not None and host.strip().lower() != f"127.0.0.1:{owner._server.server_port}":
                    self.send_error(403)
                    return
                if any(
                    self.headers.get(hdr) is not None
                    for hdr in ("Origin", "Sec-Fetch-Mode", "Sec-Fetch-Site", "Sec-Fetch-Dest")
                ):
                    self.send_error(403)
                    return
                requested = self.headers.get("Range")
                left = right = ""
                if requested is not None:
                    match = re.fullmatch(r"bytes=(\d*)-(\d*)", requested)
                    if not match or not any(match.groups()):
                        self.send_error(416)
                        return
                    left, right = match.groups()
                    if (left and right and int(left) > int(right)) or (not left and int(right) == 0):
                        self.send_error(416)
                        return
                headers_sent = False
                download.nudge()  # the player's previous connections have most likely hung up
                try:
                    self.connection.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, SEND_BUFFER_BYTES)
                    try:
                        total = download.wait_total(abandoned=self._client_gone)
                    except StreamError:
                        if not self._client_gone():  # nobody to tell when the player hung up
                            self.send_error(502)
                        return
                    if head or requested is None:
                        start, end, ranged = 0, total - 1, False
                    elif not left:
                        start, end, ranged = max(0, total - int(right)), total - 1, True
                    else:
                        start, end, ranged = int(left), min(total - 1, int(right or total)), True
                    if start >= total:
                        self.send_response(416)
                        self.send_header("Content-Range", f"bytes */{total}")
                        self.send_header("Content-Length", "0")
                        self.end_headers()
                        return
                    self.send_response(206 if ranged else 200)
                    self.send_header("Content-Type", download.content_type)
                    self.send_header("X-Content-Type-Options", "nosniff")
                    self.send_header("Accept-Ranges", "bytes")
                    self.send_header("Content-Length", str(total if head else end - start + 1))
                    if ranged:
                        self.send_header("Content-Range", f"bytes {start}-{end}/{total}")
                    self.send_header("Cache-Control", "no-store")
                    self.end_headers()
                    headers_sent = True
                    if head:
                        return
                    # A paused player stops reading and the write blocks: that is not a
                    # failure. close() shuts the socket down, which ends the write.
                    self.connection.settimeout(None)
                    position, remaining = start, end - start + 1
                    while remaining and not owner._stop.is_set():
                        chunk = download.read(position, min(SERVE_CHUNK_BYTES, remaining), abandoned=self._client_gone)
                        if not chunk:
                            break
                        self.wfile.write(chunk)
                        position += len(chunk)
                        remaining -= len(chunk)
                except (BrokenPipeError, ConnectionResetError, StreamError):
                    pass  # Normal on seeking or closing the player, or a failed download.
                except OSError:
                    pass  # Socket shut down by close().
                except Exception:
                    if not headers_sent and not owner._stop.is_set():
                        self.send_error(502)

        self._server = _BoundedServer(Handler)
        self.url = f"http://127.0.0.1:{self._server.server_port}{token}"
        self._thread = threading.Thread(target=lambda: self._server.serve_forever(poll_interval=0.05), daemon=True,
                                        name="chitra-video-stream")
        self._thread.start()

    def close(self):
        if self._stop.is_set():
            return
        self._stop.set()
        self._server.shutdown()
        self._server.server_close()
        with self._lock:
            clients = list(self._clients)
        for client in clients:
            try:
                client.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
        self._download.close()
        self._thread.join(timeout=1)
