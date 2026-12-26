"""The sync server's part of the recording (recording.py, src/recorder.h): what a sync, a retried
request, a skipped record, a download and an uncaught exception leave in it, that nothing is set
up while it is off, and that no sign-in secret reaches it."""

from __future__ import annotations

import json
import os
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from typing import Any
from unittest.mock import patch

import requests
from fake_cloudkit import FakeTransport, FakeZone, real_session
from pyicloud.common.cloudkit.models import CKZoneIDReq
from pyicloud.services.photos.client import PhotosCloudKitClient
from scale_harness import make_server
from test_accounts import ALICE, AccountTestCase

from chitra_sync import recording, writes
from chitra_sync import server as S

JSON = {"Content-Type": "application/json"}


class RecordingCase(unittest.TestCase):
    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.tmp = Path(folder.name)
        self.dir = self.tmp / "recording"
        env = patch.dict(os.environ, {"CHITRA_RECORD_DIR": str(self.dir)})
        env.start()
        self.addCleanup(env.stop)
        self.addCleanup(recording._reset_for_test)

    def lines(self) -> list[dict[str, Any]]:
        recording.flush_now()
        out = []
        for path in sorted(self.dir.glob("*.jsonl")):
            out += [json.loads(line) for line in path.read_text().splitlines()]
        return out

    def of(self, ev: str, **fields: Any) -> list[dict[str, Any]]:
        return [e for e in self.lines() if e["ev"] == ev and all(e.get(k) == v for k, v in fields.items())]


class OffTests(RecordingCase):
    def test_nothing_is_set_up_or_written_while_off(self) -> None:
        send, hooks = requests.Session.send, (sys.excepthook, threading.excepthook)
        zone = FakeZone(count=150)
        srv, _, _ = make_server(self.tmp, [zone])
        self.addCleanup(srv.shutdown)
        srv.handle_command({"cmd": "hello", "id": 1, "record": False})
        srv._run_sync("incremental")
        srv._downloader.download_one(zone.asset_name(3), "thumb")
        self.assertFalse(recording.on)
        self.assertFalse(self.dir.exists())
        self.assertNotIn("chitra-recording", [t.name for t in threading.enumerate()])
        self.assertIs(requests.Session.send, send)
        self.assertEqual((sys.excepthook, threading.excepthook), hooks)
        self.assertEqual(recording.clock(), 0)


class HelloTests(RecordingCase):
    def server(self) -> S.SyncServer:
        srv, _, _ = make_server(self.tmp, [FakeZone(count=10)])
        self.addCleanup(srv.shutdown)
        return srv

    def test_the_apps_hello_turns_it_on_and_nothing_turns_it_off(self) -> None:
        srv = self.server()
        srv.handle_command({"cmd": "hello", "id": 1, "record": True})
        self.assertTrue(recording.on)
        srv.handle_command({"cmd": "hello", "id": 2, "record": False})
        self.assertTrue(recording.on)
        (session,) = self.of("session")
        self.assertEqual((session["proc"], session["pid"], session["t"]), ("sync", os.getpid(), 0))
        self.assertFalse(session["installed"])  # a checkout
        self.assertRegex(session["s"], "^[0-9a-f]{8}$")
        self.assertEqual(len(self.of("server", what="start")), 1)

    def test_a_guests_hello_turns_it_on_too(self) -> None:
        srv = self.server()
        srv.handle_command({"cmd": "hello", "id": 1, "record": True}, client="guest")
        self.assertTrue(recording.on)

    def test_a_hello_without_it_leaves_it_off(self) -> None:
        srv = self.server()
        srv.handle_command({"cmd": "hello", "id": 1})
        srv.handle_command({"cmd": "hello", "id": 1, "record": "yes"}, client="guest")
        self.assertFalse(recording.on)

    def test_the_commit_comes_from_the_starter(self) -> None:
        with patch.dict(os.environ, {"CHITRA_COMMIT": "abc1234"}):
            recording.start()
        self.assertEqual(self.of("session")[0]["commit"], "abc1234")


