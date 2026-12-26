"""The sync server's part of the recording (diagnostics.record): what it does and how long that
takes, as JSON lines in the files the app writes. src/recorder.h is the contract for both.

Off (the default) nothing is set up: no thread, file or hook, and every call returns after one
check of ``on``. A client's ``hello`` with ``record`` turns it on, and it stays on until the
process ends. Then an event is a dict put on a bounded queue; one writer thread turns the queue
into lines when 256 wait, 5 s after the first of them, when a sync run ends, and at exit. It
sleeps otherwise, but for one check a minute while work waits (``watch``) to see whether it moves.
Only the writer touches the file while the server runs, so nothing a command waits for waits on
it; at exit and after an uncaught exception the write is bounded (STOP_SEC) and best effort.
Lines a write couldn't take are kept for the next (up to WRITE_KEEP_BYTES, the session line
first), and those given up are counted in a ``dropped`` line with reason "write".

Never recorded: passwords, tokens, cookies, session data or codes. Only what the hooks pass is
recorded, and every string of it goes through redact_text() whole, before it is cut to length.
"""

from __future__ import annotations

import atexit
import collections
import contextlib
import datetime
import fcntl
import json
import os
import re
import socket
import sys
import threading
import time
import traceback
from pathlib import Path
from typing import Any, Callable

from .redact import redact_text

FLUSH_EVENTS = 256  # this many waiting are written at once...
FLUSH_AFTER_SEC = 5.0  # ...and none waits longer than this
QUEUE_MAX = 20000  # events past this are dropped, and counted
STALL_SEC = 60.0  # work waiting this long without moving is a stall
TEXT_MAX = 4000  # characters of a string field
EXAMPLES = 3  # record names kept with each kind of skipped record
WRITE_KEEP_BYTES = 8 << 20  # lines kept while writes fail, as recorder.cpp keeps them
WRITE_WAIT_SEC = 2.0  # how long the writer waits for the day file's lock, then tries again later
STOP_SEC = 0.5  # how long exit, or an uncaught exception, waits to write what is left

on = False  # the one thing a hook looks at while off

_BOOT = time.CLOCK_BOOTTIME
_cond = threading.Condition()  # guards everything below but _io and the writer's own
_io = threading.RLock()  # one write to the file at a time; an exception hook may write on the writer's thread
_queue: collections.deque[tuple[str, int, dict[str, Any]]] = collections.deque()
_first_at = 0.0  # monotonic time of the oldest unwritten event
_dropped = 0
_flush_asked = False
_stopped = False
_dir: Path | None = None
_session = ""
_start_ns = 0
_writer: threading.Thread | None = None
_watches: list[_Watch] = []
_local = threading.local()  # the attempt the next request on this thread is
_prev_hooks: tuple[Any, Any] | None = None
_session_send: Callable[..., Any] | None = None
# Under _io: the session line until a write takes it, lines a failed write left (oldest first),
# and how many were given up.
_head = b""
_kept: collections.deque[bytes] = collections.deque()
_kept_bytes = 0
_given_up = 0
_retry_at: float | None = None  # when the writer tries again what a failed write left
# Called once recording has started, e.g. for the hub to record the clients already connected.
on_start: Callable[[], None] | None = None


class _Watch:
    """Work that may stall: ``pending()`` says whether some waits, ``progress()`` changes as it moves."""

    def __init__(self, what: str, pending: Callable[[], bool], progress: Callable[[], Any]) -> None:
        self.what, self.pending, self.progress = what, pending, progress
        self.value: Any = None
        self.since: float | None = None  # monotonic time it last moved, while work waits
        self.told = False


def clock() -> int:
    """CLOCK_BOOTTIME in ns while recording, the clock lines are stamped with; else 0."""
    return time.clock_gettime_ns(_BOOT) if on else 0


def directory() -> Path:
    """$CHITRA_RECORD_DIR, else $XDG_STATE_HOME/chitra/recording (~/.local/state/chitra/recording),
    as the app's rec::defaultDirectory()."""
    if os.environ.get("CHITRA_RECORD_DIR"):
        return Path(os.environ["CHITRA_RECORD_DIR"])
    state = os.environ.get("XDG_STATE_HOME", "")
    if not os.path.isabs(state):
        state = str(Path.home() / ".local/state")
    return Path(state) / "chitra/recording"


