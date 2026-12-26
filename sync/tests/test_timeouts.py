"""Default request timeouts on pyicloud sessions (#700, #727).

Runs real PyiCloudService / PyiCloudSession and real urllib3 sockets against a local TCP host
that accepts connections and never sends a byte, so a missing timeout actually stalls instead of
being hidden by a mock transport.
"""

from __future__ import annotations

import io
import os
import select
import socket
import tempfile
import threading
import unittest
from pathlib import Path
from types import SimpleNamespace
from typing import Any
from unittest.mock import patch

import requests
from pyicloud import PyiCloudService
from pyicloud.services.photos.shared_streams import PhotoStreamLibrary

from chitra_sync import sessionguard
from chitra_sync.server import SyncServer
from chitra_sync.sessionguard import SessionGuard
from test_libraries import real_session
from test_shared_album_add import Hosts

SHORT_TIMEOUT = (0.2, 0.2)
# Generous upper bound for a 0.2 s socket timeout on a loaded CI runner (never flaky, still proves
# an unbounded request fails cleanly instead of hanging forever).
BOUND_SEC = 5.0


class StallingHost:
    """A real TCP listener on 127.0.0.1 that accepts connections and never writes a byte."""

    def __init__(self) -> None:
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._sock.bind(("127.0.0.1", 0))
        self._sock.listen(16)
        self.port: int = self._sock.getsockname()[1]
        self.accepted = threading.Event()
        self.connections = 0
        self._peers: list[socket.socket] = []
        self._closed = threading.Event()
        self._wake_r, self._wake_w = os.pipe()
        self._thread = threading.Thread(target=self._serve, daemon=True, name="test-stalling-host")
        self._thread.start()

    @property
    def base_url(self) -> str:
        return f"http://127.0.0.1:{self.port}"

    def _serve(self) -> None:
        while not self._closed.is_set():
            try:
                ready, _, _ = select.select([self._sock, self._wake_r], [], [])
            except (OSError, ValueError):
                return
            if self._closed.is_set() or self._wake_r in ready:
                return
            if self._sock in ready:
                try:
                    peer, _ = self._sock.accept()
                except OSError:
                    return
                self._peers.append(peer)
                self.connections += 1
                self.accepted.set()

    def close(self) -> None:
        if self._closed.is_set():
            return
        self._closed.set()
        try:
            os.write(self._wake_w, b"x")
        except OSError:
            pass
        self._thread.join(timeout=5.0)
        for fd in (self._wake_r, self._wake_w):
            try:
                os.close(fd)
            except OSError:
                pass
        try:
            self._sock.close()
        except OSError:
            pass
        for peer in self._peers:
            try:
                peer.close()
            except OSError:
                pass
        self._peers.clear()


class SessionTimeoutTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def _stalling_host(self) -> StallingHost:
        host = StallingHost()
        self.addCleanup(host.close)
        return host

    def test_stalling_host_close_joins_listener_and_frees_port(self) -> None:
        host = StallingHost()
        host.close()
        self.assertFalse(host._thread.is_alive())
        with self.assertRaises(OSError):
            with socket.create_connection(("127.0.0.1", host.port), timeout=1.0):
                pass

    def test_session_guard_supplies_default_timeout_and_preserves_explicit(self) -> None:
        seen: list[Any] = []

        class RecordingAdapter(requests.adapters.BaseAdapter):
            def send(self, request: requests.PreparedRequest, **kwargs: Any) -> requests.Response:
                seen.append(kwargs.get("timeout"))
                resp = requests.Response()
                resp.status_code = 200
                resp.headers["Content-Type"] = "application/json"
                resp._content = b"{}"
                resp.request = request
                resp.url = str(request.url)
                return resp

            def close(self) -> None:
                pass

        session = real_session(str(self.root / "cookies"), RecordingAdapter())
        SessionGuard(SimpleNamespace(session=session))

        session.post("https://example.invalid/default", json={})
        session.post("https://example.invalid/explicit", json={}, timeout=(10.0, 300.0))

        self.assertEqual(seen, [sessionguard.DEFAULT_TIMEOUT, (10.0, 300.0)])

    def test_stalled_auth_resume_times_out_offline_and_lets_detached_server_exit(self) -> None:
        host = self._stalling_host()
        session_dir = self.root / "session"
        session_dir.mkdir()
        settled = threading.Event()
        out, err = io.StringIO(), io.StringIO()

        def factory(apple_id: str, **kwargs: Any) -> PyiCloudService:
            api = PyiCloudService(apple_id, **kwargs)
            api.session.data["session_token"] = "saved-token"
            api.session.cookies.set("X-APPLE-WEBAUTH-TOKEN", "saved-cookie")
            api._setup_endpoint = host.base_url
            return api

        srv = SyncServer(
            db_path=self.root / "catalog.db",
            cache_dir=self.root / "cache",
            session_dir=session_dir,
            out_stream=out,
            err_stream=err,
            service_factory=factory,
            load_apple_id_fn=lambda: "person@example.com",
            app_here=False,
            on_settled=settled.set,
        )
        self.addCleanup(srv.shutdown)

        with patch.object(sessionguard, "DEFAULT_TIMEOUT", SHORT_TIMEOUT):
            srv._sync_for_guest(None, unless_within=300.0)
            self.assertTrue(host.accepted.wait(timeout=BOUND_SEC), "auth_resume never connected to stalling host")
            self.assertTrue(settled.wait(timeout=BOUND_SEC), "stalled auth_resume did not time out and settle")

        self.assertFalse(srv.works_alone())
        self.assertEqual((srv._auth_state or {}).get("state"), "offline")
        self.assertFalse((self.root / "sign-in-needed").exists())
        self.assertEqual((self.root / "sync-attempt").read_text(), "offline")

    def test_stalled_shared_albums_listing_and_read_end_sync_cleanly(self) -> None:
        for mode in ("listing", "members"):
            with self.subTest(mode=mode):
                host = self._stalling_host()
                work_dir = self.root / f"sync-{mode}"
                work_dir.mkdir()
                hosts = Hosts(str(work_dir / "cookies"))
                out, err = io.StringIO(), io.StringIO()
                srv = SyncServer(
                    db_path=work_dir / "catalog.db",
                    cache_dir=work_dir / "cache",
                    session_dir=work_dir / "session",
                    out_stream=out,
                    err_stream=err,
                )
                self.addCleanup(srv.shutdown)
                srv.db.claim_library("", "synthetic")

                api = SimpleNamespace(session=hosts.photos.session, photos=hosts.photos)
                with patch.object(sessionguard, "DEFAULT_TIMEOUT", SHORT_TIMEOUT):
                    guard = srv._claim_session(api)
                    self.assertIsNotNone(guard)
                    srv._api, srv._api_guard = api, guard
                    srv._sync_session = srv._current_session()
                    srv._auth_ready.set()

                    if mode == "listing":
                        shared_lib = PhotoStreamLibrary(hosts.photos, f"{host.base_url}/webgetalbumslist")
                    else:
                        hosts.stream("STALL")
                        orig_list = hosts._webgetalbumslist

                        def list_pointing_to_stall(body: Any) -> Any:
                            data = orig_list(body)
                            for album in data["albums"]:
                                album["albumlocation"] = f"{host.base_url}/"
                            return data

                        hosts._webgetalbumslist = list_pointing_to_stall  # type: ignore[method-assign]
                        shared_lib = hosts.photos._shared_library

                    done = threading.Event()

                    def run_shared_sync() -> None:
                        try:
                            srv._sync_shared_albums(shared_lib)
                        finally:
                            done.set()

                    t = threading.Thread(target=run_shared_sync, daemon=True)
                    t.start()
                    self.assertTrue(host.accepted.wait(timeout=BOUND_SEC), f"{mode} never connected to stalling host")
                    self.assertTrue(done.wait(timeout=BOUND_SEC), f"stalled Shared Albums {mode} did not time out")

                self.assertTrue(srv._auth_ready.is_set())
                expected_log = "Shared Albums listing failed" if mode == "listing" else "Shared Album sync failed"
                self.assertIn(expected_log, err.getvalue())


if __name__ == "__main__":
    unittest.main()
