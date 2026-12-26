#!/usr/bin/env python3
"""Puts a test's stand-in chitra-sync, a script that speaks the protocol on stdin and stdout, behind
the library's socket, as the real server is (docs/sync-protocol.md). Used as

    standin_server.py SCRIPT start --db DB --cache-dir DIR --session-dir DIR

it listens beside DB, in a process of its own, and exits 0. For each client it answers the first
line with `welcome` and runs `SCRIPT serve --db ... [--downloads-only]` with the connection as its
stdin and stdout; its stderr becomes log lines (`#`), its exit status the end (`=N`), and its death
by a signal a connection that ends without one. `status` and `stop` get a short answer. It exits once its last
client has gone, or when none came within 10 s. Any other verb runs SCRIPT itself.
Imports little: it starts as often as the tests start a sidecar.
"""

import contextlib
import os
import select
import signal
import socket
import sys
import threading
import time

script, verb, *args = sys.argv[1:]
if verb != "start":
    os.execv(script, [script, verb, *args])
library = os.path.dirname(os.path.abspath(args[args.index("--db") + 1]))
NAME = "chitra-sync.sock"
# Through the folder's descriptor, as the real server (onlyone.socket_path): an address holds 107 bytes.
folder = os.open(library, os.O_RDONLY | os.O_DIRECTORY)
with socket.socket(socket.AF_UNIX) as probe:
    if probe.connect_ex(f"/proc/self/fd/{folder}/{NAME}") == 0:
        sys.exit(0)  # one listens already
ready, told = os.pipe()
if os.fork():
    os.close(told)
    sys.exit(0 if os.read(ready, 1) else 1)
os.setsid()
os.closerange(3, told)  # what the test's own process had open: a test runner waits for those
os.closerange(told + 1, os.sysconf("SC_OPEN_MAX"))
folder = os.open(library, os.O_RDONLY | os.O_DIRECTORY)  # closed with the rest
listener = socket.socket(socket.AF_UNIX)
with contextlib.suppress(FileNotFoundError):
    os.unlink(NAME, dir_fd=folder)  # left by one that is gone
listener.bind(f"/proc/self/fd/{folder}/{NAME}")
listener.listen(16)
nowhere = os.open(os.devnull, os.O_RDWR)
for fd in (0, 1, 2):
    os.dup2(nowhere, fd)
os.write(told, b"x")
lock = threading.Lock()
clients = 0


def serve(conn: socket.socket) -> None:
    global clients
    first = b""
    with contextlib.suppress(OSError):  # a client that has gone gets nothing more
        while not first.endswith(b"\n") and (byte := conn.recv(1)):
            first += byte
        if b'"status"' in first or b'"stop"' in first:  # the role: no path is quoted that way
            conn.sendall(b'{"sync": {"running": false, "reading": false}, "app": false, "stopping": false}\n')
        elif first:
            conn.sendall(b"welcome\n")
    if first and b'"status"' not in first and b'"stop"' not in first:
        errors, error_end = os.pipe()
        child = os.posix_spawn(script, [script, "serve", *args, *(["--downloads-only"] if b'"guest"' in first else [])],
                               os.environ, file_actions=[(os.POSIX_SPAWN_DUP2, conn.fileno(), 0),
                                                         (os.POSIX_SPAWN_DUP2, conn.fileno(), 1),
                                                         (os.POSIX_SPAWN_DUP2, error_end, 2), (os.POSIX_SPAWN_CLOSE, errors)])
        os.close(error_end)
        threading.Thread(target=end_after_leaving, args=(conn, os.pidfd_open(child)), daemon=True).start()
        with os.fdopen(errors, "rb") as lines, contextlib.suppress(OSError):
            for line in lines:
                conn.sendall(b"#" + line.rstrip(b"\n") + b"\n")  # the last may have none
        status = os.waitpid(child, 0)[1]
        if os.WIFEXITED(status):  # else it was killed: a crash
            with contextlib.suppress(OSError):
                conn.sendall(b"=%d\n" % os.WEXITSTATUS(status))
    conn.close()
    with lock:
        clients -= 1
        if clients == 0:  # one that connects meanwhile gets no welcome, and starts the next one
            leave()


def end_after_leaving(conn: socket.socket, child: int) -> None:
    """As the real server: a SCRIPT that still runs 2.5 s after its client has left is ended."""
    watch = select.poll()
    watch.register(conn, select.POLLRDHUP)
    watch.poll()
    time.sleep(2.5)
    with contextlib.suppress(ProcessLookupError):  # it ended
        signal.pidfd_send_signal(child, signal.SIGKILL)
    os.close(child)


def leave() -> None:
    with contextlib.suppress(OSError):  # the test may have removed the folder
        os.unlink(NAME, dir_fd=folder)
    os._exit(0)


listener.settimeout(10)
while True:
    try:
        conn, _ = listener.accept()
    except TimeoutError:
        with lock:
            if clients == 0:
                leave()
        continue
    with lock:
        clients += 1
    threading.Thread(target=serve, args=(conn,), daemon=True).start()
