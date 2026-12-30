#!/usr/bin/env -S python3 -IS
"""Run a command once this machine has room for it, across every worktree and agent.

  machine_slot.py COMMAND...           one compiler (ccache runs it, for cache misses only)
  machine_slot.py --tests COMMAND...   one whole ctest run

Several builds at once each stay within their own -j and still exhaust RAM together. Here
they share one set of slots: locked files, which the kernel releases however a process ends.
Compilers get as many slots as free memory allows, always at least one. CI has the machine
to itself and never waits.
"""

import fcntl
import os
import signal
import subprocess
import sys
import time

COMPILE_MB = 1600  # the largest test files peak here, at any optimization level
RESERVE_MB = 4096  # left free for the desktop, links and tests
TEST_RUNS = 2
POLL_SECONDS = 0.3
# If memory runs out anyway, the kernel should end a compiler, not the user's browser. Also how a
# compiler that holds a slot is told from any other.
OOM_SCORE = "900"


def available_mb() -> int:
    with open("/proc/meminfo") as f:
        for line in f:
            if line.startswith("MemAvailable:"):
                return int(line.split()[1]) // 1024
    return 0


def compilers_mb(proc: str = "/proc") -> int:
    """Resident memory of the running compilers that hold a slot. Others (an older checkout's,
    another project's) hold none, so what they use is simply not there for ours."""
    pages = 0
    for pid in filter(str.isdigit, os.listdir(proc)):
        try:
            with open(f"{proc}/{pid}/comm") as f:
                if f.read().strip() != "cc1plus":
                    continue
            with open(f"{proc}/{pid}/oom_score_adj") as f:
                if f.read().strip() != OOM_SCORE:
                    continue
            with open(f"{proc}/{pid}/statm") as f:
                pages += int(f.read().split()[1])
        except (OSError, IndexError):
            continue  # it ended meanwhile
    return pages * os.sysconf("SC_PAGE_SIZE") // (1024 * 1024)


def compile_limit(available: int, compilers: int, cpus: int) -> int:
    """Compilers that may run at once. A running one counts at its full size, not at what it
    has used so far: many starting together would otherwise all find the memory free."""
    return max(1, min(max(1, cpus // 2), (available + compilers - RESERVE_MB) // COMPILE_MB))


def try_lock(path: str) -> int | None:
    fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o600)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        return fd
    except BlockingIOError:
        os.close(fd)
        return None


def take_slot(folder: str, pool: str, slots: int, limit) -> int:
    """Wait until fewer than limit() of the pool's slots are held; returns the lock's descriptor."""
    door = os.open(os.path.join(folder, f"{pool}.door"), os.O_RDWR | os.O_CREAT, 0o600)
    fcntl.flock(door, fcntl.LOCK_EX)  # one waiter looks at a time, the others queue here
    try:
        while True:
            free = [fd for i in range(slots)
                    if (fd := try_lock(os.path.join(folder, f"{pool}.{i}"))) is not None]
            admitted = bool(free) and slots - len(free) < limit()
            for fd in free[1 if admitted else 0:]:
                os.close(fd)
            if admitted:
                return free[0]
            time.sleep(POLL_SECONDS)
    finally:
        os.close(door)


def slot_folder() -> str | None:
    """Not under XDG_RUNTIME_DIR: the QA runner points that at a sandbox."""
    if os.environ.get("CI"):
        return None
    folder = f"/run/user/{os.getuid()}/chitra-slots"
    try:
        os.makedirs(folder, mode=0o700, exist_ok=True)
    except OSError:
        return None  # no login session (a container, a package build)
    return folder if os.access(folder, os.W_OK) else None


def main() -> int:
    tests = sys.argv[1:2] == ["--tests"]
    command = sys.argv[2 if tests else 1:]
    if not command:
        print(__doc__, file=sys.stderr)
        return 2
    folder = slot_folder()
    if folder is None:
        os.execvp(command[0], command)
    if tests:
        take_slot(folder, "test", TEST_RUNS, lambda: TEST_RUNS)
        # The lock stays with this process: a server that a test left behind must not hold it.
        signal.signal(signal.SIGINT, signal.SIG_IGN)  # ctest gets Ctrl+C too, and ends first
        child = subprocess.Popen(command, preexec_fn=lambda: signal.signal(signal.SIGINT, signal.SIG_DFL))
        signal.signal(signal.SIGTERM, lambda *_: child.terminate())
        code = child.wait()
        return code if code >= 0 else 128 - code
    cpus = os.cpu_count() or 1
    lock = take_slot(folder, "compile", max(1, cpus // 2),
                     lambda: compile_limit(available_mb(), compilers_mb(), cpus))
    os.set_inheritable(lock, True)
    os.nice(10)
    try:
        with open("/proc/self/oom_score_adj", "w") as f:
            f.write(OOM_SCORE)
    except OSError:
        pass
    os.execvp(command[0], command)


if __name__ == "__main__":
    sys.exit(main())
