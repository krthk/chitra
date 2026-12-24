"""One sidecar per library at a time.

The app's sidecar and one that a command starts for its downloads (#500) would otherwise write
the same catalog, cache and iCloud session. Each `serve` holds a lock beside the catalog from
before it opens anything until its process is gone, however it goes: the kernel lets go of it.
"""

from __future__ import annotations

import fcntl
import os
import select
import threading
from pathlib import Path

LOCK_NAME = "chitra-sync.lock"


def wait_for_turn(data_dir: Path, stdin_fd: int) -> int | None:
    """Wait until no other sidecar serves ``data_dir``, however long that takes.

    Returns the lock's file descriptor, to keep open, or None when whoever started this
    process closed ``stdin_fd`` meanwhile: nobody needs it any more. Raises OSError when
    the file system can't lock.
    """
    data_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
    lock = os.open(data_dir / LOCK_NAME, os.O_RDWR | os.O_CREAT | os.O_CLOEXEC, 0o600)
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
