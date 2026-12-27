"""Seeded random schedules of the people pass's face crop downloads (#812, #815).

Four GETs go out at once, on workers with a copy of the account's session; the sync's own thread
writes the files and the catalog. Here every GET parks at a fake CDN below pyicloud's real session
until the schedule answers it. The schedule answers one at a time, only once the sync's thread waits
for GETs that have all arrived, so each run of a seed is the same. Between answers it may pause, sign
out, replace the session, shut down, note a throttle, or change people in iCloud, also right after
the sync's thread last checked whether it may ask for more. After every step it checks:

- a crop marked cached has its file, with that version's bytes; no file is without its row, no
  file of the current version is unmarked, and no partial file is left;
- every GET, a redirect's included, passes its worker's own last check, and none starts after a
  pause, a sign-out, a newer session, a shutdown or a throttle, nor within the throttle's wait;
- never more than four GETs at once, all on the pass's workers;
- the account session's cookies and saved files never change; each GET sends the account's
  cookies, a redirect also the one its first hop set, and none of another GET's;
- a crop iCloud answered is never asked for again, unless its answer came after a sign-out, a
  newer session or a shutdown, which keep nothing;
- the crops counted as failed are exactly those whose own GET failed, and not since succeeded;
- the pass's workers are gone when the sync ends; a step that hangs fails with every thread's stack.

At the end the library converges, row for row and column for column, to what a sync of one crop at
a time stores from the same iCloud.
"""

from __future__ import annotations

import contextlib
import random
import sqlite3
import sys
import tempfile
import threading
import time
import traceback
import unittest
from concurrent.futures import wait as real_wait
from pathlib import Path
from typing import Any
from unittest.mock import patch

import requests
from fake_cloudkit import FakeTransport, FakeZone, real_session
from scale_harness import make_server

from chitra_sync import reading as reading_mod
from chitra_sync.db import face_crop_rel_path
from chitra_sync.downloader import PARTIAL_PREFIX

START = {"cmd": "sync_start", "mode": "incremental"}
APPLE_ID = "scale@example.com"
STEP_S = 20.0  # a step that takes longer has hung
SEEDS = range(40)

# How the CDN answers a GET: (weight, answer). An answer of None is the crop's file.
ANSWERS: list[tuple[int, Any]] = [
    (10, None),
    (1, (410, b"")),  # the URL expired
    (1, (404, b"")),  # iCloud has no file: passed over until people change
    (1, (500, b"")),
    (1, (503, b"")),
    (1, "drop"),  # the connection drops
    (1, (429, b"", {"Retry-After": "120"})),  # throttles
    (1, (429, b"")),
    (1, (503, b"", {"Retry-After": "120"})),
    (1, "redirect"),  # to another URL, with a cookie for this request only: followed once at most
]
FAILS = {500, 503, 429, "drop"}  # charged to the crop, to be tried again
THROTTLES = {"429", "429 120", "503 120"}
IN_FLIGHT = 4  # the owner's limit (#815), whatever the code's constant says
# What happens meanwhile: what nothing may be asked for after, and whether it keeps what arrives.
EVENTS = ("pause", "sign_out", "replace", "shutdown", "throttle")
KEEPS = {"pause": True, "throttle": True, "sign_out": False, "replace": False, "shutdown": False}


def _kind(answer: Any) -> str:
    if answer is None or isinstance(answer, str):
        return str(answer)
    after = (answer[2] if len(answer) > 2 else {}).get("Retry-After")
    return f"{answer[0]} {after}" if after else str(answer[0])


class _Slot:
    def __init__(self, crop: str, checksum: str, hop: bool) -> None:
        self.crop, self.checksum, self.hop = crop, checksum, hop
        self.answer: Any = None
        self.answered = False


