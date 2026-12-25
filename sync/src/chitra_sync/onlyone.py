"""One sidecar server per library, and where to find it.

A server holds a lock beside the catalog from before it opens anything until its process is
gone, however it goes: the kernel lets go of it. Two of them would write the same catalog,
cache and iCloud session. Everyone else is its client, over a socket beside the lock.
"""

from __future__ import annotations

import fcntl
import os
import select
import socket
import struct
import threading
import zlib
from pathlib import Path

import chitra_sync

LOCK_NAME = "chitra-sync.lock"
START_LOCK_NAME = "chitra-sync.start.lock"  # held while looking for a server and starting one
SOCKET_NAME = "chitra-sync.sock"


def build_id() -> str:
    """Another one whenever this package's code is: every development build has the same version.

    From the names, sizes and times of its files. Read once by each process, as it starts.
    """
    with os.scandir(Path(__file__).parent) as entries:
        files = sorted((e.name, e.stat().st_size, e.stat().st_mtime_ns) for e in entries if e.name.endswith(".py"))
    return f"{chitra_sync.__version__}+{zlib.crc32(repr(files).encode()):08x}"


def default_session_dir() -> Path:
    """Return the XDG data directory for iCloud session cookies (0700)."""
    xdg_data = os.environ.get("XDG_DATA_HOME")
    base = Path(xdg_data) if xdg_data else Path.home() / ".local" / "share"
    return base / "chitra" / "icloud-session"


def socket_path(dir_fd: int) -> str:
    """The socket in the open directory ``dir_fd``, however long that directory's own path is:
    a socket's address holds 107 bytes."""
    return f"/proc/self/fd/{dir_fd}/{SOCKET_NAME}"


def peer_is_us(sock: socket.socket) -> bool:
    """Whether the process at the other end of this Unix socket is the same user's."""
    _pid, uid, _gid = struct.unpack("3i", sock.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
    return uid == os.getuid()


def wait_for_turn(data_dir: Path, stdin_fd: int, name: str = LOCK_NAME) -> int | None:
    """Wait until nobody else holds the lock ``name`` in ``data_dir``, however long that takes.

    Returns the lock's file descriptor, to keep open, or None when whoever started this
    process closed ``stdin_fd`` meanwhile: nobody needs it any more. Raises OSError when
    the file system can't lock.
    """
    data_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
    lock = os.open(data_dir / name, os.O_RDWR | os.O_CREAT | os.O_CLOEXEC, 0o600)
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        return lock
    except BlockingIOError:
        pass
    except OSError:
        os.close(lock)
        raise

    held, tell = os.pipe()
    failed: list[OSError] = []

    def wait() -> None:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX)
        except OSError as exc:
            failed.append(exc)
        os.write(tell, b"x")

    threading.Thread(target=wait, daemon=True, name="chitra-turn").start()
    poll = select.poll()
    poll.register(held, select.POLLIN)
    poll.register(stdin_fd, 0)  # only that its other end is gone; what was sent stays unread
    if held not in dict(poll.poll()):
        return None
    if failed:
        raise failed[0]
    return lock