class SyncTests(RecordingCase):
    def test_a_sync_records_its_run_each_zones_time_a_skipped_record_and_a_failed_download(self) -> None:
        fast, slow = FakeZone(count=120), FakeZone("SharedSync-1", count=250, prefix="s-", rpc_latency=0.05)
        bad = fast.asset_name(5)
        parse = S._asset_to_row

        def broken(asset: Any, zone_name: str, **kwargs: Any) -> Any:
            if getattr(asset, "asset_id", None) == bad:
                raise ValueError("no assetDate")
            return parse(asset, zone_name, **kwargs)

        srv, _, _ = make_server(self.tmp, [fast, slow])
        self.addCleanup(srv.shutdown)
        srv.handle_command({"cmd": "hello", "id": 1, "record": True})
        with patch.object(S, "_asset_to_row", broken), patch.object(S, "EAGER_THUMB_PREFETCH", 0):
            srv._run_sync("incremental")

        start, end = self.of("run", phase="start"), self.of("run", phase="end")
        self.assertEqual([(e["mode"], e["why"]) for e in start], [("incremental", "app")])
        (end,) = end
        self.assertEqual((end["outcome"], end["changed"], end["skipped"]), ("done", 369, 1))
        self.assertEqual(end["seen"], sum(e["seen"] for e in self.of("zone")))
        crawls = {e["zone"]: e for e in self.of("zone", how="crawl")}
        # The records the pages held: the fake's overlap one, as iCloud's may.
        self.assertGreaterEqual(crawls["PrimarySync"]["seen"], 120)
        self.assertGreaterEqual(crawls["SharedSync-1"]["seen"], 250)
        self.assertGreaterEqual(crawls["SharedSync-1"]["ms"], 3 * 50)  # three pages, 50 ms each
        self.assertLess(crawls["PrimarySync"]["ms"], crawls["SharedSync-1"]["ms"])
        (skipped,) = self.of("skipped")
        self.assertEqual((skipped["type"], skipped["reason"], skipped["n"], skipped["examples"], skipped["text"]),
                         ("CPLAsset", "ValueError", 1, [bad], "no assetDate"))
        self.assertTrue(self.of("write"))
        self.assertTrue(all(e["rows"] > 0 and e["wait_ms"] >= 0 for e in self.of("write")))

        # A download that fails, and one that works.
        def refuse(asset: Any, version: str) -> None:
            if asset.asset_id == fast.asset_name(7):
                raise OSError("connection reset")

        fast.download_hook = refuse
        srv._downloader.queue_fetches(tier="thumb", asset_ids=[fast.asset_name(9)], priority=0)
        srv._downloader.download_one(fast.asset_name(7), "thumb")
        srv._downloader.download_one(fast.asset_name(8), "thumb")
        downloads = {e["outcome"]: e for e in self.of("download", tier="thumb")}
        self.assertEqual(downloads["failed"]["attempt"], 2)  # it asked iCloud for a fresh link first
        self.assertTrue(downloads["failed"]["refetched"])
        self.assertEqual((downloads["ok"]["attempt"], downloads["ok"]["refetched"]), (1, False))
        self.assertGreater(downloads["ok"]["bytes"], 0)
        self.assertGreaterEqual(self.of("download_queue", tier="thumb")[0]["depth"], 1)

    def test_the_end_of_a_run_has_its_lines_written(self) -> None:
        srv, _, _ = make_server(self.tmp, [FakeZone(count=30)])
        self.addCleanup(srv.shutdown)
        with patch.object(recording, "FLUSH_AFTER_SEC", 3600.0):  # only the run's end writes them
            srv.handle_command({"cmd": "hello", "id": 1, "record": True})
            srv._run_sync("incremental")

            def written() -> list[dict[str, Any]]:
                return [e for path in self.dir.glob("*.jsonl") for e in map(json.loads, path.read_text().splitlines())
                        if e["ev"] == "run" and e["phase"] == "end"]

            deadline = time.monotonic() + 10
            while not written() and time.monotonic() < deadline:
                time.sleep(0.01)
            self.assertEqual(len(written()), 1)


