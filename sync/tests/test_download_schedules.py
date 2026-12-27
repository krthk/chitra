"""Seeded random schedules of the real download queue and server against a fake iCloud that answers each
request only when the schedule says so (#826).

The window opens photos, steps, reads ahead, scrolls thumbnails in and cancels them; commands ask for
exports, cancel them and disconnect; iCloud answers, throttles requests and records, drops connections,
cuts files off and sends them slowly; the session pauses and the user signs out. Every request waits at
the fake until the schedule picks it, so between two steps every download thread is parked: waiting for
iCloud, for the queue or for the resolver. There the invariants are checked:

- never more than EXPORT_DOWNLOADS requests for exports out at once, and one lookup;
- no request for an export leaves while iCloud asked them to wait, nor one that skipped the gate;
- the photo the user opened never waits for an export's lookup, and the read-ahead and exports never
  take the last viewer worker, nor the last thumbnail worker;
- no file in the cache is half-written or holds another photo's bytes;
- once iCloud answers, every request ends answered (a file or a failure), with nothing left behind.

A schedule picks its steps from its seed; the order in which threads run within a step is free, and
the invariants hold whatever it is. A hang fails the test with every thread's stack.

DOWNLOAD_SCHEDULE_SEEDS=60 runs more schedules, DOWNLOAD_SCHEDULE_SEED=N only seed N (from 1000 those
that end in a sign-out), and DOWNLOAD_SCHEDULE_STATS=1 prints what each did and the steps before a failure.
"""

from __future__ import annotations

import contextlib
import dataclasses
import faulthandler
import io
import os
import random
import sys
import tempfile
import threading
import time
import traceback
import unittest
from pathlib import Path
from types import SimpleNamespace
from typing import Any, Hashable
from unittest import mock

import requests
from test_export_downloads import Photo, _answer, _photos_client_throttle
from test_server import _FakeLibrary, _FakeService

from chitra_sync import downloader as downloader_mod
from chitra_sync import records as records_mod
from chitra_sync.db import PARTIAL_MARK
from chitra_sync.downloader import (
    EXPORT_DOWNLOADS,
    PRIO_EAGER_NEWEST,
    PRIO_VIEWER_OR_EXPORT,
    THUMB_DOWNLOAD_WORKERS,
    VIEWER_DOWNLOAD_WORKERS,
    VIEWER_TIERS,
)
from chitra_sync.server import SyncServer

GUARD_SEC = 30.0  # against a hang, not a timing assertion
SEEDS = int(os.environ.get("DOWNLOAD_SCHEDULE_SEEDS", "12"))
STEPS = 140
PHOTOS = 36


class Clock:
    """The downloader's clock: a throttle's wait ends when the schedule says so."""

    def __init__(self) -> None:
        self.now = 1000.0

    def monotonic(self) -> float:
        return self.now


@dataclasses.dataclass
class Request:
    kind: str  # get, body (the rest of a file that is arriving slowly), lookup
    what: tuple[str, ...]  # (asset, version) for a GET or body; the record names for a lookup
    thread: str
    key: tuple[str, str] | None  # the download the thread is on; None for the window's resolver
    token: str | None  # what the gate said of it: export, window, or None (no gate passed)
    export: bool  # whether its download ran for commands only when it was sent
    window_seen: bool = False  # the window wanted its download since it was sent
    window_path: bool = False  # sent the window's way, which the window then left
    n: int = 0  # in the order they came
    answer: Any = None
    answered: threading.Event = dataclasses.field(default_factory=threading.Event)


