"""Ephemeral loopback range transport. No Apple URLs, cache files or decoded media in Qt."""
from __future__ import annotations

from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import hmac
import re
import secrets
import socket
import threading
from typing import Any, Callable


_NETWORK_SLOTS = threading.BoundedSemaphore(4)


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
        # Retiring a listener must not reset the budget while its upstream
        # connection is still waiting for headers or unwinding cancellation.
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


class VideoStream:
    def __init__(self, open_range: Callable[[str], Any], failed: Callable[[str], None]):
        self._stop = threading.Event()
        self._lock = threading.Lock()
        self._responses: list[Any] = []
        self._clients: set[Any] = set()
        self._failed = False
        self._size: int | None = None
        token = "/" + secrets.token_urlsafe(32)
        owner = self

        class Handler(BaseHTTPRequestHandler):
            timeout = 10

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
                requested = self.headers.get("Range", "bytes=0-")
                match = re.fullmatch(r"bytes=(\d*)-(\d*)", requested)
                if not match or not any(match.groups()):
                    self.send_error(416)
                    return
                left, right = match.groups()
                if (left and right and int(left) > int(right)) or (not left and int(right) == 0):
                    self.send_error(416)
                    return
                response = None
                headers_sent = False
                try:
                    response = open_range("bytes=0-0" if head else requested)
                    with owner._lock:
                        if owner._stop.is_set():
                            return
                        owner._responses.append(response)
                    if response.status_code == 416:
                        self.send_response(416)
                        unsatisfied = response.headers.get("Content-Range", "")
                        if re.fullmatch(r"bytes \*/\d+", unsatisfied):
                            self.send_header("Content-Range", unsatisfied)
                        self.end_headers()
                        return
                    content_range = response.headers.get("Content-Range", "")
                    parts = re.fullmatch(r"bytes (\d+)-(\d+)/(\d+)", content_range)
                    if response.status_code != 206 or not parts:
                        raise ValueError("Video server does not support byte-range playback")
                    start, end, total = map(int, parts.groups())
                    expected_start = 0 if head else (int(left) if left else max(0, total - int(right)))
                    expected_end = 0 if head else (min(total - 1, int(right)) if left and right else total - 1)
                    length = end - start + 1
                    if (total <= 0 or start != expected_start or end != expected_end
                            or not 0 <= start <= end < total
                            or int(response.headers.get("Content-Length", "-1")) != length):
                        raise ValueError("Invalid video byte-range response")
                    with owner._lock:
                        if owner._size is not None and owner._size != total:
                            raise ValueError("Video resource changed during playback")
                        owner._size = total
                    ranged = "Range" in self.headers and not head
                    self.send_response(206 if ranged else 200)
                    raw_ct = (response.headers.get("Content-Type", "") or "").split(";", 1)[0].strip().lower()
                    content_type = raw_ct if raw_ct.startswith("video/") else "video/mp4"
                    self.send_header("Content-Type", content_type)
                    self.send_header("X-Content-Type-Options", "nosniff")
                    self.send_header("Accept-Ranges", "bytes")
                    self.send_header("Content-Length", str(total if head else length))
                    if ranged and not head:
                        self.send_header("Content-Range", content_range)
                    self.send_header("Cache-Control", "no-store")
                    self.end_headers()
                    headers_sent = True
                    if not head:
                        remaining = length
                        for chunk in response.iter_content(256 * 1024):
                            if owner._stop.is_set():
                                return
                            if len(chunk) > remaining:
                                raise ValueError("Video range exceeded declared length")
                            if chunk:
                                self.wfile.write(chunk)
                                remaining -= len(chunk)
                        if remaining:
                            raise ValueError("Video range was interrupted")
                except (BrokenPipeError, ConnectionResetError):
                    pass  # Normal on seeking or closing the player.
                except Exception:
                    if not owner._stop.is_set():
                        with owner._lock:
                            notify = not owner._failed
                            owner._failed = True
                        if notify:
                            failed("Streaming unavailable; downloading video instead")
                        if not headers_sent:
                            self.send_error(502)
                finally:
                    if response is not None:
                        with owner._lock:
                            if response in owner._responses:
                                owner._responses.remove(response)
                        response.close()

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
            responses = list(self._responses)
            clients = list(self._clients)
        for client in clients:
            try:
                client.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
        for response in responses:
            _abort_response(response)
        self._thread.join(timeout=1)