def installed() -> bool:
    """Whether this runs from an installed Chitra, not a checkout, as recorder.cpp decides for the app."""
    here = str(Path(__file__).resolve())
    return here.startswith(str(Path.home() / ".local/lib/chitra") + os.sep) or here.startswith("/usr/")


def start() -> bool:
    """Start recording, unless it runs. The writer writes the session line and a server start line
    at once, so a session that ends soon after still has them; nothing here waits for the file.
    False when the directory can't be made."""
    global on, _dir, _session, _start_ns, _writer, _prev_hooks, _session_send, _head, _flush_asked
    with _cond:
        if on or _stopped:
            return False
        folder = directory()
        try:
            folder.mkdir(parents=True, exist_ok=True)
        except OSError:
            return False
        _dir = folder
        _session = os.urandom(4).hex()
        _start_ns = time.clock_gettime_ns(_BOOT)
        info: dict[str, Any] = {
            "ev": "session", "s": _session, "t": 0, "proc": "sync",
            "wall": datetime.datetime.now().astimezone().isoformat(timespec="milliseconds"),
            "pid": os.getpid(), "host": socket.gethostname(), "version": _version(), "installed": installed(),
            "python": sys.version.split()[0],
        }
        if commit := os.environ.get("CHITRA_COMMIT", "").strip():
            info["commit"] = commit[:40]
        started = _process_start_ms()
        if started is not None:
            info["process_start_ms"] = started
        _head = json.dumps(info, separators=(",", ":"), ensure_ascii=False).encode() + b"\n"
        on = True
        _prev_hooks = (sys.excepthook, threading.excepthook)
        sys.excepthook = _on_exception
        threading.excepthook = _on_thread_exception
        _session_send = _hook_requests()
        _writer = threading.Thread(target=_write_loop, daemon=True, name="chitra-recording")
        _writer.start()
    atexit.register(stop)
    _put("server", clock() if started is None else _start_ns + int(started * 1e6), {"what": "start"})
    with _cond:
        _flush_asked = True
        _cond.notify_all()
    if on_start is not None:
        on_start()
    return True


def stop() -> None:
    """Write what waits and a quit line, waiting at most STOP_SEC: the process is on its way out.
    Recording ends with the process: nothing is set up again."""
    global _stopped
    with _cond:
        if not on or _stopped:
            return
        _put_locked("quit", time.clock_gettime_ns(_BOOT), {})
        _stopped = True
        _cond.notify_all()
    flush_now(STOP_SEC)


def event(ev: str, **fields: Any) -> None:
    """Record ``ev`` now. None values are left out."""
    if not on:
        return
    _put(ev, time.clock_gettime_ns(_BOOT), fields)


def timed(ev: str, began: int, **fields: Any) -> None:
    """Record ``ev`` as begun at ``began`` (a clock() value), with ms to now."""
    if not on or not began:
        return
    now = time.clock_gettime_ns(_BOOT)
    _put(ev, began, {**fields, "ms": round((now - began) / 1e6, 3)})


def flush() -> None:
    """Have the writer write what waits, e.g. at the end of a sync run."""
    global _flush_asked
    if not on:
        return
    with _cond:
        _flush_asked = True
        _cond.notify_all()


def watch(what: str, pending: Callable[[], bool], progress: Callable[[], Any]) -> None:
    """Record a ``stall`` when work of ``what`` waits for STALL_SEC without ``progress()`` changing.
    Checked by the writer, and only while ``pending()``. Replaces an earlier watch of ``what``."""
    global _flush_asked
    if not on:
        return
    with _cond:
        _watches[:] = [w for w in _watches if w.what != what] + [_Watch(what, pending, progress)]
        _flush_asked = True  # the writer looks at it now
        _cond.notify_all()