class FakeICloud:
    """Holds every request until the schedule answers it."""

    def __init__(self, test: "DownloadScheduleTests") -> None:
        self.test = test
        self.lock = threading.Lock()
        self.pending: list[Request] = []
        self.auto: Any = None  # once set, the answer to every request, without waiting for the schedule
        self.served: dict[str, set[bytes]] = {}  # each asset's files, as sent
        self.sent = 0
        self.window_path_requests = 0  # requests for exports sent the window's way, which it then left
        self.peak = 0  # the most downloads for exports out at once, with those that the window wanted meanwhile
        self.before_slow: set[int] = set()  # the exports' requests that were out when iCloud throttled

    def ask(self, kind: str, what: tuple[str, ...]) -> Any:
        local = self.test.local
        key = getattr(local, "key", None)
        token, local.token = getattr(local, "token", None), None  # one pass of the gate, one request
        dl = self.test.dl
        req = Request(kind, what, threading.current_thread().name, key, token, False)
        if kind == "body":  # the rest of the GET before it
            req.token, req.window_seen = local.get.token, local.get.window_seen
        else:
            local.get = req
        with dl._cond, self.lock:
            req.export = key is not None and key in dl._running_exports_locked()
            if kind != "body":
                if token == "export" and self.test.clock.now < max(dl._exports_from, self.test.hold_until):
                    self.test.violation(f"an export's {kind} {what} left while iCloud asked to wait")
                if req.export and token is None:
                    if getattr(local, "window_path", False):
                        req.window_path = True
                        # It went the window's way, which sends no request through the gate, and the window
                        # has left it since: the master record its lookup asks for after (see #838's review).
                        self.window_path_requests += 1
                    else:
                        self.test.violation(f"an export's {kind} {what} passed no gate")
            self.sent += 1
            req.n = self.sent
            self.pending.append(req)
            out = self.exports_out_locked()
            if self.test.slow and token == "export" and kind != "body" and any(
                    r is not req and r.n not in self.before_slow for r in out):
                self.test.violation(f"exports out at once after a throttle: {[(r.what, r.n) for r in out]}")
            auto = self.auto
        if auto is not None:
            req.answer = auto
        elif not req.answered.wait(GUARD_SEC):
            self.test.violation(f"nobody answered {kind} {what}")
        with self.lock:
            self.pending.remove(req)
        return req.answer

    def exports_out_locked(self) -> list[Request]:
        """The requests out for downloads that only commands wanted when they went out, and since. Those sent
        for the window that only a command still wants may go past four (docs/architecture.md, download
        queue). Holds both locks."""
        dl = self.test.dl
        running = set(dl._running_exports_locked())
        for r in self.pending:
            st = dl._fetch_state.get(r.key) if r.key else None
            if st is not None and None in st.wanted:
                r.window_seen = True
        out = [r for r in self.pending if r.export and r.key in running and not (r.window_seen or r.window_path)]
        if len(out) > EXPORT_DOWNLOADS:
            self.test.violation(f"{len(out)} requests for exports out at once: "
                                f"{[(r.kind, r.what, r.thread, r.n) for r in out]}")
        lookups = [r for r in out if r.kind == "lookup"]
        if len(lookups) > 1:
            self.test.violation(f"{len(lookups)} lookups for exports at once: "
                                f"{[(r.thread, r.key, r.token, r.n, r.what[:4]) for r in lookups]}")
        self.peak = max(self.peak, sum(r.key in running and r.kind != "lookup" for r in self.pending))
        return out

    def answer(self, req: Request, answer: Any) -> None:
        req.answer = answer
        req.answered.set()
        # Wait until its thread has taken it, so that the next quiet moment comes after it.
        deadline = time.monotonic() + GUARD_SEC
        while True:
            with self.lock:
                if req not in self.pending:
                    return
            if time.monotonic() > deadline:
                self.test.hang(f"the thread of {req.kind} {req.what} never took its answer")
            time.sleep(0.0005)

    # -- iCloud's side ----------------------------------------------------------------------------

    def request_raw(self, method: str, url: str, **_: Any) -> Any:
        asset, version = url.rsplit("/", 2)[1:]
        with self.lock:
            self.sent += 1
            body = f"the {version} file of {asset}, sent {self.sent}".encode()
        out = self.ask("get", (asset, version))
        if out == "drop":
            raise requests.ConnectionError("dropped")
        if isinstance(out, tuple):
            status, after = out
            return _answer(status, {} if after is None else {"Retry-After": str(after)})
        with self.lock:
            self.served.setdefault(asset, set()).add(body)

        def chunks(size: int) -> Any:
            yield body[:5]
            rest = out
            if out == "slow":
                rest = self.ask("body", (asset, version))
            if rest == "cut":
                raise requests.ConnectionError("cut off")
            yield body[5:]

        return SimpleNamespace(status_code=200, headers={}, close=lambda: None, iter_content=chunks)

    def lookup(self, real: Any, **kwargs: Any) -> Any:
        out = self.ask("lookup", tuple(kwargs["record_names"]))
        if out == "drop":
            raise requests.ConnectionError("dropped")
        if isinstance(out, tuple) and out[0] == "record":  # CloudKit throttles one record inside an answer
            answer = real(**kwargs)
            answer.records = [rec for rec in answer.records if rec.recordName != out[1]]
            answer.records.insert(0, SimpleNamespace(recordName=out[1], serverErrorCode="THROTTLED"))
            return answer
        if isinstance(out, tuple):
            raise _photos_client_throttle(*out)
        return real(**kwargs)