class RequestTests(RecordingCase):
    def test_a_request_cloudkit_was_too_busy_for_is_sent_again_and_both_are_recorded(self) -> None:
        busy = json.dumps({"serverErrorCode": "TRY_AGAIN_LATER", "reason": "busy"}).encode()
        transport = FakeTransport((409, busy, JSON), (200, json.dumps({"records": []}).encode(), JSON))
        client = PhotosCloudKitClient(base_url="https://ck.invalid/private",
                                      session=real_session(str(self.tmp), transport), base_params={})
        recording.start()
        with patch.object(writes, "BUSY_BACKOFF_S", (0.02, 0.02, 0.02)):
            writes._while_busy(lambda: client.lookup(record_names=["A"], zone_id=CKZoneIDReq(zoneName="PrimarySync")),
                               lambda code: None)
        first, second = self.of("request", endpoint="records/lookup")
        self.assertEqual((first["status"], first["zone"], first.get("attempt")), (409, "PrimarySync", None))
        self.assertEqual((second["status"], second["attempt"], second["backoff_ms"]), (200, 2, 20.0))
        self.assertGreater(second["bytes"], 0)

    def test_a_request_that_fails_records_why(self) -> None:
        # requests names the URL it couldn't reach, with its query: free text goes through redact.py.
        transport = FakeTransport(requests.ConnectionError(
            "network is down: https://p01-ckdatabasews.icloud.com/database/changes/zone?dsid=4242424&"
            "session_token=SECRET-TOKEN-9 for someone@example.com"))
        session = real_session(str(self.tmp), transport)
        recording.start()
        with self.assertRaises(Exception):
            session.post("https://p01-ckdatabasews.icloud.com/database/1/x/production/private/changes/zone?dsid=1",
                         data='{"zones":[{"zoneID":{"zoneName":"SharedSync-1"}}]}')
        (line,) = self.of("request")
        self.assertEqual((line["endpoint"], line["zone"]), ("changes/zone", "SharedSync-1"))
        self.assertIn("network is down", line["error"])
        text = json.dumps(line)
        for secret in ("dsid", "4242424", "SECRET-TOKEN", "someone@example.com"):
            self.assertNotIn(secret, text)

    def test_a_file_on_icloud_s_servers_is_named_by_its_kind_only(self) -> None:
        self.assertEqual(recording._endpoint("https://cvws.icloud-content.com/B/AbCd/secret-path?o=1"), "asset")


class ExceptionTests(RecordingCase):
    def test_an_uncaught_exception_in_a_thread_leaves_its_traceback(self) -> None:
        recording.start()
        heard: list[str] = []
        with patch.object(recording, "_prev_hooks", (sys.excepthook, lambda args: heard.append(args.thread.name))):
            def fail() -> None:
                raise RuntimeError("boom in a worker")

            worker = threading.Thread(target=fail, name="chitra-test-worker")
            worker.start()
            worker.join()
        (line,) = self.of("exception")
        self.assertEqual((line["type"], line["where"]), ("RuntimeError", "chitra-test-worker"))
        self.assertIn("Traceback", line["text"])
        self.assertIn("boom in a worker", line["text"])
        self.assertEqual(heard, ["chitra-test-worker"])  # the hook before it still hears it

    def test_work_that_waits_without_moving_is_a_stall_said_once(self) -> None:
        moved, pending = [0], [True]
        with patch.object(recording, "STALL_SEC", 0.2):
            recording.start()
            recording.watch("downloads", lambda: pending[0], lambda: moved[0])
            deadline = time.monotonic() + 10
            while not self.of("stall") and time.monotonic() < deadline:
                time.sleep(0.02)
            (stall,) = self.of("stall")
            self.assertEqual(stall["what"], "downloads")
            self.assertGreaterEqual(stall["waited_s"], 0.2)
            moved[0] += 1  # it moves again, then nothing waits: no more stalls
            pending[0] = False
            recording.flush()
        self.assertEqual(len(self.of("stall")), 1)

    def test_fields_never_take_the_place_of_the_kind_session_or_time(self) -> None:
        recording.start()
        recording.event("stall", s=60, t=-1)
        session = self.of("session")[0]["s"]
        (line,) = [e for e in self.lines() if e["ev"] == "stall"]
        self.assertEqual(line["s"], session)
        self.assertGreaterEqual(line["t"], 0)

    def test_stop_writes_quit(self) -> None:
        recording.start()
        recording.stop()
        self.assertEqual(self.lines()[-1]["ev"], "quit")


class SecretTests(AccountTestCase):
    """A sign-in with recording on: Apple's token and cookie, the password and the Apple ID never reach it."""

    def test_no_sign_in_secret_is_recorded(self) -> None:
        folder = self.root / "recording"
        env = patch.dict(os.environ, {"CHITRA_RECORD_DIR": str(folder)})
        env.start()
        self.addCleanup(env.stop)
        self.addCleanup(recording._reset_for_test)
        password = "PASSWORD-correct-horse-7"
        self.send("hello", id=1, record=True)
        self.apple.wrong_password = True
        self.srv._do_auth_login(ALICE, password + "x")
        self.apple.wrong_password = False
        self.srv._do_auth_login(ALICE, password)
        self.assertEqual(self.auth_states()[-1], "authenticated")
        self.sync()
        recording.flush_now()
        text = "".join(path.read_text() for path in folder.glob("*.jsonl"))
        lines = [json.loads(line) for line in text.splitlines()]
        self.assertIn("signin/complete", [e.get("endpoint") for e in lines if e["ev"] == "request"])
        self.assertTrue([e for e in lines if e["ev"] == "run"])
        for secret in ("SECRET-TOKEN", "SECRET-COOKIE", password, ALICE):
            self.assertNotIn(secret, text)


if __name__ == "__main__":
    unittest.main()