@contextlib.contextmanager
def attempt(n: int, backoff_ms: float) -> Any:
    """The requests this thread sends inside are try ``n``, sent after waiting ``backoff_ms``.
    Around the request sent again only: a lookup in between is no retry."""
    if not on or n <= 1:
        yield
        return
    _local.attempt = (n, round(backoff_ms, 1))
    try:
        yield
    finally:
        _local.attempt = None


def download_attempt(attempt: int) -> None:
    """The download on this thread makes its try ``attempt``: 2 asks iCloud for a fresh link."""
    if not on:
        return
    _local.download = attempt


def take_download_attempt() -> int:
    """The last try of the download on this thread, from download_attempt(); 1 if none said."""
    attempt = getattr(_local, "download", 1)
    _local.download = 1
    return attempt


Skips = dict[tuple[str, str], list[Any]]  # one run's: (type, reason) -> [count, examples, first text]


def skipped(skips: Skips, record_type: str, reason: str, name: str = "", text: str = "") -> None:
    """A record of ``record_type`` left out for ``reason``: counted in its run's ``skips``, and
    written as one ``skipped`` line per type and reason when the run ends (``end_run``). Each run
    has its own: a retired server's sync may still run beside its successor's."""
    if not on:
        return
    with _cond:
        entry = skips.setdefault((record_type or "?", reason), [0, [], text])
        entry[0] += 1
        if name and len(entry[1]) < EXAMPLES:
            entry[1].append(name)


def end_run(skips: Skips, **fields: Any) -> int:
    """The skipped records of the run that ends, as lines; returns how many were skipped."""
    if not on:
        return 0
    with _cond:
        taken = dict(skips)
        skips.clear()
    now = time.clock_gettime_ns(_BOOT)
    total = 0
    for (record_type, reason), (count, examples, text) in taken.items():
        total += count
        _put("skipped", now, {"type": record_type, "reason": reason, "n": count, "examples": examples,
                              "text": text or None, **fields})
    return total


def exception(exc: BaseException, where: str = "") -> None:
    """An exception nobody handled: its traceback, written out at once (waiting at most STOP_SEC).
    A long one keeps its end, where the innermost frame and the message are."""
    if not on:
        return
    text = redact_text("".join(traceback.format_exception(type(exc), exc, exc.__traceback__)))[-TEXT_MAX:]
    _put("exception", time.clock_gettime_ns(_BOOT),
         {"type": type(exc).__name__, "where": where or None, "text": text})
    flush_now(STOP_SEC)


# --- Internals ------------------------------------------------------------------------------


def _version() -> str:
    from . import __version__
    return __version__


def _process_start_ms() -> float | None:
    """When this process started, in ms before t = 0 (negative), from /proc/self/stat."""
    try:
        with open("/proc/self/stat", "rb") as f:
            stat = f.read()
        ticks = int(stat[stat.rindex(b")") + 2:].split()[19])
        return round(ticks * 1000.0 / os.sysconf("SC_CLK_TCK") - _start_ns / 1e6)
    except (OSError, ValueError, IndexError):
        return None


def _put(ev: str, t: int, fields: dict[str, Any]) -> None:
    with _cond:
        _put_locked(ev, t, fields)


def _put_locked(ev: str, t: int, fields: dict[str, Any]) -> None:
    global _dropped, _first_at
    if _stopped:
        return
    if len(_queue) >= QUEUE_MAX:
        _dropped += 1
        return
    if not _queue:
        _first_at = time.monotonic()
    _queue.append((ev, t, fields))
    if len(_queue) in (1, FLUSH_EVENTS):  # the writer sets its timer, or writes
        _cond.notify_all()


def _clean(value: Any) -> Any:
    if isinstance(value, str):
        return redact_text(value)[:TEXT_MAX]  # whole: a cut through a secret would hide it from the redactor
    if isinstance(value, (list, tuple)):
        return [_clean(v) for v in value]
    return value


def _line(ev: str, t: int, fields: dict[str, Any]) -> bytes:
    out = {k: _clean(v) for k, v in fields.items() if v is not None}
    out.update(ev=ev, s=_session, t=round((t - _start_ns) / 1e6, 3))  # a field can't take their place
    return json.dumps(out, separators=(",", ":"), ensure_ascii=False, default=str).encode() + b"\n"


