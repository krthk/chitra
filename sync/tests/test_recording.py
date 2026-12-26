"""The sync server's part of the recording (recording.py, src/recorder.h): what a sync, a retried
request, a skipped record, a download and an uncaught exception leave in it, that nothing is set
up while it is off, and that no sign-in secret reaches it."""

from __future__ import annotations

import contextlib
import datetime
import fcntl
import json
import os
import sqlite3
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from typing import Any
from unittest.mock import patch

import requests
from fake_cloudkit import Fault, FakeTransport, FakeZone, real_session
from pyicloud.common.cloudkit.models import CKZoneIDReq
from pyicloud.services.photos.client import PhotosCloudKitClient
from scale_harness import make_server
from test_accounts import ALICE, AccountTestCase

from chitra_sync import recording, writes
from chitra_sync import reading as reading_mod
from chitra_sync import server as S
from chitra_sync.redact import redact_text

JSON = {"Content-Type": "application/json"}
CLOUDKIT = "https://p01-ckdatabasews.icloud.com/database/1/com.apple.photos.cloud/production/private"
# How urllib3 names a request it gave up on: the URL relative to its host, signed path and query.
URLLIB3_ERROR = ("HTTPSConnectionPool(host='p12-sharedstreams.icloud.com', port=443): Max retries exceeded with "
                 "url: /B/AbCdSIGNED-PART/IMG_0042.jpg?o=SIGNED-QUERY&e=1 (Caused by NewConnectionError('down'))")


def wait_for(test: unittest.TestCase, what: Any, why: str, guard: float = 10.0) -> Any:
    deadline = time.monotonic() + guard
    while not (found := what()) and time.monotonic() < deadline:
        time.sleep(0.01)
    test.assertTrue(found, why)
    return found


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
        parse = reading_mod._asset_to_row

        def broken(asset: Any, zone_name: str, **kwargs: Any) -> Any:
            if getattr(asset, "asset_id", None) == bad:
                raise ValueError("no assetDate")
            return parse(asset, zone_name, **kwargs)

        srv, _, _ = make_server(self.tmp, [fast, slow])
        self.addCleanup(srv.shutdown)
        srv.handle_command({"cmd": "hello", "id": 1, "record": True})
        with patch.object(reading_mod, "_asset_to_row", broken), patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):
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

            def written() -> list[dict[str, Any]]:  # whole lines only: the writer may be in the middle of one
                return [e for path in self.dir.glob("*.jsonl")
                        for e in map(json.loads, path.read_text().rpartition("\n")[0].splitlines())
                        if e["ev"] == "run" and e["phase"] == "end"]

            deadline = time.monotonic() + 10
            while not written() and time.monotonic() < deadline:
                time.sleep(0.01)
            self.assertEqual(len(written()), 1)


    def test_a_retried_download_begun_before_recording_leaves_no_try_to_the_next(self) -> None:
        zone = FakeZone(count=30)
        srv, _, _ = make_server(self.tmp, [zone])
        self.addCleanup(srv.shutdown)
        with patch.object(reading_mod, "EAGER_THUMB_PREFETCH", 0):  # no downloads but these
            srv._run_sync("incremental")
        here, refused = zone.asset_name(8), zone.asset_name(7)
        srv._downloader.download_one(here, "thumb")  # on disk from now on

        def start_now_and_refuse(asset: Any, version: str) -> None:
            if not recording.on:
                srv.handle_command({"cmd": "hello", "id": 1, "record": True})
            raise OSError("connection reset")

        zone.download_hook = start_now_and_refuse
        srv._downloader.download_one(refused, "thumb")  # untimed, but its second try was said
        zone.download_hook = None
        srv._downloader.download_one(here, "thumb")
        (on_disk,) = self.of("download", tier="thumb")
        self.assertEqual((on_disk["outcome"], on_disk["attempt"], on_disk["refetched"]), ("on_disk", 1, False))


