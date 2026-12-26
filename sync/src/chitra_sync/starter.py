"""`chitra-sync start`: makes sure the library's server (hub.py) listens, and leaves.
`chitra-sync sync`: asks that server for a sync, and leaves.

Clients connect to the server's socket themselves (src/syncbridge.cpp); they run `start` only
when nobody there welcomes them. This module imports nothing of the sync itself, so that it
stays small.
"""

from __future__ import annotations

import contextlib
import json
import os
import socket
import sys
from pathlib import Path
from typing import Callable, TypeVar

from .onlyone import START_LOCK_NAME, peer_is_us, socket_path, wait_for_turn

EXIT_NOT_SHAREABLE = 4  # no locks or no sockets here. kExitNotLockable in src/syncbridge.cpp

T = TypeVar("T")


def start(data_dir: Path, server_args: list[str]) -> int:
    """0 once a server listens in ``data_dir``, started here if there was none; else the exit
    code: EXIT_NOT_SHAREABLE where the file system can't hold one."""
    # One that said it is ready listens: no need to ask it.
    found = _find_or_start(data_dir, server_args, lambda: _listening(data_dir), lambda: True)
    return 0 if found is True else found


def ask_for_sync(data_dir: Path, server_args: list[str], paths: dict[str, str], unless_within: float,
                 work_after_close: bool = False, record: bool = False) -> int:
    """Have the library synced unless that was done less than ``unless_within`` seconds ago; not waited for.
    ``work_after_close``: with the passes after it, if Chitra's window isn't open. ``record``: the server
    records what it does (diagnostics.record)."""
    first_line = json.dumps({"role": "sync", "unless_within": unless_within, "work_after_close": work_after_close,
                             **paths, **({"record": True} if record else {})}).encode() + b"\n"
    for _ in range(3):  # a server of another build, or on its way out, answers nobody
        answer = _find_or_start(data_dir, server_args, lambda: _ask(data_dir, first_line))
        if not isinstance(answer, bytes) or answer:
            break
    code = (0 if answer.startswith(b'{"sync"') else 1) if isinstance(answer, bytes) else answer  # else it turned it away
    if code:
        # No server leaves word of it, and the next read would start this process again at once.
        with contextlib.suppress(OSError):
            (data_dir / "sync-attempt").write_text("failed")
    return code


def _find_or_start(data_dir: Path, server_args: list[str], attach: Callable[[], T | None],
                   attach_started: Callable[[], T | None] | None = None) -> T | int:
    """What ``attach`` gets from the server, started first if there is none (then from
    ``attach_started``, if given); else an exit code."""
    link = attach()
    if link is not None:
        return link
    starting = None
    try:
        # One at a time: whoever comes second finds the server the first one started.
        starting = wait_for_turn(data_dir, 0, START_LOCK_NAME)
        if starting is None:
            return 0
        link = attach()
        if link is None:
            lock = wait_for_turn(data_dir, 0)  # until the one on its way out is gone
            if lock is None:
                return 0
            code = _start_server(lock, server_args)
            if code is not None:
                return code
            link = (attach_started or attach)()
    except OSError as exc:
        _print_log(f"Could not make sure this is the only chitra-sync: {exc.strerror}\n".encode())
        return EXIT_NOT_SHAREABLE
    finally:
        if starting is not None:
            os.close(starting)
    if link is None:
        _print_log(b"The chitra-sync server ended as soon as it started\n")
        return 1
    return link


def _listening(data_dir: Path) -> bool | None:
    """True if a server listens there and says it isn't on its way out."""
    answer = _ask(data_dir, b'{"role": "status"}\n')
    try:
        status = json.loads(answer) if answer else None
    except ValueError:
        return None
    return True if isinstance(status, dict) and not status.get("stopping") else None


def _ask(data_dir: Path, first_line: bytes) -> bytes | None:
    """The server's first line of answer to ``first_line``; b"" if it ended without one, None if nobody listens.

    Ends this process if another user listens there: it would be sent the Apple password.
    """
    try:
        dir_fd = os.open(data_dir, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    except FileNotFoundError:
        return None
    received = b""
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        try:
            sock.connect(socket_path(dir_fd))
        except OSError:  # no socket, or nobody behind it
            return None
        finally:
            os.close(dir_fd)
        if not peer_is_us(sock):
            sys.exit("Another user's process answers for this library, so chitra-sync won't connect to it")
        with contextlib.suppress(OSError):  # gone while asking
            sock.sendall(first_line)
            while b"\n" not in received and (data := sock.recv(65536)):
                received += data
    return received.partition(b"\n")[0]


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
    except OSError as exc:
        _print_log(f"Could not start the chitra-sync server: {exc.strerror}\n".encode())
        return 1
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


def _print(data: bytes, fd: int = 1) -> None:
    with contextlib.suppress(OSError):
        while data:
            data = data[os.write(fd, data):]


def _print_log(data: bytes) -> None:
    _print(data, 2)