def flush_now(timeout: float = WRITE_WAIT_SEC) -> bool:
    """Write what waits, on this thread, waiting at most ``timeout`` for another write or the
    file's lock. What isn't written is kept for the next write (see WRITE_KEEP_BYTES)."""
    global _dropped, _head, _kept_bytes, _given_up, _retry_at
    if _dir is None:
        return True
    deadline = time.monotonic() + timeout
    if not _io.acquire(timeout=timeout):
        return False
    try:
        with _cond:
            batch = list(_queue)
            _queue.clear()
            dropped, _dropped = _dropped, 0
        now = time.clock_gettime_ns(_BOOT)
        if dropped:
            batch.append(("dropped", now, {"n": dropped}))
        for e in batch:
            line = _line(*e)
            _kept.append(line)
            _kept_bytes += len(line)
        if not _head and not _kept and not _given_up:
            return True
        lost = [_line("dropped", now, {"n": _given_up, "reason": "write"})] if _given_up else []
        if _append(_head + b"".join(_kept) + b"".join(lost), deadline):
            _head, _kept_bytes, _given_up, _retry_at = b"", 0, 0, None
            _kept.clear()
            return True
        while _kept_bytes > WRITE_KEEP_BYTES and _kept:  # the oldest go first
            _kept_bytes -= len(_kept.popleft())
            _given_up += 1
        _retry_at = time.monotonic() + FLUSH_AFTER_SEC
        return False
    finally:
        _io.release()


def _append(data: bytes, deadline: float) -> bool:
    """Append whole lines to today's file, all or none, as recorder.cpp does: under flock, after
    ending a line a crash left torn. False when the lock isn't had by ``deadline``."""
    assert _dir is not None
    path = _dir / f"{datetime.date.today().isoformat()}.jsonl"
    try:
        fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_APPEND | os.O_CLOEXEC, 0o600)
    except OSError:
        return False
    try:
        while True:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except BlockingIOError:
                if time.monotonic() >= deadline:
                    return False
                time.sleep(0.005)
        size = os.fstat(fd).st_size
        if size > 0 and os.pread(fd, 1, size - 1) != b"\n":
            data = b"\n" + data
        view = memoryview(data)
        try:
            while view:
                view = view[os.write(fd, view):]
        except OSError:
            with contextlib.suppress(OSError):
                os.ftruncate(fd, size)  # all or nothing: the next write doesn't repeat lines
            return False
        return True
    except OSError:
        return False
    finally:
        os.close(fd)


def _check_watches(now: float) -> float | None:
    """Record stalls; the time of the next check, None while no work waits."""
    with _cond:
        watches = list(_watches)
    due: float | None = None
    for w in watches:
        try:
            pending = w.pending()
            value = w.progress() if pending else None
        except Exception:
            continue
        if not pending:
            w.since, w.told = None, False
            continue
        if w.since is None or value != w.value:
            w.value, w.since, w.told = value, now, False
        elif not w.told and now - w.since >= STALL_SEC:
            w.told = True
            event("stall", what=w.what, waited_s=round(now - w.since, 1))
        check = w.since + STALL_SEC if not w.told else now + STALL_SEC
        due = check if due is None else min(due, check)
    return due


def _write_loop() -> None:
    global _flush_asked
    next_check: float | None = None
    while True:
        with _cond:
            while not _stopped and not _flush_asked and len(_queue) < FLUSH_EVENTS:
                now = time.monotonic()
                wake = [t for t in (_first_at + FLUSH_AFTER_SEC if _queue else None, next_check, _retry_at)
                        if t is not None]
                if wake and min(wake) <= now:
                    break
                _cond.wait(min(wake) - now if wake else None)
            if _stopped:
                return
            _flush_asked = False
        flush_now()
        next_check = _check_watches(time.monotonic())


def _on_exception(exc_type: type[BaseException], exc: BaseException, tb: Any) -> None:
    exception(exc.with_traceback(tb) if exc is not None else exc_type(), "main")
    if _prev_hooks is not None:
        _prev_hooks[0](exc_type, exc, tb)


