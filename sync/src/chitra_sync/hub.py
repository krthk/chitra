"""The library's server: one SyncServer and the clients connected to it.

Each client connects to a Unix socket beside the catalog (src/syncbridge.cpp), after `chitra-sync
start` (starter.py) if nobody listened there. The app has at most one connection and may send
everything; a guest (a command) may only download. docs/sync-protocol.md describes the socket.

Two threads. One reads the sockets and accepts clients; the main one runs their commands, one
at a time in the order they arrived, so SyncServer has one caller as it always had. Events are
written by whichever thread of SyncServer has one, without ever waiting for a client.

The process ends when it has no client and SyncServer nothing left that it may do without one
(works_alone). Both only change with an event, so nothing here looks at the clock for it.
"""

from __future__ import annotations

import collections
import contextlib
import json
import os
import queue
import select
import signal
import socket
import threading
import time
from pathlib import Path
from typing import TYPE_CHECKING, Any, Hashable, Iterable, NamedTuple

from . import recording
from .onlyone import SOCKET_NAME, build_id, peer_is_us, socket_path
from .redact import redact_text

if TYPE_CHECKING:
    from .server import SyncServer

FIRST_CLIENT_SEC = 10.0  # a server that nobody connects to ends
# From the last client's end to this process's, whatever still hangs: the next one waits for it.
EXIT_SEC = 2.5
MAX_UNSENT_BYTES = 16 * 1024 * 1024  # a client this far behind has stopped reading
EARLY_LOG_LINES = 200
# What is logged while there is no client, beside the catalog. One older file is kept.
LOG_NAME = "chitra-sync.log"
LOG_MAX_BYTES = 256 * 1024
# The app's commands that SyncServer runs with _start_write(): changes the user made, never dropped (#784).
CHANGE_COMMANDS = frozenset({"set_favorite", "delete_asset", "deletions_apply", "album_create", "album_add",
                             "album_remove", "album_delete", "album_rename", "shared_album_remove"})
STOP_SIGNALS = (signal.SIGTERM, signal.SIGINT)


class _Asked(NamedTuple):
    """Stands for an `id` or `request_id` while SyncServer has it: every client counts from 1,
    and the answer that carries this goes to the one that sent it."""

    conn: _Conn
    value: Any


class _Conn:
    """One connection. ``client`` is what SyncServer knows it as: None for the app."""

    def __init__(self, sock: socket.socket) -> None:
        self.sock = sock
        self.client: Hashable = self
        self.known = False  # it said who it is and was welcomed
        self.reading = True  # its end is still open
        self.gone = False  # SyncServer knows that it has left
        self.done = False  # to be closed once it has been sent what is left
        self.received = b""
        self.unsent = bytearray()
        self.role = ""  # app or guest, once welcomed
        self.recorded = False  # its arrival is in the recording


