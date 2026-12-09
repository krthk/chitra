"""Helpers for redacting secrets, tokens, emails, and signed CloudKit URLs from logs."""

from __future__ import annotations

import re

_EMAIL_RE = re.compile(r"([A-Za-z0-9._%+-])([A-Za-z0-9._%+-]*)(@[A-Za-z0-9.-]+\.[A-Za-z]{2,})")
_ICLOUD_CDN_RE = re.compile(r"(https?://[A-Za-z0-9.-]*icloud-content\.com)/[^\s\"']+")
_URL_QUERY_RE = re.compile(r"(https?://[^\s?#]+)\?[^\s\"']+")
_TOKEN_RE = re.compile(
    r"(?i)(session[_-]?token|trust[_-]?token|scnt|x-apple-[a-z0-9-]+|cookie|authorization|password)"
    r"(\s*[:=]\s*[\"']?)([^\"'\s,;]+)"
)


def redact_email(email: str) -> str:
    """Keep the first character and domain so logs stay identifiable without leaking the full address."""
    if not email or "@" not in email:
        return email
    local, domain = email.split("@", 1)
    if len(local) <= 1:
        return f"*@{domain}"
    return f"{local[0]}***@{domain}"


def redact_text(text: str) -> str:
    """Scrub CloudKit CDN signed paths, URL query strings, token headers, and emails."""
    out = _ICLOUD_CDN_RE.sub(r"\1/<redacted>", text)
    out = _URL_QUERY_RE.sub(r"\1?<redacted>", out)
    out = _TOKEN_RE.sub(r"\1\2<redacted>", out)
    out = _EMAIL_RE.sub(lambda m: f"{m.group(1)}***{m.group(3)}", out)
    return out