def _on_thread_exception(args: threading.ExceptHookArgs) -> None:
    if args.exc_value is not None and args.exc_type is not SystemExit:
        exception(args.exc_value.with_traceback(args.exc_traceback),
                  args.thread.name if args.thread is not None else "")
    if _prev_hooks is not None:
        _prev_hooks[1](args)


# Paths of Apple's APIs whose last two parts name an operation, never an account, an album or a
# photo: CloudKit (…/records/query, …/changes/zone), sign-in (…/signin/complete) and setup.
_API_PATH = re.compile(r"/(?:database/1|appleauth/auth|setup/ws/1)/")


def _endpoint(url: str) -> str:
    """What a request asks for, without anything that names an account or signs a link: the last
    two parts of an API's path; else "asset" for a file on iCloud's servers, or only the host
    (a shared album's or a redirect's path carries signed parts and file names)."""
    rest = url.split("://", 1)[-1]
    host, _, path = rest.partition("/")
    host = host.rsplit("@", 1)[-1].split(":")[0]
    path = "/" + path.split("?", 1)[0].split("#", 1)[0]
    if _API_PATH.match(path):
        return "/".join([p for p in path.split("/") if p][-2:])
    if host.endswith(("icloud-content.com", "icloud-content.com.cn")):
        return "asset"
    return host or "?"


def _zone_of(body: Any) -> str | None:
    if isinstance(body, str):
        body = body.encode(errors="replace")
    if not isinstance(body, (bytes, bytearray)):
        return None
    at = body.find(b'"zoneName"')
    if at < 0:
        return None
    rest = body[at + 10:at + 200].lstrip(b" :")
    if not rest.startswith(b'"'):
        return None
    end = rest.find(b'"', 1)
    return rest[1:end].decode(errors="replace") if end > 0 else None


def _hook_requests() -> Callable[..., Any] | None:
    """Every HTTP request of this process, iCloud's included, becomes a ``request`` line. Set up
    only when recording starts."""
    try:
        import requests
    except ImportError:
        return None
    original = requests.Session.send

    def send(self: Any, request: Any, **kwargs: Any) -> Any:
        began = time.clock_gettime_ns(_BOOT)
        attempt = getattr(_local, "attempt", None)
        fields: dict[str, Any] = {"endpoint": _endpoint(str(getattr(request, "url", "") or "")),
                                  "zone": _zone_of(getattr(request, "body", None))}
        if attempt:
            fields["attempt"], fields["backoff_ms"] = attempt
        try:
            response = original(self, request, **kwargs)
        except BaseException as exc:
            timed("request", began, **fields, error=f"{type(exc).__name__}: {exc}")
            raise
        size = response.headers.get("Content-Length") if getattr(response, "headers", None) is not None else None
        timed("request", began, **fields, status=getattr(response, "status_code", None),
              bytes=int(size) if size and str(size).isdigit() else None)
        return response

    requests.Session.send = send  # type: ignore[method-assign]
    return original


def _reset_for_test() -> None:
    """Tests: end recording as if the process had ended, and allow another to start."""
    global on, _stopped, _writer, _dir, _prev_hooks, _session_send, _dropped, _flush_asked
    global _head, _kept_bytes, _given_up, _retry_at, on_start
    stop()
    with _cond:
        _stopped = True
        _cond.notify_all()
    if _writer is not None:
        _writer.join(timeout=5)
    if _prev_hooks is not None:
        sys.excepthook, threading.excepthook = _prev_hooks
    if _session_send is not None:
        import requests
        requests.Session.send = _session_send  # type: ignore[method-assign]
    with contextlib.suppress(Exception):
        atexit.unregister(stop)
    with _cond:
        on = _stopped = _flush_asked = False
        _writer = _dir = _prev_hooks = _session_send = None
        _dropped = _kept_bytes = _given_up = 0
        _head, _retry_at, on_start = b"", None, None
        _kept.clear()
        _local.__dict__.clear()
        _queue.clear()
        _watches.clear()
