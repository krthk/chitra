"""A session bus of a test's own, for the commands that upgrade the library (#704).

Without a session bus a command can't tell whether a Chitra window has the library open, so it doesn't upgrade it.
"""

import contextlib
from pathlib import Path
import subprocess


@contextlib.contextmanager
def private_bus(env: dict[str, str], runtime_dir: Path):
    """env with runtime_dir as XDG_RUNTIME_DIR, and a bus at runtime_dir/bus, where a process with no
    DBUS_SESSION_BUS_ADDRESS looks for one."""
    runtime_dir.mkdir(mode=0o700, exist_ok=True)
    daemon = subprocess.Popen(["dbus-daemon", f"--config-file={Path(__file__).with_name('session-bus.conf')}",
                               "--nofork", f"--address=unix:path={runtime_dir / 'bus'}", "--print-address=1"],
                              stdout=subprocess.PIPE, text=True)
    try:
        if not daemon.stdout.readline().startswith("unix:"):
            raise RuntimeError("dbus-daemon didn't start")
        yield {k: v for k, v in env.items() if k != "DBUS_SESSION_BUS_ADDRESS"} | {"XDG_RUNTIME_DIR": str(runtime_dir)}
    finally:
        daemon.terminate()
        daemon.wait()
        daemon.stdout.close()