class Hub:
    """SyncServer's outlet (``send``) and the text stream it logs to (``write``)."""

    def __init__(self, data_dir: Path, paths: dict[str, str]) -> None:
        """Listen in ``data_dir``, whose lock this process holds. OSError where sockets can't be.

        ``paths`` are the canonical paths of the catalog and the cache and session folders.
        """
        self._paths = paths
        self._build = build_id()  # of the files this process runs; a client checks that they are still on disk
        self._server: SyncServer | None = None  # set by the main thread
        self._decide_by: float | None = None  # when to act on the last client's end although the main thread hasn't got to it
        self._owed_commands = 0  # that the main thread hasn't dealt with (_is_owed). Under _lock.
        self._dir = os.open(data_dir, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
        self._lock = threading.Lock()  # the last one taken; nothing is called while it is held
        self._file_lock = threading.Lock()  # one writer of the log file at a time
        self._listener: socket.socket | None = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        umask = os.umask(0o177)
        try:
            with contextlib.suppress(FileNotFoundError):  # left by a server that crashed
                os.unlink(SOCKET_NAME, dir_fd=self._dir)
            self._listener.bind(socket_path(self._dir))
        except OSError:
            self._listener.close()
            os.close(self._dir)
            raise
        finally:
            os.umask(umask)
        self._listener.listen(16)
        self._listener.setblocking(False)
        self._conns: list[_Conn] = []
        self._app: _Conn | None = None  # the last one, also once it has left
        self._next_apps: list[tuple[_Conn, dict[str, Any]]] = []  # to be introduced once SyncServer knows that
        self._early_log: collections.deque[str] | None = collections.deque(maxlen=EARLY_LOG_LINES)
        # (connection, its command, or None once it has left); None to stop
        self._commands: queue.SimpleQueue[tuple[_Conn, dict[str, Any] | None] | None] = queue.SimpleQueue()
        self._woken, self._wake_fd = os.pipe2(os.O_NONBLOCK | os.O_CLOEXEC)

    # --- What SyncServer calls, on any thread ----------------------------------------------

    def send(self, payload: dict[str, Any], clients: Iterable[Hashable] | None) -> None:
        asked: _Conn | None = None
        for key in ("id", "request_id"):
            value = payload.get(key)
            if isinstance(value, _Asked):
                asked = value.conn
                payload = {**payload, key: value.value}
        line = json.dumps(payload, separators=(",", ":")).encode() + b"\n"
        with self._lock:
            if asked is not None:
                to = [asked]
            elif clients is not None:
                to = [self._app if c is None else c for c in clients]
            else:
                to = [c for c in self._conns if c is self._app or (c.known and payload.get("event") == "auth_state")]
            for conn in to:
                if conn is not None:
                    self._write_locked(conn, line)
            heard = any(conn is not None and conn.reading for conn in to)
        if payload.get("event") == "error" and not heard:
            self.write(redact_text(f"Error {payload.get('code')}: {payload.get('message')}"))

    def write(self, text: str) -> int:
        """Log lines, for every client's stderr, or the log file while there is none. What is logged
        before the first client comes, that one gets."""
        lines = text.splitlines()
        with self._lock:
            unheard = self._early_log is None and not any(conn.known and conn.reading for conn in self._conns)
            for line in lines:
                if self._early_log is not None:
                    self._early_log.append(line)
                for conn in self._conns:
                    if conn.known:
                        self._log_locked(conn, line)
        if unheard:
            with self._file_lock:
                for line in lines:
                    self._log_to_file(line)
        return len(text)

    def flush(self) -> None:
        pass

    def _log_to_file(self, line: str) -> None:
        with contextlib.suppress(OSError):
            with contextlib.suppress(FileNotFoundError):
                if os.stat(LOG_NAME, dir_fd=self._dir).st_size >= LOG_MAX_BYTES:
                    os.replace(LOG_NAME, LOG_NAME + ".1", src_dir_fd=self._dir, dst_dir_fd=self._dir)
            log = os.open(LOG_NAME, os.O_WRONLY | os.O_APPEND | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600,
                          dir_fd=self._dir)
            try:
                os.write(log, f"{time.strftime('%Y-%m-%d %H:%M:%S')} {line}\n".encode(errors="replace"))
            finally:
                os.close(log)

    def _log_locked(self, conn: _Conn, line: str) -> None:
        self._write_locked(conn, b"#" + line.encode(errors="replace") + b"\n")

    def _write_locked(self, conn: _Conn, data: bytes) -> None:
        if conn.done:
            return
        if not conn.unsent:
            try:
                data = data[conn.sock.send(data):]
            except BlockingIOError:
                pass
            except OSError:
                return  # it is gone, which the reading thread sees too
            if not data:
                return
        conn.unsent += data
        if len(conn.unsent) > MAX_UNSENT_BYTES:
            conn.unsent.clear()
            with contextlib.suppress(OSError):
                conn.sock.shutdown(socket.SHUT_RDWR)
        self.wake()

    # --- The main thread -------------------------------------------------------------------

    def run(self, server: SyncServer) -> None:
        """Serve until the last client has gone and the work is done, or SIGTERM or SIGINT, then stop ``server``."""
        self._server = server
        # The kernel may give a signal to any thread, and a Python handler would then wait for this
        # one to wake up. The number written to this pipe wakes the reading thread, which stops.
        for signum in STOP_SIGNALS:
            signal.signal(signum, lambda *_: None)
        signal.set_wakeup_fd(self._wake_fd)

        def log_thread_error(args: threading.ExceptHookArgs) -> None:
            server._log(f"Unhandled thread error in {args.thread}: {args.exc_type.__name__}: {args.exc_value}")

        threading.excepthook = log_thread_error
        recording.on_start = self._record_clients
        threading.Thread(target=self._serve_sockets, daemon=True, name="chitra-clients").start()
        while (item := self._commands.get()) is not None:
            conn, msg = item
            owed = msg is not None and self._is_owed(conn, msg)
            if msg is not None and msg.get("cmd") == "shutdown":
                # Only this client leaves (see _take), the app too. SyncServer would stop for everyone.
                self.send({"event": "shutdown", "id": msg["id"], "ok": True}, (conn.client,))
            elif msg is not None:
                try:
                    if conn.known:
                        server = self._server = server.handle_command(msg, conn.client) or server
                    else:
                        server._sync_for_guest(None, float(msg.get("unless_within") or 0),
                                               msg.get("work_after_close") is True)
                except Exception as exc:  # e.g. a field of the wrong type: the sender's problem only
                    if server._retired:
                        raise  # a sign-out that got no successor: nothing here works any more
                    what = f"{msg.get('cmd') or msg.get('role')} failed: {type(exc).__name__}"
                    server._log(f"{what}: {exc}")
                    self.send({"event": "error", "id": msg.get("id"), "code": "command_failed",
                               "message": redact_text(what)}, (conn.client,))
            else:
                server.client_left(conn.client)
                conn.gone = True
                self.wake()  # for _let_go
            if owed:
                with self._lock:
                    self._owed_commands -= 1
                self.wake()
        server.shutdown()

    @staticmethod
    def _is_owed(conn: _Conn, msg: dict[str, Any]) -> bool:
        """Whether the server stays until this has been dealt with, although its client has left: a guest's
        or a read's request for a sync, or a change the user made. From then on works_alone() says it."""
        cmd = str(msg.get("cmd"))
        return not conn.known or (cmd in CHANGE_COMMANDS if conn.client is None else cmd == "sync_start")

    def _queue(self, conn: _Conn, msg: dict[str, Any]) -> None:
        if self._is_owed(conn, msg):
            with self._lock:
                self._owed_commands += 1
        self._commands.put((conn, msg))

    def _end(self, conn: _Conn, status: int) -> None:
        """Tell the client that its connection ends, and the status it ends with."""
        with self._lock:
            self._write_locked(conn, b"=%d\n" % status)
            conn.done = True
        self.wake()

    def say_goodbye(self, status: int) -> None:
        """Send every client what is left for it, and that this is the end."""
        self.close()
        with self._lock:
            for conn in self._conns:
                if conn.known:
                    self._write_locked(conn, b"=%d\n" % status)
                    with contextlib.suppress(OSError):
                        conn.sock.settimeout(0.2)
                        conn.sock.sendall(conn.unsent)
                    conn.unsent.clear()

    def close(self) -> None:
        """Take no more clients: a new one starts the next server, which waits for this one's lock."""
        with self._lock:
            if self._listener is not None:
                self._listener.close()
                self._listener = None
                with contextlib.suppress(OSError):
                    os.unlink(SOCKET_NAME, dir_fd=self._dir)

    # --- The reading thread ----------------------------------------------------------------

    def wake(self) -> None:
        """Look at everything again. SyncServer calls it when a sync or the uploads end."""
        with contextlib.suppress(BlockingIOError):
            os.write(self._wake_fd, b"\0")  # no signal's number

    def _serve_sockets(self) -> None:
        first_client_by: float | None = time.monotonic() + FIRST_CLIENT_SEC
        while True:
            if self._next_apps and self._app.gone:
                waiting, self._next_apps = self._next_apps, []
                for conn, msg in waiting:
                    if conn.reading:
                        self._introduce(conn, msg)
            self._let_go()
            poll = select.poll()
            poll.register(self._woken, select.POLLIN)
            watched: dict[int, _Conn] = {}
            with self._lock:
                listener = self._listener
                for conn in list(self._conns):
                    if conn.done and not conn.unsent:
                        self._conns.remove(conn)
                        conn.sock.close()
                    elif conn.reading or conn.unsent:  # else its hang-up would end every wait
                        watched[conn.sock.fileno()] = conn
                        poll.register(conn.sock, (select.POLLIN if conn.reading else 0)
                                      | (select.POLLOUT if conn.unsent else 0))
            if listener is not None:
                poll.register(listener, select.POLLIN)
            if self._early_log is None:
                first_client_by = None
            stop_by = first_client_by or self._decide_by
            wait = None if stop_by is None else max(0.0, stop_by - time.monotonic()) * 1000
            ready = dict(poll.poll(wait))
            woken_by = os.read(self._woken, 4096) if self._woken in ready else b""
            late = not ready and listener is not None
            signalled = any(signum in woken_by for signum in STOP_SIGNALS)
            if signalled or (late and (first_client_by or not self._goes_on())):
                self._stop("signal" if signalled else "no_client" if first_client_by else "done")
                first_client_by = self._decide_by = None
            elif late:  # the main thread is still busy: only nobody waits for it any longer
                for conn in [conn for conn in self._conns if conn.known and not conn.reading]:
                    self._end(conn, 0)
                self._decide_by = None
            for fd, events in ready.items():
                if fd in watched:
                    self._attend(watched[fd], events)
            if self._listener is not None and self._listener.fileno() in ready:
                self._accept(self._listener)

    def _let_go(self) -> None:
        """End the connections of the clients that have left, or the server if that was all."""
        if self._listener is None:
            return  # they stay open until this process has gone, which their client waits for
        with self._lock:
            gone = [conn for conn in self._conns if conn.gone and not conn.done]
            known = [conn for conn in self._conns if conn.known and not conn.gone]
        if not any(not conn.reading for conn in known):
            self._decide_by = None
        if not known and self._early_log is None and not self._goes_on():
            self._stop("done")
            return
        for conn in gone:
            self._end(conn, 0)

    def _goes_on(self) -> bool:
        """Whether the server stays without the clients that have left, also before the main thread has got to that."""
        with self._lock:
            if self._owed_commands or any(conn.known and conn.reading for conn in self._conns):
                return True
        if any(conn.reading for conn, _ in self._next_apps):  # an app that waits for the last one's end
            return True
        return self._server.works_alone()

    def _attend(self, conn: _Conn, events: int) -> None:
        if conn.unsent:
            with self._lock:
                try:
                    del conn.unsent[:conn.sock.send(conn.unsent)]
                except BlockingIOError:
                    pass
                except OSError:
                    conn.unsent.clear()
        if conn.reading and events & ~select.POLLOUT:
            self._read(conn)

    def _accept(self, listener: socket.socket) -> None:
        try:
            sock, _ = listener.accept()
        except OSError:
            return
        if not peer_is_us(sock):
            sock.close()
            return
        sock.setblocking(False)
        with self._lock:
            self._conns.append(_Conn(sock))

    def _read(self, conn: _Conn) -> bool:
        """Take what the client sent; False when there is nothing more for now."""
        try:
            data = conn.sock.recv(1 << 18)
        except BlockingIOError:
            return False
        except OSError:
            data = b""
        *lines, conn.received = (conn.received + (data or b"\n")).split(b"\n")
        for line in lines:
            if conn.reading and line.strip():
                self._take(conn, line)
        if not data and conn.reading:
            self._left(conn)
        return bool(data)

    def _take(self, conn: _Conn, line: bytes) -> None:
        try:
            msg = json.loads(line)
        except (ValueError, RecursionError) as exc:
            if conn.known:
                self.send({"event": "error", "code": "protocol", "message": f"Invalid JSON: {exc}"}, (conn.client,))
                return
            msg = None
        if not conn.known:
            self._introduce(conn, msg)
        elif isinstance(msg, dict):
            for key in ("id", "request_id"):
                msg[key] = _Asked(conn, msg.get(key))
            self._queue(conn, msg)
            if msg.get("cmd") == "shutdown":  # concerns this client only
                self._left(conn)

    def _introduce(self, conn: _Conn, msg: Any) -> None:
        """The first line: who the client is."""
        role = msg.get("role") if isinstance(msg, dict) else None
        if role in ("status", "stop"):  # `chitra status` and `chitra stop`: no client, whatever its version
            self._report(conn, stop=role == "stop")
            return
        if role not in ("app", "guest", "sync"):
            self._left(conn)
            return
        try:
            updated = build_id() != self._build
        except OSError:  # a file went as it was read: an update under way
            updated = True
        if updated:
            # Chitra was updated. The client gets no welcome and starts a server of the files on
            # disk now, which waits until this one is gone.
            self._left(conn)
            self._stop("updated")
            return
        if any(not isinstance(msg.get(name), str) or os.path.realpath(msg[name]) != path
               for name, path in self._paths.items()):
            # It would get another catalog's photos, or look for its files where this server puts none.
            self._refuse(conn, "other_folders",
                         "This folder is in use with another catalog, cache folder or session folder")
            return
        if role == "sync" and self._listener is not None:
            self._start_sync(conn, msg)
            return
        before = self._app
        if role == "app" and before is not None:
            while before.reading and self._read(before):  # it may have left just now
                pass
        if self._listener is None:  # stopping: no welcome, as above
            self._left(conn)
            return
        if role == "app" and before is not None and before.reading:
            self._refuse(conn, "app_connected", "Chitra is already connected to this library")
            return
        if role == "app" and before is not None and not before.gone:
            self._next_apps.append((conn, msg))
            return
        with self._lock:
            self._write_locked(conn, b"welcome\n")
            conn.known, conn.role = True, role
            if role == "app":
                conn.client = None
                self._app = conn
            early, self._early_log = self._early_log or (), None
            for line in early:
                self._log_locked(conn, line)
            self._record_client_locked(conn)

    def _record_clients(self) -> None:
        """Recording has started: the clients already here came before it. Usually the one whose
        hello started it is among them."""
        with self._lock:
            for conn in self._conns:
                if conn.known and conn.reading:
                    self._record_client_locked(conn)

    def _record_client_locked(self, conn: _Conn) -> None:
        if recording.on and not conn.recorded:
            conn.recorded = True
            recording.event("server", what="client", kind=conn.role,
                            clients=sum(c.known and c.reading for c in self._conns))

    def _start_sync(self, conn: _Conn, msg: dict[str, Any]) -> None:
        """A read of an old catalog wants a sync, and waits for nothing: no client."""
        with self._lock:
            early, self._early_log = self._early_log or (), None
        for line in early:
            self.write(line)
        if msg.get("record") is True:  # `chitra-sync sync --record`: its diagnostics.record
            self._server._start_recording()
        running = self._server.report()["sync"]["reading"]
        recording.event("server", what="client", kind="read", running=running)
        self._queue(conn, msg)
        with self._lock:
            self._write_locked(conn, b'{"sync":"%s"}\n' % (b"running" if running else b"started"))
        self._left(conn)

    def _report(self, conn: _Conn, *, stop: bool) -> None:
        """Say what goes on, and first stop if asked to. With the app here that is for the app."""
        app = self._app is not None and self._app.reading
        stopping = stop and not app and self._listener is not None
        if stopping:
            self._stop("stop", end=False)  # first: from here on this process ends, whatever the next line waits for
            self._server.stop_syncing()
        report = {**self._server.report(), "app": app, "stopping": self._listener is None}
        with self._lock:
            self._write_locked(conn, json.dumps(report, separators=(",", ":")).encode() + b"\n")
        self._left(conn)
        if stopping:
            self._commands.put(None)  # only now: an idle main thread ends the process at once

    def _refuse(self, conn: _Conn, code: str, message: str) -> None:
        """Turn away a client that no other server would serve either; it ends with status 1."""
        error = json.dumps({"event": "error", "code": code, "message": message}).encode()
        with self._lock:
            self._write_locked(conn, b"welcome\n" + error + b"\n=1\n")
        self._left(conn)

    def _left(self, conn: _Conn) -> None:
        conn.reading = False
        if not conn.known:
            conn.done = True
            return
        self._commands.put((conn, None))
        with self._lock:
            clients = sum(c.known and c.reading for c in self._conns)
            last = not clients
        recording.event("server", what="left", kind="app" if conn.client is None else "guest", clients=clients)
        if last:
            self._decide_by = time.monotonic() + EXIT_SEC

    def _stop(self, why: str, *, end: bool = True) -> None:
        """Take no more clients, and end once the commands that came before this are done. ``why``:
        the recording's exit reason. Without ``end`` the caller tells the main thread to end itself,
        once it has nothing more to send."""
        if self._listener is None:
            return
        recording.event("server", what="exit", why=why)
        recording.flush()
        self.close()

        def leave() -> None:
            time.sleep(EXIT_SEC)
            # Tell who is still there that this is no crash, without waiting for anything that hangs.
            if self._lock.acquire(timeout=0.1):
                for conn in self._conns:
                    if conn.known and not conn.done:
                        with contextlib.suppress(OSError):
                            conn.sock.send(conn.unsent + b"=0\n", socket.MSG_DONTWAIT)
            recording.stop()  # os._exit() runs no atexit
            os._exit(0)

        threading.Thread(target=leave, daemon=True, name="chitra-exit").start()
        if end:
            self._commands.put(None)
