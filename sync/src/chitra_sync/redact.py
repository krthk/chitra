"""Helpers for redacting secrets, tokens, emails, and signed CloudKit URLs from logs."""

from __future__ import annotations

import os
import re
import threading
from typing import Any, Iterable, TextIO

_EMAIL_RE = re.compile(r"([A-Za-z0-9._%+-])([A-Za-z0-9._%+-]*)(@[A-Za-z0-9.-]+\.[A-Za-z]{2,})")
# Hosts that serve photos and their files (the CDN, Shared Albums' streams): a path is signed or
# names a file, so only the host stays.
_ICLOUD_CDN_RE = re.compile(
    r"(https?://(?:[A-Za-z0-9.-]*icloud-content\.com|[A-Za-z0-9.-]*sharedstreams\.icloud\.com)(?:\.cn)?)/[^\s\"']+")
_URL_QUERY_RE = re.compile(r"(https?://[^\s?#]+)\?[^\s\"']+")
# A request's URL relative to its host, as urllib3 names it ("Max retries exceeded with url:
# /B/<signed>/photo.jpg?o=…"): its path can be signed or name a file, its query a token.
_RELATIVE_URL_RE = re.compile(r"(?i)(\burl:\s*)/[^\s\"']*")

_SECRET_KEY_NAMES = (
    r"(?:session[_-]?token|trust[_-]?token|access[_-]?token|pcs[_-]?token|"
    r"session[_-]?id|dsid|scnt|x[_-]apple[_-][a-z0-9_-]+|"
    r"set[_-]?cookie|cookie|authorization|password)"
)

_UNQUOTED_TOKEN_KEYS = (
    r"(?:session[_-]?token|trust[_-]?token|access[_-]?token|pcs[_-]?token|"
    r"session[_-]?id|dsid|scnt|x[_-]apple[_-][a-z0-9_-]+|password)"
)

# JSON / Python-dict quoted key with quoted string value (handles opposite quotes inside value):
# e.g. {"session_token": "SEC'RET"}, {'x_apple_auth': 'VAL"UE'}, {"Authorization": "Bearer eyJ..."}
_QUOTED_KV_DQ_RE = re.compile(
    rf'(?i)([\'"]{_SECRET_KEY_NAMES}[\'"]\s*[:=]\s*)"(?:\\.|[^"\\])*"'
)
_QUOTED_KV_SQ_RE = re.compile(
    rf"(?i)([\"']{_SECRET_KEY_NAMES}[\"']\s*[:=]\s*)'(?:\\.|[^'\\])*'"
)

# JSON / Python-dict quoted key with unquoted scalar value (e.g. {"dsid": 123456789})
_QUOTED_KEY_SCALAR_RE = re.compile(
    rf"(?i)([\"']{_SECRET_KEY_NAMES}[\"']\s*[:=]\s*)([^\"'\s,}}\]]+)"
)

# Full Cookie: / Set-Cookie: HTTP header lines to end-of-line
_COOKIE_LINE_RE = re.compile(
    r"(?im)(\b(?:set-cookie|cookie)\s*[:=]\s*)([^\r\n]+)"
)

# Authorization header with optional scheme (Bearer, Basic, Digest, Token, etc.)
_AUTH_HEADER_RE = re.compile(
    r"(?i)(\bauthorization\s*[:=]\s*[\"']?(?:(?:bearer|basic|digest|token|hsa|icloud)\s+)?)([^\"'\s,;&}\]]+)"
)

# Unquoted key with quoted value (may contain spaces or opposite quote characters)
_UNQUOTED_KEY_DQ_VAL_RE = re.compile(
    rf'(?i)(\b{_UNQUOTED_TOKEN_KEYS}\s*[:=]\s*)"(?:\\.|[^"\\])*"'
)
_UNQUOTED_KEY_SQ_VAL_RE = re.compile(
    rf"(?i)(\b{_UNQUOTED_TOKEN_KEYS}\s*[:=]\s*)'(?:\\.|[^'\\])*'"
)

# Unquoted key with unquoted token value (includes x_apple_*, dsid, session_id, access_token, pcs_token)
_TOKEN_RE = re.compile(
    rf"(?i)(\b{_UNQUOTED_TOKEN_KEYS}\s*[:=]\s*[\"']?)([^\"'\s,;&}}\]]+)"
)


def redact_email(email: str) -> str:
    """Keep the first character and domain so logs stay identifiable without leaking the full address."""
    if not email or "@" not in email:
        return email
    local, domain = email.split("@", 1)
    if len(local) <= 1:
        return f"*@{domain}"
    return f"{local[0]}***@{domain}"


def redact_path(path: str) -> str:
    """Replace the current user's home directory prefix with ``~``."""
    if not path:
        return path
    home = os.path.expanduser("~")
    if home and home != "~":
        if path == home:
            return "~"
        prefix = home.rstrip(os.sep) + os.sep
        if path.startswith(prefix):
            return "~/" + path[len(prefix):]
    return path


def redact_text(text: str) -> str:
    """Scrub CloudKit CDN signed paths, URL query strings, relative request URLs, token headers,
    JSON secrets, and emails."""
    out = _ICLOUD_CDN_RE.sub(r"\1/<redacted>", text)
    out = _URL_QUERY_RE.sub(r"\1?<redacted>", out)
    out = _RELATIVE_URL_RE.sub(r"\1/<redacted>", out)
    out = _QUOTED_KV_DQ_RE.sub(r'\1"<redacted>"', out)
    out = _QUOTED_KV_SQ_RE.sub(r"\1'<redacted>'", out)
    out = _QUOTED_KEY_SCALAR_RE.sub(r"\1<redacted>", out)
    out = _COOKIE_LINE_RE.sub(r"\1<redacted>", out)
    out = _AUTH_HEADER_RE.sub(r"\1<redacted>", out)
    out = _UNQUOTED_KEY_DQ_VAL_RE.sub(r'\1"<redacted>"', out)
    out = _UNQUOTED_KEY_SQ_VAL_RE.sub(r"\1'<redacted>'", out)
    out = _TOKEN_RE.sub(r"\1<redacted>", out)
    out = _EMAIL_RE.sub(lambda m: f"{m.group(1)}***{m.group(3)}", out)
    return out


class RedactingTextIO:
    """Line-buffered TextIO wrapper that runs redact_text() on all output."""

    def __init__(self, wrapped: TextIO) -> None:
        self._wrapped = wrapped
        self._lock = threading.Lock()
        self._buf = ""

    def write(self, s: str) -> int:
        if not s:
            return 0
        with self._lock:
            self._buf += s
            if "\n" in self._buf:
                lines = self._buf.splitlines(keepends=True)
                if lines and not lines[-1].endswith("\n"):
                    self._buf = lines.pop()
                else:
                    self._buf = ""
                for line in lines:
                    self._wrapped.write(redact_text(line))
                self._wrapped.flush()
        return len(s)

    def writelines(self, lines: Iterable[str]) -> None:
        for line in lines:
            self.write(line)

    def flush(self) -> None:
        with self._lock:
            if self._buf:
                self._wrapped.write(redact_text(self._buf))
                self._buf = ""
            self._wrapped.flush()

    def writable(self) -> bool:
        return True

    def isatty(self) -> bool:
        fn = getattr(self._wrapped, "isatty", None)
        return bool(fn()) if callable(fn) else False

    def __getattr__(self, name: str) -> Any:
        return getattr(self._wrapped, name)
