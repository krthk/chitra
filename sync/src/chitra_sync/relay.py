"""`chitra-sync serve`: connects whoever started it to the library's server (hub.py).
`chitra-sync sync`: asks that server for a sync, and leaves.

`serve` passes lines between its stdin and stdout and the server's socket, and starts the server
when there is none. This module imports nothing of the sync itself, so that it stays small.
"""

from __future__ import annotations

import contextlib
import json
import os
import select
import socket
import sys
import time
from pathlib import Path
from typing import Any

from .onlyone import START_LOCK_NAME, build_id, peer_is_us, socket_path, wait_for_turn

EXIT_NOT_SHAREABLE = 4  # the server's: no locks or no sockets here. kExitNotLockable in src/syncbridge.cpp
# What a client that closed its stdin still waits for: the answers to its last commands and, if
# it was the last client of a server with nothing left to do, that one's end. The app gives a sidecar 1.5 s in all.
LEAVE_SEC = 1.0


def serve(data_dir: Path, server_args: list[str], paths: dict[str, str], *, guest: bool) -> int | None:
    """Be a client of the library in ``data_dir`` until stdin closes or the server goes.

    ``paths``: see Hub. Returns the exit code, or None where the file system can't hold a shared server.
    """
    link = _find_or_start(data_dir, server_args, {"role": "guest" if guest else "app", **paths})
    return _pump(*link) if isinstance(link, tuple) else link


def ask_for_sync(data_dir: Path, server_args: list[str], paths: dict[str, str], unless_within: float) -> int:
    """Have the library synced unless that was done less than ``unless_within`` seconds ago; not waited for."""
    link = _find_or_start(data_dir, server_args, {"role": "sync", "unless_within": unless_within, **paths})
    if isinstance(link, tuple):
        link[0].close()
        code = 0 if link[1].startswith(b'{"sync"') else 1  # else the server turned it away, as it does a client
    else:
        code = EXIT_NOT_SHAREABLE if link is None else link
    if code:
        # No server leaves word of it, and the next read would start this process again at once.
        with contextlib.suppress(OSError):
            (data_dir / "sync-attempt").write_text("failed")
    return code


def _find_or_start(data_dir: Path, server_args: list[str], intro: dict[str, Any]) -> tuple[socket.socket, bytes] | int | None:
    """The connection to a server that took ``intro``, and what it sent since; else as ``serve`` returns."""
    first_line = json.dumps({**intro, "version": build_id()}).encode() + b"\n"
    for _ in range(3):  # a server of another version, or on its way out, attaches nobody
        link = _attach(data_dir, first_line)
        if link is None:
            starting = None
            try:
                # One at a time: whoever comes second finds the server the first one started.
                starting = wait_for_turn(data_dir, 0, START_LOCK_NAME)
                if starting is None:
                    return 0
                link = _attach(data_dir, first_line)
                if link is None:
                    lock = wait_for_turn(data_dir, 0)  # until the one on its way out is gone
                    if lock is None:
                        return 0
                    code = _start_server(lock, server_args)
                    if code is not None:
                        return None if code == EXIT_NOT_SHAREABLE else code
                    link = _attach(data_dir, first_line)
            except OSError as exc:
                _print_log(f"Could not make sure this is the only chitra-sync: {exc.strerror}\n".encode())
                return None
            finally:
                if starting is not None:
                    os.close(starting)
        if link is not None:
            return link
    _print_log(b"The chitra-sync server ended as soon as it started\n")
    return 1


def _attach(data_dir: Path, intro: bytes) -> tuple[socket.socket, bytes] | None:
    """Connect to the server, if one takes this client (`welcome`) or answers this request: the
    socket, and what it sent after the welcome, or its answer.

    Ends this process if another user listens there: it would be sent the Apple password.
    """
    try:
        dir_fd = os.open(data_dir, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    except FileNotFoundError:
        return None
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    received = b""
    try:
        sock.connect(socket_path(dir_fd))
        if not peer_is_us(sock):
            sock.close()
            sys.exit("Another user's process answers for this library, so chitra-sync won't connect to it")
        sock.sendall(intro)
        while b"\n" not in received:
            data = sock.recv(65536)
            if not data:
                break
            received += data
    except OSError:  # no socket, nobody behind it, or gone while asking
        received = b""
    finally:
        os.close(dir_fd)
    answer, newline, rest = received.partition(b"\n")
    if newline:
        return sock, rest if answer == b"welcome" else received
    sock.close()
    return None


def _start_server(lock: int, server_args: list[str]) -> int | None:
    """Start a server that holds ``lock``. None once it takes clients, else its exit code.

    It outlives this process: its own session (no Ctrl+C from a terminal) and no shared
    stdio. Until it is ready, its stdout and stderr come here, to say why it couldn't start.
    """
    import subprocess

    try:
        proc = subprocess.Popen(
            [sys.executable, "-P", "-m", "chitra_sync.cli", "server", *server_args, "--lock-fd", str(lock)],
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            pass_fds=(lock,), start_new_session=True)
    finally:
        os.close(lock)  # also if there is no server: this process may take the lock itself then
    assert proc.stdout is not None
    with proc.stdout:
        for line in proc.stdout:
            if line == b"ready\n":
                return None
            if line.startswith(b"{"):
                _print(line)
            else:
                _print_log(line)
    code = proc.wait()
    return code if code > 0 else 1


def _pump(sock: socket.socket, received: bytes) -> int:
    poll = select.poll()
    poll.register(0, select.POLLIN)
    poll.register(sock, select.POLLIN)
    leave_by: float | None = None
    while True:
        *lines, received = received.split(b"\n")
        for line in lines:
            if line.startswith(b"="):  # the end, and the status to exit with
                return int(line[1:])
            try:
                if line.startswith(b"#"):
                    _print_log(line[1:] + b"\n")
                else:
                    _print(line + b"\n")
            except BrokenPipeError:
                return 0  # nobody reads the answers
        timeout = None if leave_by is None else max(0.0, leave_by - time.monotonic()) * 1000
        ready = dict(poll.poll(timeout))
        if not ready:
            return 0
        if 0 in ready:
            data = os.read(0, 65536)
            with contextlib.suppress(OSError):  # the server is gone: the read below says so
                if data:
                    sock.sendall(data)
                else:
                    poll.unregister(0)
                    leave_by = time.monotonic() + LEAVE_SEC
                    sock.shutdown(socket.SHUT_WR)
        if sock.fileno() in ready:
            try:
                data = sock.recv(65536)
            except OSError:
                data = b""
            if not data:
                return 1 if leave_by is None else 0
            received += data


def _print(data: bytes, fd: int = 1) -> None:
    while data:
        data = data[os.write(fd, data):]


def _print_log(data: bytes) -> None:
    with contextlib.suppress(OSError):
        _print(data, 2)