class DownloadScheduleTests(unittest.TestCase):
    def setUp(self) -> None:
        faulthandler.dump_traceback_later(GUARD_SEC * 8, exit=True)  # the last resort against a hang
        self.addCleanup(faulthandler.cancel_dump_traceback_later)
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.local = threading.local()
        self.problems: list[str] = []
        self.log: list[str] = []
        # What iCloud asked of the exports, as the schedule's own model has it: no export request before
        # hold_until; one at a time while slow, until every command that asked for something has left.
        self.hold_until = 0.0
        self.slow = False
        self.connected: set[Hashable] = set()
        self.throttled: dict[tuple[str, str], int] = {}  # each download's own throttles, in all
        self.other_errors: set[str] = set()  # photos that saw any other error
        self.signing_out = False  # from here on commands are answered with a failure
        self.window_throttled: float | None = None  # when the window's request was throttled: the wait then
        self.holds = 0
        self.exports_started = 0
        self.clock = Clock()
        clock_patch = mock.patch.object(downloader_mod, "time", SimpleNamespace(monotonic=self.clock.monotonic))
        clock_patch.start()
        self.addCleanup(clock_patch.stop)
        self.icloud = FakeICloud(self)
        api = _FakeService({})
        api.session.request_raw = self.icloud.request_raw
        self.photos = [f"p{n:03d}" for n in range(PHOTOS)]
        library = _FakeLibrary("PrimarySync", [Photo(api, name, n) for n, name in enumerate(self.photos)])
        api.photos.libraries["root"] = library
        real_lookup = library.all._client.lookup
        library.all._client.lookup = lambda **kwargs: self.icloud.lookup(real_lookup, **kwargs)
        self.events: list[tuple[dict[str, Any], tuple[Hashable, ...] | None]] = []
        self.srv = SyncServer(db_path=self.root / "catalog.db", cache_dir=self.root / "cache",
                              session_dir=self.root / "session", err_stream=io.StringIO(),
                              outlet=SimpleNamespace(send=self.received),
                              service_factory=lambda *a, **kw: api, load_apple_id_fn=lambda: "alice@example.com",
                              save_apple_id_fn=lambda _: True)
        self.servers = [self.srv]
        self.addCleanup(self.stop)
        # A quarter of the catalog has an old master record for its photo: its lookup asks for the new one after.
        self.srv.db.upsert_asset_batch([
            dataclasses.replace(row, master_id=f"M_old_{row.asset_id}") if n % 4 == 3 else row
            for n, row in enumerate(records_mod._asset_to_row(p, "PrimarySync") for p in library.all._assets)])
        self.srv._do_auth_resume("alice@example.com")
        self.dl = self.srv._downloader
        self.instrument()
        # What each client asked for and has had no answer to: (asset, tier).
        self.waiting: dict[Hashable, set[tuple[str, str]]] = {None: set()}
        self.started: dict[str, dict[str, Any]] = {}  # each busy worker: what it took, and how things stood
        self.files: dict[str, tuple[str, bytes]] = {}  # rel_path: the asset and the bytes announced

    def stop(self) -> None:
        self.icloud.auto = "drop"
        for req in list(self.icloud.pending):
            req.answer = "drop"
            req.answered.set()
        for srv in self.servers:
            srv.shutdown()

    # -- watching ----------------------------------------------------------------------------------

    def violation(self, what: str) -> None:
        self.problems.append(what)
        if os.environ.get("DOWNLOAD_SCHEDULE_STATS"):
            print("VIOLATION", what, "\n  log:", *self.log[-25:], sep="\n    ", file=sys.stderr)

    def hang(self, what: str) -> None:
        stacks = "\n".join(f"--- {t.name}\n" + "".join(traceback.format_stack(sys._current_frames()[t.ident]))
                           for t in threading.enumerate() if t.ident in sys._current_frames())
        self.fail(f"{what}\n{stacks}")

    def received(self, event: dict[str, Any], clients: tuple[Hashable, ...] | None) -> None:
        self.events.append((event, clients))
        if event.get("event") not in ("asset_ready", "asset_failed"):
            return
        key = (event["asset_id"], event["tier"])
        for client in (None,) if clients is None else clients:
            self.waiting.get(client, set()).discard(key)
        if (event["event"] == "asset_failed" and self.throttled.get(key, 0) < 2 and key[0] not in self.other_errors
                and not self.signing_out):
            self.violation(f"{key} failed after {self.throttled.get(key, 0)} throttles of its own and no other error")
        if event["event"] == "asset_ready":
            path = self.root / "cache" / event["rel_path"]
            body = path.read_bytes() if path.is_file() else b""
            if body not in self.icloud.served.get(event["asset_id"], ()):
                self.violation(f"{event['rel_path']} holds {body[:40]!r}, not a file iCloud sent for {key}")
            self.files[event["rel_path"]] = (event["asset_id"], body)

    def instrument(self) -> None:
        dl, local = self.dl, self.local
        download_one, admit, start, hold = dl.download_one, dl.admit_request, dl._start_locked, dl.hold_exports

        def on_download(asset_id: str, tier: str, gen: int = 0) -> None:
            local.key, local.window_path = (asset_id, tier), False
            try:
                download_one(asset_id, tier, gen)
            finally:
                local.key = None
                self.started.pop(threading.current_thread().name, None)

        def on_admit(asset_id: str, tier: str) -> bool:
            local.token = None
            export = admit(asset_id, tier)  # raises when it waits
            if getattr(local, "asking", False):  # the gate itself
                local.token = "export" if export else "window"
            else:  # the way the download looks its photo up: as an export, or as the window does
                local.window_path = not export
            return export

        ask = self.srv._ask_for_download

        def on_ask(*args: Any, **kwargs: Any) -> Any:
            local.asking = True
            try:
                return ask(*args, **kwargs)
            finally:
                local.asking = False

        self.srv._ask_for_download = on_ask

        def on_start(aid: str, tier: str, st: Any, *, viewer_only: bool) -> tuple[str, str, int]:
            # Called under the queue's lock, by the worker that takes it.
            export = dl._is_export(st)
            running = len(dl._running_exports_locked())
            if export:
                self.exports_started += 1
                if self.clock.now < dl._exports_from:
                    self.violation(f"export {aid}/{tier} started while iCloud asked to wait")
                if running >= (1 if dl._exports_slow else EXPORT_DOWNLOADS):
                    self.violation(f"export {aid}/{tier} started beside {running} others")
                if not viewer_only and tier in ("original", "video"):
                    self.violation(f"a thumbnail worker took export {aid}/{tier}")
                if not viewer_only and dl._onscreen_fetches_locked() and (tier != "thumb" or running):
                    self.violation(f"a thumbnail worker took export {aid}/{tier} while the user waits")
            self.started[threading.current_thread().name] = {
                "key": (aid, tier), "viewer": viewer_only, "prio": st.prio, "export": export,
                "app": dl._app_here()}
            return start(aid, tier, st, viewer_only=viewer_only)

        export_lookup = dl.export_lookup

        @contextlib.contextmanager
        def on_export_lookup(asset_id: str, tier: str) -> Any:
            with export_lookup(asset_id, tier) as my_turn:
                if not my_turn:  # the window wants it too: it is looked up the window's way
                    local.window_path = True
                yield my_turn

        def on_hold(wait_s: float) -> None:
            self.holds += 1
            hold(wait_s)

        dl.download_one, dl.admit_request, dl._start_locked, dl.hold_exports = on_download, on_admit, on_start, on_hold
        dl.export_lookup = on_export_lookup

    def parked(self) -> bool:
        """Whether every download worker and the resolver waits: for iCloud, the queue or the resolver."""
        return (len(self.icloud.pending) + len(self.dl._cond._waiters) + len(self.srv._resolve_cond._waiters)
                == len(self.dl.workers) + 1)

    def settle(self) -> None:
        deadline = time.monotonic() + GUARD_SEC
        while not self.parked():
            if time.monotonic() > deadline:
                self.hang("the downloads never settled: a deadlock, or a thread that never waits")
            time.sleep(0.0005)

    def check(self) -> None:
        dl = self.dl
        if self.window_throttled is not None:
            if dl._exports_from != self.window_throttled:
                self.violation("a throttled request of the window's made the exports wait")
            self.window_throttled = None
        with dl._cond, self.icloud.lock:
            self.icloud.exports_out_locked()
        self.assertEqual(self.problems, [])
        in_icloud = {r.thread for r in self.icloud.pending}
        with dl._cond:
            fetches = {key: (st.active, dict(st.wanted), st.prio) for key, st in dl._fetch_state.items()}
            started = dict(self.started)
        # The read-ahead and exports never take the last viewer worker, nor exports and preview
        # sources the last thumbnail worker.
        guests = [s for s in started.values() if s["viewer"] and s["app"] and s["prio"] >= PRIO_EAGER_NEWEST]
        self.assertLessEqual(len(guests), max(1, VIEWER_DOWNLOAD_WORKERS - 1), started)
        helpers = [s for s in started.values() if not s["viewer"] and (s["export"] or s["key"][1] == "preview_source")]
        self.assertLessEqual(len(helpers), max(1, THUMB_DOWNLOAD_WORKERS - 1), started)
        # The photo the user opened never waits for an export's lookup: its thread is at iCloud.
        for thread, s in started.items():
            active, wanted, prio = fetches.get(s["key"], (False, {}, None))
            if s["key"][1] in VIEWER_TIERS and None in wanted and prio == PRIO_VIEWER_OR_EXPORT:
                self.assertIn(thread, in_icloud, f"the open photo {s['key']} waits, but not for iCloud")
        # No half-written file: what is announced is whole, and nothing else but files arriving.
        arriving = sum(r.kind == "body" for r in self.icloud.pending)
        cache = self.root / "cache"
        partial = [p for p in cache.rglob("*") if p.is_file() and p.name.startswith(PARTIAL_MARK)]
        self.assertLessEqual(len(partial), arriving)
        for path in (p for p in cache.rglob("*") if p.is_file() and not p.name.startswith(PARTIAL_MARK)):
            rel = path.relative_to(cache).as_posix()
            self.assertIn(rel, self.files, "a file nobody was told of")
            self.assertEqual(path.read_bytes(), self.files[rel][1], f"{rel} changed after it was announced")

    # -- the schedule ------------------------------------------------------------------------------

    def fetch(self, client: Hashable, ids: list[str], tier: str, priority: str, *, track: bool = True) -> None:
        if client is None and not self.srv._app_here:
            track = False  # the window has gone: nothing is queued
        if client is not None:
            self.connected.add(client)
        if track:
            self.waiting.setdefault(client, set()).update((a, tier) for a in ids)
        self.srv.handle_command({"cmd": "fetch_assets", "tier": tier, "asset_ids": ids, "priority": priority}, client)

    def cancel(self, client: Hashable, ids: list[str], tier: str) -> None:
        self.waiting.get(client, set()).difference_update((a, tier) for a in ids)
        self.srv.handle_command({"cmd": "cancel_fetches", "tier": tier, "asset_ids": ids}, client)

    def answer_one(self, rng: random.Random) -> None:
        req = rng.choice(sorted(self.icloud.pending, key=lambda r: (r.kind, r.what)))
        answer = None
        after = rng.choice((0, 5, 40))
        if req.kind == "body":
            outcomes = ["ok"] * 6 + ["cut"]
        elif req.kind == "get":
            outcomes = ["ok"] * 10 + ["slow"] * 2 + ["cut", "drop", (429, after), (503, after), (503, None)]
        else:
            outcomes = ["ok"] * 10 + [("record", rng.choice(req.what)), "drop", (429, after), (503, after)]
        answer = rng.choice(outcomes)
        record = isinstance(answer, tuple) and answer[0] == "record"
        self.log.append(f"answer {req.kind} {req.what} n={req.n} {req.thread} token={req.token} -> {answer}")
        throttle = record or (isinstance(answer, tuple) and (answer[0] == 429 or answer[1] is not None))
        if answer not in ("ok", "slow") and not (throttle and req.token == "export"):
            # Its photos may fail without asking again (the resolver remembers a miss for a while).
            self.other_errors.update({req.key[0]} if req.key else {name.rsplit("_", 1)[-1] for name in req.what})
        if throttle and req.token == "export":
            wait = 30.0 if record or answer[1] is None else float(answer[1])
            with self.icloud.lock:
                self.hold_until = max(self.hold_until, self.clock.now + wait)
                self.slow = bool(self.connected)
                self.icloud.before_slow |= {r.n for r in self.icloud.pending if r.token == "export"}
            # A whole request refused is its photo's own throttle; a record only if it is the photo's.
            if not record or answer[1] in (req.key[0], f"M_{req.key[0]}", f"M_old_{req.key[0]}"):
                self.throttled[req.key] = self.throttled.get(req.key, 0) + 1
        elif throttle:
            self.window_throttled = self.dl._exports_from
        self.icloud.answer(req, answer)

    def step(self, rng: random.Random, state: dict[str, Any]) -> None:
        commands = state["commands"]
        moves = ["answer"] * 8 if self.icloud.pending else []
        moves += ["open", "step", "read_ahead", "scroll", "window_export",
                  "command", "command", "command", "command_cancel", "command_leave", "clock", "pause", "window_leaves"]
        move = rng.choice(moves)
        if move != "answer":
            self.log.append(f"{move}")
        pick = lambda n: rng.sample(self.photos, n)  # noqa: E731
        if move == "answer":
            self.answer_one(rng)
        elif move == "open" or move == "step":
            if state["open"] and move == "step":
                self.cancel(None, [state["open"]], "display")
            state["open"] = pick(1)[0]
            self.fetch(None, [state["open"]], "display", "high")
        elif move == "read_ahead":
            self.fetch(None, pick(2), "display", "normal", track=False)  # may be dropped: no answer owed
        elif move == "scroll":
            self.cancel(None, state["screen"], "thumb")
            state["screen"] = pick(6)
            self.fetch(None, state["screen"], "thumb", "high")
        elif move == "window_export":
            self.fetch(None, pick(3), "original", "export")
        elif move == "command":
            client = rng.choice(commands)
            self.fetch(client, pick(rng.randint(1, 28)), rng.choice(("display", "display", "thumb", "original")),
                       "export")
        elif move == "command_cancel":
            client = rng.choice(commands)
            asked = sorted(self.waiting.get(client, ()))
            for asset, tier in rng.sample(asked, min(len(asked), rng.randint(1, 6))):
                self.cancel(client, [asset], tier)
        elif move == "command_leave":
            client = rng.choice(commands)
            self.waiting.pop(client, None)
            self.srv.client_left(client)
            self.connected.discard(client)
            if not self.connected:
                self.slow = False
            commands[commands.index(client)] = f"{client}+"
        elif move == "clock":
            self.clock.now += rng.choice((1, 10, 60))
            self.dl.wake()
        elif move == "window_leaves":
            if self.srv._app_here:
                self.waiting[None] = set()
                state["open"], state["screen"] = None, []
                self.srv.client_left(None)
            else:
                self.srv._app_here = True  # as its hello does
                self.dl.wake()
        elif move == "pause":
            if self.srv._auth_ready.is_set():
                self.srv._auth_ready.clear()
            else:
                self.srv._auth_ready.set()
                self.srv._wake_resolver()
            self.dl.wake()

    def drain(self) -> None:
        """iCloud answers everything from here on: every request ends answered, and the queue empties."""
        if not self.srv._auth_ready.is_set():
            self.srv._auth_ready.set()
            self.srv._wake_resolver()
            self.dl.wake()
        for _ in range(5000):
            self.settle()
            self.check()
            if self.icloud.pending:
                self.icloud.answer(min(self.icloud.pending, key=lambda r: (r.kind, r.what)), "ok")
                continue
            if self.clock.now < self.dl._exports_from:
                self.clock.now = self.dl._exports_from
                self.dl.wake()
                continue
            with self.dl._cond:
                queued = {key: (st.active, dict(st.wanted)) for key, st in self.dl._fetch_state.items()}
            owed = {client: keys for client, keys in self.waiting.items() if keys}
            if not queued and not owed:
                return
            self.fail(f"nothing is asked of iCloud, yet {owed} wait for an answer and {queued} are queued")
        self.fail("the downloads never ended")

    def run_schedule(self, seed: int, *, sign_out: bool = False) -> None:
        rng = random.Random(seed)
        state: dict[str, Any] = {"open": None, "screen": [], "commands": ["export", "index"]}
        self.settle()
        for _ in range(STEPS):
            self.step(rng, state)
            self.settle()
            self.check()
        if sign_out:
            self.sign_out()
        else:
            self.drain()
        if os.environ.get("DOWNLOAD_SCHEDULE_STATS"):
            kinds = [e["event"] for e, _ in self.events]
            print(f"seed {seed}: {self.icloud.sent} requests, {kinds.count('asset_ready')} ready, "
                  f"{kinds.count('asset_failed')} failed, {self.holds} holds, {self.exports_started} exports, "
                  f"at most {self.icloud.peak} export downloads out, "
                  f"{self.icloud.window_path_requests} sent the window's way", file=sys.stderr)

    def sign_out(self) -> None:
        """The user signs out with requests out: commands are answered, and no file lands afterwards."""
        files = lambda: {p for p in (self.root / "cache").rglob("*") if p.is_file()}  # noqa: E731
        on_disk = {p for p in files() if not p.name.startswith(PARTIAL_MARK)}
        self.signing_out = True
        self.servers.append(self.srv.handle_command({"cmd": "sign_out"}, None))
        self.icloud.auto = "ok"
        for req in list(self.icloud.pending):
            self.icloud.answer(req, "ok")
        for worker in self.dl.workers:
            worker.join(GUARD_SEC)
            if worker.is_alive():
                self.hang(f"{worker.name} is still running after the sign-out")
        owed = {client: keys for client, keys in self.waiting.items() if keys and client is not None}
        self.assertEqual(owed, {}, "commands left without an answer")
        self.assertEqual(files(), on_disk, "a file landed after the sign-out, or one is left half-written")
        self.assertEqual(self.problems, [])

    def test_random_schedules(self) -> None:
        for n, seed in enumerate(_seeds(0, SEEDS)):
            with self.subTest(seed=seed):
                if n:
                    self.doCleanups()
                    self.setUp()
                self.run_schedule(seed)

    def test_random_schedules_that_end_in_a_sign_out(self) -> None:
        for n, seed in enumerate(_seeds(1000, SEEDS // 2)):
            with self.subTest(seed=seed):
                if n:
                    self.doCleanups()
                    self.setUp()
                self.run_schedule(seed, sign_out=True)


def _seeds(first: int, count: int) -> list[int]:
    """The seeds from ``first`` on: ``count`` of them, or DOWNLOAD_SCHEDULE_SEED alone if it is one of these."""
    chosen = os.environ.get("DOWNLOAD_SCHEDULE_SEED")
    if chosen is None:
        return list(range(first, first + count))
    return [int(chosen)] if (int(chosen) >= 1000) == (first >= 1000) else []

if __name__ == "__main__":
    unittest.main()
