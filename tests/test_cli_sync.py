"""`chitra sync` and the sync that a read starts (#621): the real binary, `chitra-sync` and its server, with the fake
iCloud of sync/tests/fake_icloud. How long ago the last sync was is written into the catalog, never waited for."""
from __future__ import annotations

import contextlib
import fcntl
import json
import os
import select
import subprocess
import sys
import time
import unittest
from pathlib import Path
from typing import Any, Callable

SYNC_TESTS = Path(__file__).resolve().parent.parent / "sync/tests"
sys.path.insert(0, str(SYNC_TESTS))

from index_worker import Library  # noqa: E402
from test_after_close import WorkCase  # noqa: E402
from test_shared_server import GUARD_SEC, Client  # noqa: E402

from chitra_sync.db import LAST_SYNC_KEY  # noqa: E402

BINARY = os.environ.get("CHITRA_BINARY", "")
OLD, RECENT = 3600, 60  # on either side of the 5 minutes


@unittest.skipUnless(BINARY, "set CHITRA_BINARY to the built chitra")
class CliSyncTests(WorkCase):
    def setUp(self) -> None:
        super().setUp()
        # Where the commands look for them.
        self.data, self.cache = self.root / "share/chitra", self.root / "xdg-cache/chitra"
        self.data.parent.mkdir()
        self.db.parent.rename(self.data)
        self.sessions = self.sessions.rename(self.data / "icloud-session")
        self.cache.mkdir(parents=True)
        self.db = self.data / "catalog.db"
        sidecar = self.root / "chitra-sync"
        sidecar.write_text(f'#!/bin/sh\nexec "{sys.executable}" -m chitra_sync.cli "$@"\n')
        sidecar.chmod(0o755)
        (self.root / "no-battery").mkdir()
        self.env |= {"XDG_DATA_HOME": str(self.data.parent), "XDG_CACHE_HOME": str(self.cache.parent),
                     "XDG_CONFIG_HOME": str(self.root / "config"), "CHITRA_SYNC_BIN": str(sidecar),
                     "CHITRA_POWER_SUPPLIES": str(self.root / "no-battery"),
                     "CHITRA_SEARCH_INDEX": "manual",  # only the test about it lets an index run follow a sync
                     "CHITRA_INDEX_WORKER": f'"{sys.executable}" "{Path(__file__).with_name("index_worker.py")}"',
                     "CHITRA_INDEX_MODEL": "fake 1 4", "CHITRA_INDEX_FACE_MODEL": "fake-faces 4 0.9"}
        for name in ("CHITRA_OFFLINE", "CHITRA_BENCH", "DISPLAY", "WAYLAND_DISPLAY", "DBUS_SESSION_BUS_ADDRESS"):
            self.env.pop(name, None)
        self.env["DBUS_SESSION_BUS_ADDRESS"] = "unix:path=/nonexistent"
        # Every process the binary starts, also a detached one, has the writing end: once the test's own is
        # closed, the other one ends with the last of them. All but the server, which has its lock.
        self.ended, self.running = os.pipe()
        self.synced(ago=OLD)

    def app(self, **kwargs) -> Client:
        return super().app(cache=self.cache, **kwargs)

    def stop_everything(self) -> None:
        """Before the folder goes: nothing may work in it any more, however late it was started."""
        self.hold_sync.unlink(missing_ok=True)
        os.close(self.running)
        try:
            for client in self.clients:
                client.close()
            self.assertTrue(select.select([self.ended], [], [], GUARD_SEC)[0], f"still running: {self.still_running()}")
            # Nobody is left to start one. It lets go of its lock as its last step.
            self.wait_until(lambda: not self.is_held("chitra-sync.lock", fcntl.flock), "chitra-sync to end")
            for name in ("command-sync.lock", "index-after-close.lock"):
                self.assertFalse(self.is_held(name, fcntl.lockf), name)
        finally:
            os.close(self.ended)
            super().stop_everything()

    def still_running(self) -> list[str]:
        found, pipe = [], os.readlink(f"/proc/self/fd/{self.ended}")
        for process in Path("/proc").glob("[0-9]*"):
            with contextlib.suppress(OSError):  # another user's, or gone
                if process.name != str(os.getpid()) and any(os.readlink(fd) == pipe for fd in (process / "fd").iterdir()):
                    found.append((process / "cmdline").read_text().replace("\0", " "))
        return found

    def is_held(self, name: str, lock: Callable[[Any, int], None]) -> bool:
        try:
            with (self.data / name).open("r+") as file:
                lock(file, fcntl.LOCK_EX | fcntl.LOCK_NB)
            return False
        except FileNotFoundError:
            return False
        except BlockingIOError:
            return True

    def synced(self, *, ago: float) -> None:
        self.change("UPDATE sync_zones SET last_sync_epoch_ms = ? WHERE zone_name = ?",
                    int((time.time() - ago) * 1000), LAST_SYNC_KEY)

    def run_cli(self, *args: str, **env: str) -> subprocess.CompletedProcess:
        return subprocess.run([BINARY, *args], env=self.env | env, capture_output=True, text=True, timeout=GUARD_SEC,
                              pass_fds=(self.running,))

    def read(self, *args: str, **env: str) -> dict:
        """What a command answers, as JSON."""
        run = self.run_cli(*(args or ("search", "--from", "2000-01-01")), "--json", **env)
        self.assertEqual(run.returncode, 0, run.stderr)
        return json.loads(run.stdout)

    def ids(self) -> set[str]:
        return {asset["id"] for asset in self.read("search", "--limit", "500")["assets"]}

    @property
    def lock(self) -> Path:
        return self.data / "command-sync.lock"

    def helper_ends(self) -> None:
        self.wait_until(lambda: not self.lock_is_held(), "`chitra sync` to end")

    def all_end(self) -> None:
        self.helper_ends()
        for server in self.servers():
            self.assert_gone(server)

    def forget_last_attempt(self) -> None:
        os.utime(self.lock, (time.time() - OLD,) * 2)

    def one_sync(self) -> None:
        """Wait for the only sync there was, and for all it started to be gone."""
        self.wait_journal("sync", "incremental")
        self.all_end()
        self.assertEqual(self.journal("sync"), ["incremental"])

    # --- A read ------------------------------------------------------------------------------

    def test_a_read_of_an_old_catalog_starts_one_sync_and_does_not_wait(self) -> None:
        self.hold_sync.write_text("changes")
        first = self.read()
        self.assertEqual((first["total"], first["catalog"]["sync"]), (120, "started"))
        self.wait_until(lambda: self.journal("request"), "the sync's request")
        for command in (("search",), ("albums",), ("people",), ("stats", "--by", "kind"), ("info", self.a)):
            self.assertEqual(self.read(*command)["catalog"], {**first["catalog"], "sync": "running"}, command)
        self.hold_sync.unlink()
        self.one_sync()
        after = self.read()
        self.assertEqual((after["total"], after["catalog"]["sync"]), (123, "current"))
        self.assertGreater(after["catalog"]["synced_at"], first["catalog"]["synced_at"])
        self.assertEqual(self.journal("sync"), ["incremental"])

    def test_reads_at_the_same_time_make_one_sync(self) -> None:
        self.hold_sync.write_text("changes")
        runs = [subprocess.Popen([BINARY, "albums", "--json"], env=self.env, stdout=subprocess.PIPE,
                                 pass_fds=(self.running,)) for _ in range(4)]
        for run in runs:
            self.assertIn(json.loads(run.communicate(timeout=GUARD_SEC)[0])["catalog"]["sync"], ("started", "running"))
        self.wait_until(lambda: self.journal("request"), "the sync's request")
        self.hold_sync.unlink()
        self.one_sync()

    def test_a_read_within_the_interval_starts_none(self) -> None:
        self.synced(ago=RECENT)
        self.assertEqual(self.read()["catalog"]["sync"], "current")
        self.assertFalse(self.lock.exists())
        self.assertEqual(self.run_cli("albums").stderr, "")

    def tools(self, *calls: tuple[str, dict]) -> list[dict]:
        """The results of these tools, one after the other in one MCP server."""
        lines = [json.dumps({"jsonrpc": "2.0", "id": n, "method": method, "params": params}) for n, (method, params) in
                 enumerate([("initialize", {"protocolVersion": "2025-11-25"}),
                            *(("tools/call", {"name": name, "arguments": arguments}) for name, arguments in calls)])]
        run = subprocess.run([BINARY, "mcp", "--read-only"], env=self.env, input="\n".join(lines) + "\n",
                             capture_output=True, text=True, timeout=GUARD_SEC, pass_fds=(self.running,))
        return [json.loads(line)["result"]["structuredContent"] for line in run.stdout.splitlines()[1:]]

    def test_an_mcp_tool_answers_with_it_too(self) -> None:
        self.synced(ago=RECENT)
        albums, got, synced = self.tools(("albums", {}), ("get", {"ids": ["none"], "size": "thumb"}), ("sync", {}))
        for answer in (albums, got):
            self.assertEqual(answer["catalog"]["sync"], "current")
        self.assertEqual(synced["outcome"], "recent")
        self.assertEqual(self.journal("server"), [])  # which would have Apple check the session first

    # --- `chitra sync` -------------------------------------------------------------------------

    def test_sync_waits_and_the_next_read_finds_the_new_photos(self) -> None:
        before = self.ids_without_a_sync()
        result = self.read("sync")
        self.assertEqual((result["outcome"], result["changed"], result["deleted"]), ("synced", 3, 0))
        self.assertEqual(self.read()["catalog"], {"synced_at": result["synced_at"], "sync": "current"})
        new = self.ids() - before
        self.assertEqual(len(new), 3)
        self.assertEqual(self.read("info", *new)["catalog"]["sync"], "current")
        self.assertEqual(self.read("sync")["outcome"], "recent")
        self.assertEqual(self.journal("sync"), ["incremental"])

    def ids_without_a_sync(self) -> set[str]:
        self.synced(ago=RECENT)
        ids = self.ids()
        self.synced(ago=OLD)
        return ids

    def test_one_that_still_reads_is_waited_for_however_recent_the_last(self) -> None:
        self.synced(ago=RECENT)
        self.syncing()
        run = subprocess.Popen([BINARY, "sync", "--json"], env=self.env, stdout=subprocess.PIPE, pass_fds=(self.running,))
        self.wait_until(lambda: self.journal("guest_sync"), "it to join")
        self.hold_sync.unlink()
        self.assertEqual(json.loads(run.communicate(timeout=GUARD_SEC)[0])["outcome"], "synced")

    def test_a_server_that_fails_at_the_request_is_not_waited_for(self) -> None:
        (self.root / "break_command").touch()
        result = json.loads(self.run_cli("sync", "--json").stdout)
        self.assertEqual((result["outcome"], result["message"]), ("failed", "sync_start failed: RuntimeError"))

    def test_a_sync_that_finds_nothing_counts(self) -> None:
        self.zone()
        before = self.read("albums", CHITRA_OFFLINE="1")["catalog"]
        run = self.run_cli("sync")
        self.assertEqual((run.returncode, run.stdout), (0, "Up to date: nothing new in iCloud.\n"), run.stderr)
        after = self.read()["catalog"]
        self.assertEqual(after["sync"], "current")
        self.assertGreater(after["synced_at"], before["synced_at"])

    def test_one_that_takes_too_long_goes_on_without_whoever_asked(self) -> None:
        self.hold_sync.write_text("changes")
        result = self.read("sync", "--timeout", "1")
        self.assertEqual((result["outcome"], result["changed"]), ("running", 0))
        self.wait_until(self.lock_is_held, "the one in the background")
        self.hold_sync.unlink()
        self.all_end()
        self.assertEqual(self.count(), 123)
        # The same sync: whoever waited left it only once the other had asked for it.
        self.assertEqual((len(self.journal("server")), self.journal("sync")), (1, ["incremental"]))

    def test_a_helper_that_was_not_heard_of_is_no_hand_over(self) -> None:
        self.hold_sync.write_text("changes")
        hold = self.root / "hold_command"
        hold.touch()
        try:
            run = self.run_cli("sync", "--timeout", "2", "--json")
        finally:
            hold.unlink()
        self.assertEqual((run.returncode, json.loads(run.stdout)["outcome"]), (1, "failed"))

    def test_one_that_a_read_started_too_late_does_nothing(self) -> None:
        for reason in ("another runs", "one has just failed"):
            with self.subTest(reason), self.lock.open("w") as lock:
                if reason == "another runs":
                    fcntl.lockf(lock, fcntl.LOCK_EX)
                else:
                    lock.write("failed")
                    lock.flush()
                self.assertEqual(self.run_cli("sync", "--for-read").returncode, 0)
                self.assertEqual(self.journal("server"), [])
        self.forget_last_attempt()
        self.assertEqual(self.run_cli("sync", "--for-read").returncode, 0)
        self.assertEqual(self.journal("sync"), ["incremental"])

    def lock_is_held(self) -> bool:
        return self.is_held(self.lock.name, fcntl.lockf)

    # --- None ----------------------------------------------------------------------------------

    def test_a_refused_session_is_asked_once(self) -> None:
        (self.root / "refuse").touch()
        self.assertEqual(self.read()["catalog"]["sync"], "started")
        self.one_sync()
        asked = {what: self.journal(what) for what in ("server", "session", "libraries", "request", "download", "link")}
        self.forget_last_attempt()  # which alone would hold another one back
        self.assertEqual(self.read()["catalog"]["sync"], "sign_in")
        run = self.run_cli("sync", "--json")
        self.assertEqual((run.returncode, json.loads(run.stdout)["outcome"]), (1, "sign_in"))
        self.assertIn("open Chitra", self.run_cli("albums").stderr)
        self.cache_thumbnail(self.b, b"here")
        export = "export", "--to", str(self.root / "out"), "--json"
        run = self.run_cli(*export, "--size", "original", self.a)
        self.assertIn("sign-in has expired", json.loads(run.stdout)["missing"][0]["reason"])
        self.assertEqual(len(json.loads(self.run_cli(*export, self.b).stdout)["exported"]), 1)
        # Not cached: a photo to download, and a video, whose link is asked for first.
        video, = self.rows("SELECT asset_id FROM assets JOIN masters USING (source_id, master_id) WHERE item_type = 'video' LIMIT 1")[0]
        get = "get", {"ids": [self.a, video], "size": "original"}
        got, = self.tools(get)
        self.assertEqual([("sign-in has expired" in m["reason"]) for m in got["missing"]], [True, True])
        self.assertEqual({what: self.journal(what) for what in asked}, asked)

        (self.root / "refuse").unlink()
        self.app().sign_in().end()
        self.assertEqual(self.read("sync")["outcome"], "synced")
        self.tools(get)
        self.assertEqual((self.journal("link"), sorted(self.journal("download"))), ([video], sorted([self.a, video])))

    def test_an_attempt_that_fails_is_not_repeated_at_once(self) -> None:
        (self.root / "break_sync").touch()
        self.assertEqual(self.read()["catalog"]["sync"], "started")
        self.one_sync()
        self.assertEqual(self.read()["catalog"]["sync"], "failed")
        self.assertEqual(self.journal("sync"), ["incremental"])
        run = self.run_cli("sync")  # the user, or an agent that insists
        self.assertEqual(run.returncode, 1)
        self.assertIn("out of order", run.stderr)
        (self.root / "break_sync").unlink()
        self.forget_last_attempt()
        self.assertEqual(self.read()["catalog"]["sync"], "started")
        self.wait_until(lambda: self.count() == 123, "the sync")

    def test_offline_paused_or_being_removed(self) -> None:
        (self.data / "settings.ini").write_text("[icloud]\nsync_paused=true\n")
        for reason, env, text in (("offline", {"CHITRA_OFFLINE": "1"}, "CHITRA_OFFLINE is set"),
                                  ("paused", {}, "paused in Chitra"), ("removing", {}, "being removed")):
            with self.subTest(reason):
                if reason == "removing":
                    (self.data / "library-removal").touch()
                self.assertEqual(self.read(**env)["catalog"]["sync"], reason)
                self.assertRegex(self.run_cli("albums", **env).stderr,
                                 rf"^chitra: last synced with iCloud 60 minutes ago; .*{text}.*\n$")
                run = self.run_cli("sync", "--json", **env)
                self.assertEqual((run.returncode, json.loads(run.stdout)["outcome"]), (1, reason))
        self.assertEqual(self.journal("server"), [])
        self.assertFalse(self.lock.exists())

    def test_status_tells_the_schedule_without_asking_systemd(self) -> None:
        units = self.root / "config/systemd/user"
        units.mkdir(parents=True)
        self.env["CHITRA_SYSTEMCTL"] = "/usr/bin/false"
        line = "Catches up every day while closed (icloud.catch_up).\n"
        for setting, timer, told in (("off", "", "off"), ("daily", "", "off"), ("off", "daily", "off"), ("daily", "daily", "daily")):
            with self.subTest(setting=setting, timer=timer):
                (units / "chitra-catch-up.timer").write_text(f"[Timer]\nOnCalendar={timer}\n")
                self.assertEqual(self.read("status", CHITRA_CATCH_UP=setting)["catch_up"], told)
                self.assertEqual(line in self.run_cli("status", CHITRA_CATCH_UP=setting).stdout, told != "off")

    # --- The index -----------------------------------------------------------------------------

    def cache_thumbnail(self, asset: str, image: bytes) -> None:
        library = Library.__new__(Library)  # of the catalog and cache that are here
        library.catalog, library.cache = self.db, self.cache
        (checksum,), = self.rows("SELECT m.thumb_checksum FROM assets a JOIN masters m USING (source_id, master_id) "
                                 f"WHERE a.asset_id = '{asset}'")
        library.cache_image(checksum or f"icloud|{asset}", "thumb", image)

    def index_with_one_photo(self) -> None:
        """What the user has: an index of the only photo with an image here."""
        self.cache_thumbnail(self.a, b"1 0 0 0")
        run = self.run_cli("index", CHITRA_OFFLINE="1")
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

    def test_a_search_of_the_index_says_how_many_photos_it_lacks(self) -> None:
        self.index_with_one_photo()
        self.synced(ago=RECENT)
        for search in (["--like", self.a], ["--text", "1 0 0 0"]):
            with self.subTest(search):
                run = self.run_cli("search", *search, "--json")
                self.assertEqual(json.loads(run.stdout)["catalog"]["not_indexed"], 119, run.stderr)
                self.assertIn("119 photos are not looked at for search yet", run.stderr)
        for search in ((), ("search", "--ocr", "word"), ("search", "--like", self.a, "--ocr", "word"), ("people", "--photos")):
            with self.subTest(search):  # text and faces come after that
                self.assertNotIn("not_indexed", self.read(*search)["catalog"])
        # One that a sync adds counts at once; one that has an image, once it was looked at.
        self.change("INSERT INTO assets (source_id, asset_id, zone_name) VALUES ('icloud', 'new', 'PrimarySync')")
        self.assertEqual(self.read("search", "--like", self.a)["catalog"]["not_indexed"], 120)
        self.cache_thumbnail(self.b, b"0 1 0 0")
        self.assertEqual(self.run_cli("index", CHITRA_OFFLINE="1").returncode, 0)
        self.assertEqual(self.read("search", "--like", self.a)["catalog"]["not_indexed"], 119)
        self.change("DELETE FROM assets WHERE asset_id NOT IN (?, ?)", self.a, self.b)
        self.assertEqual(self.run_cli("index", CHITRA_OFFLINE="1").returncode, 0)
        self.assertEqual(self.run_cli("search", "--like", self.a).stderr, "")

    def test_the_index_catches_up_after_a_sync(self) -> None:
        self.env["CHITRA_SEARCH_INDEX"] = "auto"
        self.index_with_one_photo()
        self.cache_thumbnail(self.b, b"0 1 0 0")
        done = self.data / "index-after-close.log"
        self.read("sync")
        self.assertFalse(done.exists())  # not before the window told what that downloads
        (self.data / "settings.ini").write_text("[index]\nintroduced=true\n")
        self.synced(ago=OLD)
        self.read("sync")
        self.assertTrue(done.exists())
        self.wait_until(lambda: not self.is_held("index-after-close.lock", fcntl.lockf), "the index run to end")
        # One that goes on for another, whose sync ended just before it asked.
        done.unlink()
        self.cache_thumbnail(self.c, b"0 0 1 0")
        self.assertEqual(self.read("sync", "--go-on")["outcome"], "recent")
        self.assertTrue(done.exists())
        self.wait_until(lambda: not self.is_held("index-after-close.lock", fcntl.lockf), "the index run to end")
        self.synced(ago=RECENT)
        self.assertEqual({a["id"] for a in self.read("search", "--text", "1 0 0 0")["assets"]}, {self.a, self.b, self.c})


if __name__ == "__main__":
    unittest.main()