class RequestTests(RecordingCase):
    def test_a_request_cloudkit_was_too_busy_for_is_sent_again_and_both_are_recorded(self) -> None:
        busy = json.dumps({"serverErrorCode": "TRY_AGAIN_LATER", "reason": "busy"}).encode()
        transport = FakeTransport((409, busy, JSON), (200, json.dumps({"records": []}).encode(), JSON))
        client = PhotosCloudKitClient(base_url=CLOUDKIT, session=real_session(str(self.tmp), transport), base_params={})
        recording.start()
        with patch.object(writes, "BUSY_BACKOFF_S", (0.02, 0.02, 0.02)):
            writes._while_busy(lambda: client.lookup(record_names=["A"], zone_id=CKZoneIDReq(zoneName="PrimarySync")),
                               lambda code: None)
        first, second = self.of("request", endpoint="records/lookup")
        self.assertEqual((first["status"], first["zone"], first.get("attempt")), (409, "PrimarySync", None))
        self.assertEqual((second["status"], second["attempt"], second["backoff_ms"]), (200, 2, 20.0))
        self.assertGreater(second["bytes"], 0)

    def test_a_session_guarded_before_recording_starts_is_recorded(self) -> None:
        # The server guards a session when it signs in; a client may turn recording on afterwards.
        from chitra_sync.sessionguard import SessionGuard
        transport = FakeTransport((200, json.dumps({"records": []}).encode(), JSON))
        session = real_session(str(self.tmp), transport)
        SessionGuard(SimpleNamespace(session=session))
        recording.start()
        session.post(CLOUDKIT + "/records/query", data="{}")
        (line,) = self.of("request")
        self.assertEqual((line["endpoint"], line["status"]), ("records/query", 200))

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

    def test_only_an_api_s_path_is_kept(self) -> None:
        """A redirect's or a shared album's path carries signed parts and file names: the host only."""
        named = {
            "https://p12-sharedstreams.icloud.com/B/AbCdSIGNED/IMG_0042.jpg?o=1": "p12-sharedstreams.icloud.com",
            "https://p12-sharedstreams.icloud.com/B0aBcToKeN/sharedstreams/webstream": "p12-sharedstreams.icloud.com",
            "https://p12-uploadimagews.icloud.com/upload?filename=IMG_0042.jpg&dsid=1": "p12-uploadimagews.icloud.com",
            CLOUDKIT + "/records/query?remapEnums=true&dsid=42": "records/query",
            CLOUDKIT + "/changes/zone": "changes/zone",
            "https://idmsa.apple.com/appleauth/auth/signin/complete?isRememberMeEnabled=true": "signin/complete",
            "https://setup.icloud.com/setup/ws/1/accountLogin": "1/accountLogin",
        }
        self.assertEqual({url: recording._endpoint(url) for url in named}, named)

    def test_urllib3_s_relative_url_is_redacted(self) -> None:
        """Through the shared redactor, so a download's error and a traceback are covered too."""
        for text in (redact_text(URLLIB3_ERROR), self.failed_request_line(URLLIB3_ERROR)["error"]):
            self.assertIn("Max retries exceeded with url: /<redacted>", text)
            for secret in ("SIGNED", "IMG_0042"):
                self.assertNotIn(secret, text)

    def test_a_shared_album_s_absolute_url_keeps_only_its_host(self) -> None:
        """As a file on the CDN: the signed path and the file's name go, in any text."""
        url = "https://p12-sharedstreams.icloud.com/B/AbCdSIGNED-PART/IMG_0042.jpg?o=SIGNED-QUERY"
        error = f"404 Client Error: Not Found for url: {url}"
        line = self.failed_request_line(error)
        try:
            raise OSError(error)
        except OSError as exc:
            recording.exception(exc, "test")
        (traceback_line,) = self.of("exception")
        for text in (redact_text(url), line["error"], traceback_line["text"]):
            self.assertIn("https://p12-sharedstreams.icloud.com/<redacted>", text)
            for secret in ("SIGNED", "IMG_0042"):
                self.assertNotIn(secret, text)

    def failed_request_line(self, error: str) -> dict[str, Any]:
        session = real_session(str(self.tmp), FakeTransport(requests.ConnectionError(error)))
        recording.start()
        with self.assertRaises(Exception):
            session.get("https://p12-sharedstreams.icloud.com/B/AbCdSIGNED/IMG_0042.jpg")
        (line,) = self.of("request")
        self.assertEqual(line["endpoint"], "p12-sharedstreams.icloud.com")
        return line

    def test_a_retry_is_the_modify_sent_again_not_the_lookup_before_it(self) -> None:
        """update_assets: A was too busy, B changed meanwhile. B is looked up again, then both sent again."""
        def record(name: str, tag: str, **fields: int) -> dict[str, Any]:
            return {"recordName": name, "recordType": "CPLAsset", "recordChangeTag": tag,
                    "fields": {k: {"value": v, "type": "INT64"} for k, v in fields.items()}}

        def answer(records: list[dict[str, Any]]) -> tuple[int, bytes, dict[str, str]]:
            return 200, json.dumps({"records": records}).encode(), JSON

        transport = FakeTransport(
            answer([record("A", "t1"), record("B", "t1")]),
            answer([{"recordName": "A", "serverErrorCode": "TRY_AGAIN_LATER", "reason": "busy"},
                    {"recordName": "B", "serverErrorCode": "CONFLICT", "reason": "changed"}]),
            answer([record("B", "t2")]),
            answer([record("A", "t3", isFavorite=1), record("B", "t3", isFavorite=1)]))
        library = SimpleNamespace(zone_id={"zoneName": "PrimarySync"}, _client=PhotosCloudKitClient(
            base_url=CLOUDKIT, session=real_session(str(self.tmp), transport), base_params={}))
        recording.start()
        done: list[str] = []
        with patch.object(writes, "BUSY_BACKOFF_S", (0.02, 0.02, 0.02)):
            failed = writes.update_assets(library, ["A", "B"], "isFavorite", 1, on_done=done.extend)
        self.assertEqual((failed, sorted(done)), ({}, ["A", "B"]))
        sent = [(e["endpoint"], e.get("attempt"), e.get("backoff_ms")) for e in self.of("request")]
        self.assertEqual(sent, [("records/lookup", None, None), ("records/modify", None, None),
                                ("records/lookup", None, None), ("records/modify", 2, 20.0)])


    def test_a_conflict_after_a_busy_answer_is_sent_again_without_waiting(self) -> None:
        """update_assets: A is too busy, then changed meanwhile, then taken. Only the second modify waited."""
        def record(tag: str, **fields: int) -> dict[str, Any]:
            return {"recordName": "A", "recordType": "CPLAsset", "recordChangeTag": tag,
                    "fields": {k: {"value": v, "type": "INT64"} for k, v in fields.items()}}

        def answer(*records: dict[str, Any]) -> tuple[int, bytes, dict[str, str]]:
            return 200, json.dumps({"records": list(records)}).encode(), JSON

        transport = FakeTransport(
            answer(record("t1")),
            answer({"recordName": "A", "serverErrorCode": "TRY_AGAIN_LATER", "reason": "busy"}),
            answer({"recordName": "A", "serverErrorCode": "CONFLICT", "reason": "changed"}),
            answer(record("t2")),
            answer(record("t3", isFavorite=1)))
        library = SimpleNamespace(zone_id={"zoneName": "PrimarySync"}, _client=PhotosCloudKitClient(
            base_url=CLOUDKIT, session=real_session(str(self.tmp), transport), base_params={}))
        recording.start()
        done: list[str] = []
        with patch.object(writes, "BUSY_BACKOFF_S", (0.02, 0.02, 0.02)):
            failed = writes.update_assets(library, ["A"], "isFavorite", 1, on_done=done.extend)
        self.assertEqual((failed, done), ({}, ["A"]))
        sent = [(e["endpoint"], e.get("attempt"), e.get("backoff_ms")) for e in self.of("request")]
        self.assertEqual(sent, [("records/lookup", None, None), ("records/modify", None, None),
                                ("records/modify", 2, 20.0), ("records/lookup", None, None),
                                ("records/modify", 3, 0.0)])