class Schedule:
    """One seeded run against one synthetic library, driven from the test's thread."""

    def __init__(self, test: unittest.TestCase, seed: int, tmp: Path) -> None:
        self.test, self.seed, self.tmp = test, seed, tmp
        self.rng = random.Random(seed)  # the answers and the events between them
        self.inner = random.Random(seed * 7919 + 1)  # what happens on the sync's thread
        self.cond = threading.Condition()
        self.parked: list[_Slot] = []
        self.waiting: list[Any] | None = None  # the GETs the sync's thread waits for
        self.in_flight = self.peak = self.gets = 0
        self.deciding = 0  # workers between their last check and the CDN
        self.halted: str | None = None  # why no GET may start now
        self.keeps = True  # whether what arrives now is stored
        self.violations: list[str] = []
        self.answered: set[tuple[str, str]] = set()  # (crop, checksum) answered with its file, and kept
        self.failed: set[str] = set()  # what the server's _failed_face_crops should be
        self.save_threads: list[str] = []
        self.log: list[str] = []
        self.auto = False  # answer every GET with its file (the clean syncs at the end)
        self.throttled = False  # a GET of this sync was throttled
        self.added = 0

        self.zone = FakeZone(count=8, changes_page=self.rng.randint(2, 9))
        people = self.rng.randint(1, 4)
        for n in range(1, people + 1):
            self.zone.set_person(f"P{n}", f"Name {n}" if n % 2 else "")
        for n in range(1, self.rng.randint(4, 22) + 1):
            self.zone.set_crop(f"C{n:02d}", f"P{self.rng.randint(1, people)}")
        self.zone.crop_urls_expired_up_to = self.rng.choice((0, 0, 3, 8))
        self.transport = FakeTransport(self._reply)
        self.session = real_session(str(tmp / "account-session"), self.transport)
        self.session.cookies.set("ours", "1", domain="fake.icloud-content.com")
        self.session._save_session_data()  # the saved files, which must stay as they are
        self.saved = self._session_files()
        self.session._save_session_data = lambda **_: self.save_threads.append(threading.current_thread().name)
        self.srv: Any = None
        self._serve(make_server(tmp, [self.zone])[0])

    # --- the fake CDN, on the pass's workers ---------------------------------------------
    def _reply(self, request: requests.PreparedRequest) -> Any:
        crop, last = (request.url or "").split("/")[-2:]
        with self.zone.lock:
            checksum = self.zone.people[crop]["fields"]["resFaceCropFingerprint"]["value"]
        slot = _Slot(crop, checksum, last == "hop")
        with self.cond:
            self.gets += 1
            if not self.deciding:
                self.violations.append(f"GET {crop} without its worker's last check")
            self.deciding = max(0, self.deciding - 1)
            self.cond.notify_all()
            # Each GET has its own cookies: the account's, and on a redirect also what the first hop set.
            cookie = request.headers.get("Cookie")
            if cookie != ("ours=1; theirs=1" if slot.hop else "ours=1"):
                self.violations.append(f"GET {crop} sent the cookies {cookie!r}")
            name = threading.current_thread().name
            if self.halted:
                self.violations.append(f"GET {crop} after {self.halted}")
            if not name.startswith("chitra-faces"):
                self.violations.append(f"GET {crop} on {name}")
            if (crop, checksum) in self.answered:
                self.violations.append(f"{crop} ({checksum}) asked for again after its file had come")
            self.in_flight += 1
            self.peak = max(self.peak, self.in_flight)
            if self.auto:
                slot.answered = True
                self.answered.add((crop, checksum))
                self.failed.discard(crop)
            else:
                self.parked.append(slot)
                self.cond.notify_all()
                if not self.cond.wait_for(lambda: slot.answered, STEP_S):
                    self.violations.append(f"GET {crop} never answered")
            self.in_flight -= 1
            self.cond.notify_all()
        answer = slot.answer
        if answer == "drop":
            raise requests.ConnectionError("synthetic dropped connection")
        if answer is None:
            return 200, self.zone.crop_file(crop, int(checksum.split(".")[1])), {"Set-Cookie": "theirs=1; Path=/"}
        if answer == "redirect":
            return 302, b"", {"Location": f"https://fake.icloud-content.com/{crop}/hop", "Set-Cookie": "theirs=1; Path=/"}
        return answer

    def _watched_wait(self, fs: Any, **kwargs: Any) -> Any:
        """concurrent.futures.wait as the pass calls it, telling the schedule what it waits for."""
        with self.cond:
            self.waiting = list(fs)
            self.cond.notify_all()
        try:
            return real_wait(fs, **kwargs)
        finally:
            with self.cond:
                self.waiting = None

    def _quiet(self) -> bool:
        """The sync's thread waits for GETs that have all arrived: nothing moves until one is answered."""
        waiting = self.waiting
        return (waiting is not None and len(waiting) == len(self.parked)
                and not any(f.done() for f in waiting))

    # --- the server ----------------------------------------------------------------------
    def _serve(self, srv: Any) -> None:
        self.srv = srv
        self.failed = set()
        srv._api.library("PrimarySync").service.session = self.session
        real_check = srv._people_interrupted

        def check(failed: set[str]) -> bool:
            if threading.current_thread().name.startswith("chitra-faces"):
                # A worker's last check before it asks, and its place among those under way, at once:
                # no event comes between them (see below).
                with self.cond:
                    stop = real_check(failed)
                    self.deciding += not stop
                    return stop
            stop = real_check(failed)
            # Right after the pass's last check before it hands out another crop, another thread acts,
            # while no worker is between its own check and the CDN.
            if (not stop and not self.auto and sys._getframe(1).f_code.co_name == "_download_each_face_crop"
                    and self.inner.random() < 0.08):
                with self.cond:
                    if not self.cond.wait_for(lambda: not self.deciding, STEP_S):
                        self.hang("a worker on its way to the CDN")
                    self._act(self.inner.choice(EVENTS), "after the check")
            return stop
        srv._people_interrupted = check

    def _session_files(self) -> dict[str, bytes]:
        return {p.name: p.read_bytes() for p in (self.tmp / "account-session").iterdir() if p.is_file()}

    def _act(self, event: str, when: str) -> None:
        """``event``, from another thread, as the app or another worker would; returns once it is done."""
        if self.srv._retired or self.srv._stop_event.is_set():
            return  # this server is done with
        self.log.append(f"{event} {when}")
        srv = self.srv

        def run() -> None:
            if event == "pause":
                srv.handle_command({"cmd": "sync_stop"})
            elif event == "sign_out":
                self.successor = srv.handle_command({"cmd": "sign_out"})
            elif event == "replace":
                with srv._state_lock:
                    srv._api_guard = object()  # a newer sign-in's
                    srv._user_paused = True  # so that no sync follows by itself
            elif event == "shutdown":
                srv._stop_event.set()
            elif event == "throttle":  # another worker's GET was throttled
                srv._hold_face_crops(120)
        actor = threading.Thread(target=run, name="schedule-event")
        actor.start()
        actor.join(STEP_S)
        if actor.is_alive():
            self.hang(f"{event} {when}")
        self.halted = self.halted or event
        self.keeps = self.keeps and KEEPS[event]
        if event == "sign_out":
            self.files_at_sign_out = self.files()

    def _rpc(self, kind: str, _offset: int) -> None:
        if kind in ("people", "lookup") and not self.auto and self.inner.random() < 0.05:
            self._act(self.inner.choice(("pause", "sign_out", "replace", "shutdown")), f"at a {kind} request")

    # --- checks --------------------------------------------------------------------------
    def sql(self, query: str) -> list[tuple]:
        with contextlib.closing(sqlite3.connect(self.tmp / "catalog.db")) as conn:
            return conn.execute(query).fetchall()

    def files(self) -> dict[str, bytes]:
        faces = self.tmp / "cache/faces"
        return {p.name: p.read_bytes() for p in faces.rglob("*") if p.is_file()} if faces.exists() else {}

    def check(self, where: str) -> None:
        """Every invariant that holds whenever the sync's thread waits or has ended."""
        rows = {crop: (cached, checksum) for crop, cached, checksum in
                self.sql("SELECT crop_id, cached, checksum FROM face_crops")}
        files = self.files()
        by_name = {Path(face_crop_rel_path(c)).name: c for c in rows}
        problems = [f"partial file {n}" for n in files if n.startswith(PARTIAL_PREFIX)]
        for name, data in files.items():
            crop = by_name.get(name)
            if crop is None:
                if not name.startswith(PARTIAL_PREFIX):
                    problems.append(f"file {name} without its row")
                continue
            cached, checksum = rows[crop]
            current = data == self.zone.crop_file(crop, int(checksum.split(".")[1]))
            if cached and not current:
                problems.append(f"{crop} cached with another version's file")
            if not cached and current:
                problems.append(f"{crop} has its file but is not marked cached")
        for crop, (cached, _) in rows.items():
            if cached and Path(face_crop_rel_path(crop)).name not in files:
                problems.append(f"{crop} marked cached without its file")
        for crop, checksum in self.answered:
            if crop in rows and rows[crop] == (0, checksum):
                problems.append(f"{crop} came but was not kept")
        if self.peak > IN_FLIGHT:
            problems.append(f"{self.peak} GETs at once")
        if self.save_threads:
            problems.append(f"the account session was saved on {self.save_threads}")
        if self.session.cookies.get_dict() != {"ours": "1"} or self._session_files() != self.saved:
            problems.append("the account session changed")
        if not self.srv._retired and self.srv._failed_face_crops != self.failed:
            problems.append(f"failed {sorted(self.srv._failed_face_crops)}, expected {sorted(self.failed)}")
        if problems or self.violations:
            self.test.fail(f"seed {self.seed}, {where}: {problems + self.violations}\nschedule: {self.log}")

    def release(self) -> None:
        """Let every parked GET go and stop the server, so that a failed run leaves nothing behind."""
        with self.cond:
            for slot in self.parked:
                slot.answer, slot.answered = "drop", True
            self.parked.clear()
            self.auto = True
            self.cond.notify_all()
        self.srv._stop_event.set()
        thread = self.srv._sync_thread
        if thread is not None:
            thread.join(STEP_S)
        self.srv.shutdown()

    def hang(self, what: str) -> None:
        frames = sys._current_frames()
        stacks = "\n".join(f"--- {t.name}\n" + "".join(traceback.format_stack(frames[t.ident]))
                           for t in threading.enumerate() if t.ident in frames)
        message = f"seed {self.seed}: hung at {what}\nschedule: {self.log}\n{stacks}"
        with self.cond:  # also on the sync's thread, where the failure may be taken for a request's
            self.violations.append(message)
        self.test.fail(message)

    # --- driving -------------------------------------------------------------------------
    def _settle(self, thread: threading.Thread) -> bool:
        """Until the sync's thread waits for GETs that have all arrived (True), or it ended (False)."""
        deadline = time.monotonic() + STEP_S
        with self.cond:
            while not self._quiet():
                if not thread.is_alive():
                    return False
                if time.monotonic() > deadline:
                    break
                self.cond.wait(0.002)
            else:
                return True
        self.hang("a step")
        return False

    def _answer(self) -> None:
        if self.rng.random() < 0.1:
            self._act(self.rng.choice(EVENTS), "between answers")
        slot = sorted(self.parked, key=lambda s: (s.crop, s.hop))[self.rng.randrange(len(self.parked))]
        answer = self.rng.choices([a for _, a in ANSWERS], [w for w, _ in ANSWERS])[0]
        if answer == "redirect" and slot.hop:
            answer = None
        kind = _kind(answer)
        self.log.append(f"{slot.crop} {kind}")
        if self.keeps:
            if answer is None:
                self.answered.add((slot.crop, slot.checksum))
                self.failed.discard(slot.crop)
            elif kind.split()[0] in {str(f) for f in FAILS}:
                self.failed.add(slot.crop)
        if kind in THROTTLES:
            self.halted = self.halted or "throttle"
            self.throttled = True
        with self.cond:
            self.parked.remove(slot)
            slot.answer, slot.answered = answer, True
            self.cond.notify_all()

    def sync(self) -> None:
        """One sync_start, answered step by step until its thread ends; then what follows from it."""
        srv = self.srv
        self.log.append("sync")
        self.halted, self.keeps, self.throttled = None, True, False
        self.zone.fault_hook = self._rpc
        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
            srv.handle_command(START)
            thread = srv._sync_thread
            while self._settle(thread):
                self.check("waiting for GETs")
                self._answer()
            thread.join(STEP_S)
        self.zone.fault_hook = None
        if thread.is_alive():
            self.hang("the end of the sync")
        workers = [t.name for t in threading.enumerate() if t.name.startswith("chitra-faces")]
        if workers:
            self.hang(f"workers left: {workers}")
        self.check("after the sync")
        if srv._retired:  # signed out: nothing more arrived; sign in again
            if self.files() != self.files_at_sign_out:
                self.violations.append("a file arrived after signing out began")
            self.successor._do_auth_resume(APPLE_ID)
            self._serve(self.successor)
        elif srv._stop_event.is_set():  # shut down: start again
            srv.shutdown()
            self._serve(make_server(self.tmp, [self.zone])[0])
        else:
            if self.throttled and not srv._face_crops_held_until:
                self.violations.append("a throttle that holds nothing")
            if srv._face_crops_held_until > time.monotonic():
                # Within the wait, a sync asks for nothing of the people: no page and no crop.
                self.halted = "a throttle, within its wait"
                asked = len(self.zone.people_requests)
                with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
                    srv.handle_command(START)
                    srv._sync_thread.join(STEP_S)
                if len(self.zone.people_requests) != asked:
                    self.violations.append("people read within a throttle's wait")
                srv._face_crops_held_until = time.monotonic()  # the wait is over
        self.check("after what followed the sync")
        self.halted, self.keeps = None, True

    def change_people(self) -> None:
        """iCloud changes between syncs: a rename, a new crop, a new version, a deletion."""
        crops = sorted(c for c, r in self.zone.people.items() if r["recordType"] == "CPLFaceCrop")
        persons = sorted(set(self.zone.people) - set(crops))
        what = self.rng.choice(("rename", "new", "version", "delete", "none", "none"))
        self.log.append(f"iCloud: {what}")
        if what == "rename":
            self.zone.set_person(self.rng.choice(persons), f"Renamed {self.rng.randint(1, 99)}")
        elif what == "new":
            self.added += 1
            self.zone.set_crop(f"N{self.added:02d}", self.rng.choice(persons))
        elif what == "version" and crops:
            crop = self.rng.choice(crops)
            rev = int(self.zone.people[crop]["fields"]["resFaceCropFingerprint"]["value"].split(".")[1])
            self.zone.set_crop(crop, self.zone.people[crop]["fields"]["personRef"]["value"]["recordName"], rev=rev + 1)
        elif what == "delete" and len(crops) > 1:
            self.zone.delete_people(self.rng.choice(crops))

    def run(self) -> None:
        for _ in range(self.rng.randint(3, 7)):
            self.sync()
            self.change_people()
        # Then a clean ending: every GET answered with its file, after a change that has the crops
        # iCloud had no file for asked for again.
        self.auto = True
        self.srv._face_crops_held_until = 0.0
        self.zone.set_person("P1", "At the end")
        for _ in range(3):
            self.sync()
            if self.sql("SELECT people_backfilled FROM sync_zones WHERE zone_name = 'PrimarySync'") == [(1,)]:
                break
        self.check("at the end")

    def tables(self) -> dict[str, list[tuple]]:
        return {
            "people": self.sql("SELECT * FROM people ORDER BY person_id"),
            "face_crops": self.sql("SELECT * FROM face_crops ORDER BY crop_id"),
            "zone": self.sql("SELECT people_backfilled, people_sync_token FROM sync_zones WHERE zone_name = 'PrimarySync'"),
        }


