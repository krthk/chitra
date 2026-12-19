"""Apple's sign-in servers for the real ``PyiCloudService``: only the transport is fake.

Hand-written service doubles hid session bugs (files rewritten after sign-out, swallowed
connection errors), so account tests run pyicloud itself against this. The photo library
behind a signed-in account is a ``FakeZone``.
"""

from __future__ import annotations

import base64
import json
import threading
from typing import Any
from urllib.parse import urlsplit

import requests
from fake_cloudkit import FakeLibrary, FakePhotos, FakeZone
from pyicloud import PyiCloudService


class _Service(PyiCloudService):
    zone: FakeZone

    @property
    def photos(self) -> FakePhotos:  # type: ignore[override]
        return FakePhotos({"root": FakeLibrary(self.zone)})


class FakeApple:
    """Pass ``service`` as a ``service_factory``. Accounts map an Apple ID to (dsid, zone)."""

    def __init__(self, accounts: dict[str, tuple[str, FakeZone]]) -> None:
        self.accounts = accounts
        self.needs_2fa = False
        self.rejects_session = False  # cached sessions are refused until the next password sign-in
        self.wrong_password = False
        self.down = False  # no network
        self.paths: list[str] = []
        self.services: list[_Service] = []
        self.held = threading.Event()  # set once a request is being held
        self.release = threading.Event()
        self.hold_path = ""  # requests to a path containing this wait for ``release``
        self._tokens = 0

    def service(self, apple_id: str, *, authenticate: bool = True, **kwargs: Any) -> PyiCloudService:
        # Never let the constructor sign in: the real transport is still mounted then.
        api = _Service(apple_id, authenticate=False, **kwargs)
        api.zone = self.accounts[apple_id][1]
        api.session.mount("https://", _Transport(self, api))
        self.services.append(api)
        if authenticate:
            api.authenticate()
        return api

    def answer(self, api: _Service, request: requests.PreparedRequest) -> requests.Response:
        path = urlsplit(str(request.url)).path
        self.paths.append(path)
        if self.hold_path and self.hold_path in path:
            self.held.set()
            if not self.release.wait(timeout=30):
                raise AssertionError("held request was never released")
        if self.down:
            raise requests.ConnectionError("network is down")
        body: dict[str, Any] = {}
        status = 200
        headers = {"Content-Type": "application/json"}
        if path.endswith("/signin/init"):
            number = base64.b64encode(b"\x05" * 256).decode()
            body = {"salt": base64.b64encode(b"salt").decode(), "b": number, "c": "c", "iteration": 1, "protocol": "s2k"}
        elif path.endswith("/signin/complete"):
            if self.wrong_password:
                status = 401
            else:
                self._tokens += 1
                self.rejects_session = False
                headers["X-Apple-Session-Token"] = f"SECRET-TOKEN-{self._tokens}"
        elif path.endswith("/2sv/trust"):
            self.needs_2fa = False
        elif path.endswith("/accountLogin") or path.endswith("/validate"):
            if self.rejects_session:
                status = 421
            else:
                api.session.cookies.set("X-APPLE-WEBAUTH-TOKEN", "SECRET-COOKIE", domain=".icloud.com", path="/")
                body = {
                    "dsInfo": {"dsid": self.accounts[api.account_name][0], "hsaVersion": 2},
                    "hsaTrustedBrowser": not self.needs_2fa,
                }
        response = requests.Response()
        response.status_code = status
        response.headers.update(headers)
        response._content = json.dumps(body).encode()
        response.request = request
        response.url = str(request.url)
        return response


class _Transport(requests.adapters.BaseAdapter):
    def __init__(self, apple: FakeApple, api: _Service) -> None:
        super().__init__()
        self._apple, self._api = apple, api

    def send(self, request: requests.PreparedRequest, **kwargs: Any) -> requests.Response:
        del kwargs
        return self._apple.answer(self._api, request)

    def close(self) -> None:
        pass