class SecretAtTheCutTests(RecordingCase):
    def test_a_secret_the_cut_goes_through_is_redacted_first(self) -> None:
        secret = '{"session_token": "SECRET-TOKEN-ABCDEFGHIJKLMNOPQRSTUVWXYZ"}'
        recording.start()
        recording.event("error", text="x" * (recording.TEXT_MAX - len(secret) + 2) + secret)  # cut before '"}'
        (line,) = self.of("error")
        self.assertNotIn("SECRET-TOKEN", json.dumps(line))
        self.assertLessEqual(len(line["text"]), recording.TEXT_MAX)

    def test_a_long_traceback_keeps_its_end(self) -> None:
        recording.start()
        try:
            raise ValueError("x" * recording.TEXT_MAX + ' "session_token": "SECRET-TOKEN-AB" the message\'s end')
        except ValueError as exc:
            recording.exception(exc, "test")
        (line,) = self.of("exception")
        self.assertLessEqual(len(line["text"]), recording.TEXT_MAX)
        self.assertTrue(line["text"].rstrip().endswith("the message's end"), line["text"][-200:])
        self.assertNotIn("SECRET-TOKEN", line["text"])


class FileTests(RecordingCase):
    def hold_day_file(self) -> None:
        self.dir.mkdir(parents=True)
        fd = os.open(self.dir / f"{datetime.date.today().isoformat()}.jsonl", os.O_RDWR | os.O_CREAT, 0o600)
        fcntl.flock(fd, fcntl.LOCK_EX)  # as the app's writer does while it writes
        self.addCleanup(os.close, fd)

    def test_a_day_file_another_process_holds_delays_neither_hello_nor_exit(self) -> None:
        srv, _, _ = make_server(self.tmp, [FakeZone(count=10)])
        self.addCleanup(srv.shutdown)
        self.hold_day_file()
        hello, stopped = threading.Event(), threading.Event()
        threading.Thread(target=lambda: (srv.handle_command({"cmd": "hello", "id": 1, "record": True}), hello.set()),
                         daemon=True).start()
        self.assertTrue(hello.wait(10), "hello waited for the recording's file")
        self.assertTrue(recording.on)
        with patch.object(recording, "STOP_SEC", 0.2):
            threading.Thread(target=lambda: (recording.stop(), stopped.set()), daemon=True).start()
            self.assertTrue(stopped.wait(10), "exit waited for the recording's file")

    def test_lines_a_write_could_not_take_wait_for_the_next_and_those_given_up_are_counted(self) -> None:
        append, failing = recording._append, [True]

        def flaky(data: bytes, deadline: float) -> bool:
            return False if failing[0] else append(data, deadline)

        with patch.object(recording, "_append", flaky), patch.object(recording, "WRITE_KEEP_BYTES", 2000), \
                patch.object(recording, "FLUSH_AFTER_SEC", 3600.0):
            recording.start()
            recording.event("mark", n=1)
            self.assertFalse(recording.flush_now())
            failing[0] = False
            lines = self.lines()
            self.assertEqual([e["ev"] for e in lines[:3]], ["session", "server", "mark"])  # the session line first

            failing[0] = True
            for i in range(50):
                recording.event("mark", n=100 + i, pad="x" * 100)
            self.assertFalse(recording.flush_now())
            failing[0] = False
            lines = self.lines()
        (given_up,) = [e for e in lines if e["ev"] == "dropped"]
        kept = [e["n"] for e in lines if e["ev"] == "mark" and e["n"] >= 100]
        self.assertEqual(given_up["reason"], "write")
        self.assertGreater(given_up["n"], 0)
        self.assertEqual(given_up["n"] + len(kept), 50)
        self.assertEqual(kept, list(range(150 - len(kept), 150)))  # the newest stay
        self.assertEqual(len(self.of("session")), 1)