class FaceCropScheduleTests(unittest.TestCase):
    def schedule(self, seed: int) -> Schedule:
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        run = Schedule(self, seed, Path(folder.name))
        return run

    def test_random_schedules_keep_every_invariant(self) -> None:
        for seed in SEEDS:
            with self.subTest(seed=seed):
                run = self.schedule(seed)
                try:
                    with patch.object(reading_mod, "wait", run._watched_wait):
                        run.run()
                finally:
                    run.release()  # also when it failed: the next seed starts with no thread of this one
                # Row for row and column for column what one crop at a time stores from the same iCloud.
                folder = tempfile.TemporaryDirectory()
                self.addCleanup(folder.cleanup)
                srv = make_server(Path(folder.name), [run.zone])[0]
                try:
                    with patch.object(reading_mod, "FACE_CROP_IN_FLIGHT", 1), \
                            patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
                        srv.handle_command(START)
                        srv._sync_thread.join(STEP_S)
                finally:
                    srv.shutdown()  # not at the end of all the seeds
                with contextlib.closing(sqlite3.connect(Path(folder.name) / "catalog.db")) as conn:
                    alone = {
                        "people": conn.execute("SELECT * FROM people ORDER BY person_id").fetchall(),
                        "face_crops": conn.execute("SELECT * FROM face_crops ORDER BY crop_id").fetchall(),
                        "zone": conn.execute("SELECT people_backfilled, people_sync_token FROM sync_zones"
                                             " WHERE zone_name = 'PrimarySync'").fetchall(),
                    }
                self.assertEqual(run.tables(), alone)
                self.assertEqual(run.files(), {Path(face_crop_rel_path(c)).name: run.zone.crop_file(c)
                                               for c, r in run.zone.people.items() if r["recordType"] == "CPLFaceCrop"})


if __name__ == "__main__":
    unittest.main()
