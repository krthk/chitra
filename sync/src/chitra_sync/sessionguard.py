"""Cuts a pyicloud session off when the user signs out or signs in again."""
from __future__ import annotations

import os
import threading
from pathlib import Path
from typing import Any, Callable

import requests
from pyicloud.session import PyiCloudSession


class SessionGuard:
    """Decides whether one pyicloud session may still use the network and its files.

    pyicloud rewrites its token and cookie files after every response, so a request that
    finishes after sign-out would put them back. Wrap the session before its first request.
    """

    def __init__(self, api: Any) -> None:
        self._lock = threading.Lock()
        self._persist = True
        self._closed = False
        session = getattr(api, "session", None)
        if not isinstance(session, PyiCloudSession):
            return
        save, send = session._save_session_data, session.send

        def guarded_send(request: Any, **kwargs: Any) -> Any:
            if self._closed:
                raise requests.ConnectionError("Signed out")
            response = send(request, **kwargs)
            if self._closed:
                response.close()
                raise requests.ConnectionError("Signed out")
            return response

        self._session_ref = session
        session._save_session_data = lambda: self.persist(save)
        session.send = guarded_send

    def _lock_down_session_files(self) -> None:
        session = getattr(self, "_session_ref", None)
        if session is None:
            return
        service = getattr(session, "service", None)
        for attr in ("cookiejar_path", "session_path"):
            raw = getattr(service, attr, None)
            if not raw:
                continue
            path = Path(raw)
            try:
                if path.is_file() and not path.is_symlink():
                    os.chmod(path, 0o600)
            except OSError:
                pass

    def persist(self, save: Callable[[], Any]) -> Any:
        """Run ``save`` unless this session has lost the right to leave anything on disk."""
        with self._lock:
            if not self._persist:
                return None
            result = save()
            self._lock_down_session_files()
            return result

    def supersede(self) -> None:
        """Stop saving: a newer sign-in owns the files. Waits only for a save in progress."""
        with self._lock:
            self._persist = False

    def close(self) -> None:
        """Stop saving and fail every request, including the late result of a running one."""
        self._closed = True
        self.supersede()