class ServerTests(RecordingCase):
    def server(self, *zones: FakeZone) -> S.SyncServer:
        srv, _, _ = make_server(self.tmp, list(zones) or [FakeZone(count=30)])
        self.addCleanup(srv.shutdown)
        return srv

    def test_steady_progress_is_no_stall(self) -> None:
        """A long download moves by its bytes, a pass by its pages: neither is a stall while it moves."""
        srv = self.server()
        with patch.object(recording, "STALL_SEC", 0.3), patch.object(srv._downloader, "fetches_pending", lambda: 1):
            srv._sync_running = True
            try:
                srv.handle_command({"cmd": "hello", "id": 1, "record": True})
                until = time.monotonic() + 1.5
                while time.monotonic() < until:
                    srv._downloader.received += 65536
                    srv._run_pages += 1
                    time.sleep(0.05)
                self.assertEqual(self.of("stall"), [])
                # Nothing moves now: both are stalls.
                wait_for(self, lambda: len(self.of("stall")) == 2, "the stalls")
            finally:
                srv._sync_running = False
        self.assertEqual(sorted(e["what"] for e in self.of("stall")), ["downloads", "sync"])

    def test_a_delta_whose_token_expired_is_no_whole_step(self) -> None:
        """iCloud no longer knows the zone's token: the delta reads nothing and a crawl follows."""
        srv = self.server()
        srv._run_sync("incremental")
        with contextlib.closing(sqlite3.connect(self.tmp / "catalog.db")) as conn, conn:
            conn.execute("UPDATE sync_zones SET sync_token = 'tok-PrimarySync-99999' WHERE zone_name = 'PrimarySync'")
        srv.handle_command({"cmd": "hello", "id": 1, "record": True})
        srv._run_sync("incremental")
        (changes,) = self.of("zone", how="changes")
        self.assertIs(changes["complete"], False)
        (crawl,) = self.of("zone", how="crawl")
        self.assertNotIn("complete", crawl)
        self.assertEqual(self.of("run", phase="end")[0]["outcome"], "done")

    def test_a_backfill_whose_lookup_failed_is_no_whole_step(self) -> None:
        """The details pass leaves a batch iCloud didn't answer to the next sync, and ends."""
        zone = FakeZone(count=30)
        srv = self.server(zone)
        srv._run_sync("incremental")
        with contextlib.closing(sqlite3.connect(self.tmp / "catalog.db")) as conn, conn:
            conn.execute("UPDATE sync_zones SET details_backfilled = 0, details_backfill_rowid = 0")
        srv.handle_command({"cmd": "hello", "id": 1, "record": True})
        backfill = srv._backfill_zone_details

        def refuse(kind: str, offset: int) -> None:
            if kind == "lookup":
                raise Fault("connection reset")

        def unanswered(*args: Any) -> Any:
            zone.fault_hook = refuse
            try:
                return backfill(*args)
            finally:
                zone.fault_hook = None

        with patch.object(srv, "_backfill_zone_details", unanswered):
            srv._run_sync("incremental")
        (details,) = self.of("zone", how="details")
        self.assertIs(details["complete"], False)
        self.assertNotIn("complete", self.of("zone", how="changes")[0])

    def test_an_album_read_page_by_page_is_no_stall(self) -> None:
        """A big album's members come a page at a time; each page is progress."""
        srv = self.server()

        class Album:
            def _get_photos_at(self, offset: int, direction: Any, limit: int) -> list[Any]:
                time.sleep(0.1)
                return [SimpleNamespace(asset_id=f"M{offset + i}") for i in range(limit)] if offset < 300 else []

        with patch.object(recording, "STALL_SEC", 0.3):
            srv._sync_running = True
            try:
                srv.handle_command({"cmd": "hello", "id": 1, "record": True})
                with patch.object(reading_mod, "_asset_to_row", lambda asset, zone_name, **kw: SimpleNamespace(
                        asset_id=asset.asset_id, added_epoch_ms=0)):
                    members, _ = srv._crawl_album_members(Album(), "PrimarySync", source_id="icloud", page_size=20)
                self.assertEqual(len(members), 300)  # 16 pages, 1.6 s
                self.assertEqual(self.of("stall"), [])
            finally:
                srv._sync_running = False

    def test_a_pass_that_gives_way_to_a_queued_sync_is_no_whole_run(self) -> None:
        srv = self.server()
        srv._run_sync("incremental")
        with contextlib.closing(sqlite3.connect(self.tmp / "catalog.db")) as conn, conn:
            conn.execute("UPDATE sync_zones SET details_backfilled = 0, details_backfill_rowid = 0")
        srv.handle_command({"cmd": "hello", "id": 1, "record": True})
        backfill = srv._backfill_zone_details

        def queued_meanwhile(*args: Any) -> Any:
            srv._sync_next_mode = "incremental"  # as a sync_start while the pass runs
            return backfill(*args)

        with patch.object(srv, "_backfill_zone_details", queued_meanwhile):
            srv._run_sync("incremental")
        (details,) = self.of("zone", how="details")
        self.assertIs(details["complete"], False)
        (end,) = self.of("run", phase="end")
        self.assertEqual(end["outcome"], "yielded")

    def test_a_batch_has_its_own_wait_for_the_write_lock(self) -> None:
        srv = self.server()
        srv.handle_command({"cmd": "hello", "id": 1, "record": True})
        held, release = threading.Event(), threading.Event()

        def hold() -> None:
            with srv.db._write():
                held.set()
                release.wait(10)

        holder = threading.Thread(target=hold)
        holder.start()
        held.wait(10)
        waiter = threading.Thread(target=lambda: srv._upsert_asset_batch([], zone_name="PrimarySync", crawl_offset=1))
        waiter.start()
        time.sleep(0.1)
        release.set()
        holder.join()
        waiter.join()
        srv._upsert_asset_batch([])  # no transaction: no wait to tell
        waited, none = self.of("write")
        self.assertGreater(waited["wait_ms"], 0)
        self.assertEqual(none["rows"], 0)
        self.assertNotIn("wait_ms", none)

    def test_a_run_under_way_when_recording_starts_is_recorded_from_then(self) -> None:
        zone = FakeZone(count=30)
        bad = zone.asset_name(20)
        srv = self.server(zone)
        crawl, parse = srv._crawl_zone_newest_first, reading_mod._asset_to_row

        def started_now(*args: Any, **kwargs: Any) -> Any:
            srv.handle_command({"cmd": "hello", "id": 1, "record": True})
            return crawl(*args, **kwargs)

        def broken(asset: Any, zone_name: str, **kwargs: Any) -> Any:
            if getattr(asset, "asset_id", None) == bad:
                raise ValueError("no assetDate")
            return parse(asset, zone_name, **kwargs)

        with patch.object(srv, "_crawl_zone_newest_first", started_now), patch.object(reading_mod, "_asset_to_row", broken):
            srv._run_sync("incremental")
        (start,), (end,) = self.of("run", phase="start"), self.of("run", phase="end")
        self.assertEqual((start["partial"], end["partial"], end["outcome"], end["skipped"]), (True, True, "done", 1))
        self.assertEqual(self.of("skipped")[0]["examples"], [bad])
        # The next run is whole.
        srv._run_sync("incremental")
        self.assertNotIn("partial", self.of("run", phase="end")[1])

    def test_a_retired_server_s_run_keeps_its_own_skips_beside_its_successor_s(self) -> None:
        """A retired server's sync may end while its successor's runs: each run ends with its own."""
        older_zone, newer_zone = FakeZone(count=30), FakeZone(count=30, prefix="n-")
        older_bad, newer_bad = older_zone.asset_name(5), newer_zone.asset_name(6)
        (self.tmp / "older").mkdir()
        (self.tmp / "newer").mkdir()
        older, _, _ = make_server(self.tmp / "older", [older_zone])
        newer, _, _ = make_server(self.tmp / "newer", [newer_zone])
        self.addCleanup(older.shutdown)
        self.addCleanup(newer.shutdown)
        newer.handle_command({"cmd": "hello", "id": 1, "record": True})
        parse = reading_mod._asset_to_row

        def broken(asset: Any, zone_name: str, **kwargs: Any) -> Any:
            if getattr(asset, "asset_id", None) in (older_bad, newer_bad):
                raise ValueError("no assetDate")
            return parse(asset, zone_name, **kwargs)

        def crawled_then(srv: S.SyncServer, then: Any) -> Any:
            crawl = srv._crawl_zone_newest_first

            def step(*args: Any, **kwargs: Any) -> Any:
                result = crawl(*args, **kwargs)
                then()
                return result
            return step

        # The older run skips its record, then waits for the newer one to skip its own; the
        # newer one goes on only once the older one has ended.
        older_crawled, newer_crawled = threading.Event(), threading.Event()
        older_runs = threading.Thread(target=older._run_sync, args=("incremental",))

        def older_waits() -> None:
            older_crawled.set()
            newer_crawled.wait(10)

        def newer_waits() -> None:
            newer_crawled.set()
            older_runs.join(10)

        with patch.object(reading_mod, "_asset_to_row", broken), \
                patch.object(older, "_crawl_zone_newest_first", crawled_then(older, older_waits)), \
                patch.object(newer, "_crawl_zone_newest_first", crawled_then(newer, newer_waits)):
            older_runs.start()
            older_crawled.wait(10)
            newer._run_sync("incremental")
        self.assertFalse(older_runs.is_alive())
        ends = self.of("run", phase="end")
        self.assertEqual([e["skipped"] for e in ends], [1, 1])
        self.assertEqual([e["examples"] for e in self.of("skipped")], [[older_bad], [newer_bad]])

    def test_a_zone_step_the_run_s_stop_cut_short_is_marked_incomplete(self) -> None:
        srv = self.server()
        srv.handle_command({"cmd": "hello", "id": 1, "record": True})
        crawl = srv._crawl_zone_newest_first

        def stopped_during(*args: Any, **kwargs: Any) -> Any:
            result = crawl(*args, **kwargs)
            srv._sync_cancel.set()  # as a pause asked for while the crawl went on
            return result

        with patch.object(srv, "_crawl_zone_newest_first", stopped_during):
            srv._run_sync("incremental")
        (crawled,) = self.of("zone", how="crawl")
        self.assertIs(crawled["complete"], False)
        self.assertEqual(self.of("run", phase="end")[0]["outcome"], "stopped")
        # A step of a run that goes on is complete, and says nothing.
        srv._sync_cancel.clear()
        srv._run_sync("incremental")
        self.assertNotIn("complete", self.of("zone")[-1])
        self.assertEqual(self.of("run", phase="end")[1]["outcome"], "done")

    def test_faces_dropped_with_their_photos_are_no_photos_changed(self) -> None:
        srv = self.server()
        srv._note_catalog_change(0, 7, counted=False)
        srv._note_catalog_change(2, 1, 1)
        self.assertEqual((srv._run_changed, srv._run_deleted), (3, 1))

    def test_each_upload_is_timed_by_the_worker_alone(self) -> None:
        """B is discarded and A replayed to a UI that came back while A uploads: A's time is A's."""
        srv = self.server()
        srv.handle_command({"cmd": "hello", "id": 1, "record": True})
        up = srv._uploader
        up.join(10)  # hello kicks the real worker: once it ends it would clear the _thread this test sets
        self.assertFalse(up.busy())
        a, b = {"upload_id": 1, "path": "a.jpg"}, {"upload_id": 2, "path": "b.jpg"}
        began, go = threading.Event(), threading.Event()

        def worker() -> None:
            up._state(a, "uploading")
            began.set()
            go.wait(10)
            up._state(a, "done", asset_id="X")

        thread = threading.Thread(target=worker)
        up._thread = thread
        try:
            thread.start()
            began.wait(10)
            recording.event("mark")  # after A began
            up._state(b, "discarded")
            up._state(a, "uploading")  # announce() to a UI that connected again
            go.set()
            thread.join()
        finally:
            up._thread = None
        (line,) = self.of("icloud_write", kind="upload")
        self.assertEqual((line["outcome"], line["done"], line["failed"]), ("done", 1, 0))
        self.assertLess(line["t"], self.of("mark")[0]["t"])  # timed from when A began, not from the replay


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
