"""The reader (#994) in the image index worker, with a stand-in for it: what it downloads, how it gets ready and how it
answers. No GPU, no onnxruntime, no network. tests/test_index_model.py runs the real one."""
import contextlib
import errno
import http.server
import io
import importlib.util
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import threading
import types
import unittest
from unittest import mock

from index_worker import ROOT, WORKER, FakeChecker, WorkerTest, chitra_index, gpu_problem, model_file, nvidia

GB = 1 << 30
WEIGHTS, TOKENIZER = FakeChecker.contents["model.safetensors"], FakeChecker.contents["tokenizer.json"]


class Hub:
    """Serves the stand-in's files. What it does wrong is set by the test."""

    def __init__(self):
        self.contents = dict(FakeChecker.contents)
        self.asked: list[tuple[str, str | None]] = []
        self.break_after = None  # bytes of the weights
        self.ranges = True
        self.page = None  # sent instead of any file
        self.states_length = True
        hub = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                name, wanted = self.path.rpartition("/")[2], self.headers["Range"]
                hub.asked.append((name, wanted))
                first = int(wanted.removeprefix("bytes=").rstrip("-")) if wanted and hub.ranges and hub.page is None else 0
                content = (hub.contents[name] if hub.page is None else hub.page)[first:]
                self.send_response(206 if first else 200)
                if hub.states_length:
                    self.send_header("Content-Length", str(len(content)))
                self.end_headers()
                self.wfile.write(content[:hub.break_after] if name == "model.safetensors" else content)

            def log_message(self, *_):
                pass

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.url = f"http://127.0.0.1:{self.server.server_port}"
        threading.Thread(target=self.server.serve_forever, args=(0.01,), daemon=True).start()

    def close(self) -> None:
        self.server.shutdown()
        self.server.server_close()


class ReaderTest(WorkerTest):
    def setUp(self):
        super().setUp()
        self.hub = Hub()
        self.addCleanup(self.hub.close)
        self.reader.hub = self.hub.url
        chitra_index.gpu_problem.return_value = None
        self.memory = self.patch(chitra_index, "gpu_memory", return_value=(16 * GB, 16 * GB))
        self.models = self.library.data / "models"
        self.folder = self.reader.marker(self.models).parent

    def files(self) -> set[str]:
        return {path.name for path in self.folder.iterdir()} if self.folder.exists() else set()

    def reader_status(self) -> dict:
        code, [status] = self.run_worker("reader", "status", "--json")
        self.assertEqual(code, 0)
        return status

    def get(self) -> list[dict]:
        code, events = self.run_worker("reader", "get", "--json-progress")
        self.assertEqual((code, events[-1].get("event")), (0, "done"), events)
        self.assertTrue(self.reader_status()["ready"])
        # Nothing but what it runs on: the weights and whatever was in the making are gone.
        self.assertEqual(self.files(), {"reader.onnx", "reader.onnx.data", "tokenizer.json", "ready.json"})
        return events

    def assertNotReady(self, code: str):
        self.assertFails(code, "reader", "get", "--json-progress")
        self.assertFalse(self.reader_status()["ready"])
        self.assertNotIn("ready.json", self.files())
        self.assertFails("checker_missing", "check", "--text", "1 0 0 0", "p", "--json")

    def check(self, text: str, *photos: str) -> list[float | None]:
        code, [answer] = self.run_worker("check", "--json", "--text", text, *photos)
        self.assertEqual(code, 0, answer)
        return answer["p"]

    def process(self, *argv: str, **env: str) -> tuple[list, dict]:
        """The command, and what it runs in, for a worker of its own."""
        return ([sys.executable, str(ROOT / "tests/index_worker.py"), *argv, *self.library.args],
                os.environ | {"READER_GPU": f"{16 * GB}:{16 * GB}", "READER_HUB": self.hub.url} | env)

    # Getting it ready.

    def test_it_is_downloaded_made_and_tried_once(self):
        self.assertEqual(self.reader_status(), {"usable": True, "reason": None, "ready": False,
                                                "missing_bytes": len(WEIGHTS) + len(TOKENIZER), "runtime_downloaded": True})
        self.assertFails("checker_missing", "check", "--text", "1 0 0 0", "p", "--json")
        events = self.get()
        kinds = [(event["event"], event.get("stage")) for event in events]
        self.assertEqual(list(dict.fromkeys(kinds)), [("download", None), ("start", "reader"), ("progress", "reader"), ("done", None)])
        self.assertEqual(events[-1], {"event": "done", "self_check": [1.0, 0.0]})
        last = [event for event in events if event["event"] == "progress"][-1]
        self.assertEqual((last["done"], last["total"]), (2, 2))
        self.assertEqual(self.reader_status()["missing_bytes"], 0)
        self.nice.assert_called_once_with(10)
        # And no more after that.
        self.hub.asked.clear()
        self.assertEqual(self.get(), [{"event": "done", "self_check": None}])
        self.assertEqual((self.hub.asked, self.reader.sessions), ([], 1))

    def test_a_download_that_breaks_goes_on_where_it_was(self):
        self.hub.break_after = 1000
        self.assertNotReady("download_failed")
        self.assertEqual(self.files(), {"tokenizer.json", "model.safetensors.part"})
        self.assertEqual(self.reader_status()["missing_bytes"], len(WEIGHTS) - 1000)
        self.assertNotReady("download_failed")  # again, 1,000 further
        self.hub.break_after = None
        downloads = [event["done_bytes"] for event in self.get() if event["event"] == "download"]
        self.assertGreater(min(downloads), 2000)
        self.assertEqual(self.hub.asked, [("tokenizer.json", None), ("model.safetensors", None),
                                          ("model.safetensors", "bytes=1000-"), ("model.safetensors", "bytes=2000-")])

    def test_what_an_earlier_download_left_is_never_trusted(self):
        """Wrong bytes in it cost one more request for all of the file, and no failed run."""
        for name, left, ranges, asked in (
                ("a server that doesn't go on sends it all", WEIGHTS[:1000], False, ["bytes=1000-"]),
                ("all of it, but not checked", WEIGHTS, True, []),
                ("more than all of it", WEIGHTS + b"x", True, [None]),
                ("something else", b"x" * 1000, True, ["bytes=1000-", None]),
                ("something else, all of it", b"x" * len(WEIGHTS), True, [None])):
            with self.subTest(name):
                self.folder.mkdir(parents=True, exist_ok=True)
                (self.folder / "tokenizer.json").write_bytes(TOKENIZER)
                (self.folder / "model.safetensors.part").write_bytes(left)
                self.hub.ranges = ranges
                self.hub.asked.clear()
                self.assertEqual(self.reader_status()["missing_bytes"], len(WEIGHTS) - (len(left) if len(left) <= len(WEIGHTS) else 0))
                self.get()
                self.assertEqual(self.hub.asked, [("model.safetensors", wanted) for wanted in asked])
                for file in self.folder.iterdir():
                    file.unlink()
        # Once: what then comes from the server alone is its fault.
        (self.folder / "model.safetensors.part").write_bytes(b"x" * 1000)
        self.hub.contents["model.safetensors"] = b"y" * len(WEIGHTS)
        self.hub.asked.clear()
        self.assertNotReady("download_failed")
        self.assertEqual(self.hub.asked[1:], [("model.safetensors", "bytes=1000-"), ("model.safetensors", None)])
        self.assertEqual(self.files(), {"tokenizer.json"})

    def test_a_part_that_is_too_long_makes_room_before_the_disk_is_looked_at(self):
        part = self.folder / "model.safetensors.part"
        self.folder.mkdir(parents=True)
        part.write_bytes(WEIGHTS + b"x")
        need = sum(file.size for file in (*self.reader.files, *self.reader.made_files)) + chitra_index.READER_SPARE_DISK
        self.patch(chitra_index.shutil, "disk_usage",
                   side_effect=lambda _: mock.Mock(free=need - (part.stat().st_size if part.exists() else 0)))
        self.get()

    def test_status_while_a_download_or_the_making_ends(self):
        """Then files are renamed or deleted between two looks at them."""
        weights = self.folder / "model.safetensors"
        part = weights.with_name("model.safetensors.part")
        self.folder.mkdir(parents=True)
        (self.folder / "tokenizer.json").write_bytes(TOKENIZER)
        for name, seen, first, change in (
                ("renamed before the part is looked at", part, True, lambda: part.replace(weights)),
                ("renamed after it", part, False, lambda: part.replace(weights)),
                ("deleted after the file is looked at", weights, False, weights.unlink)):
            with self.subTest(name):
                weights.unlink(missing_ok=True)
                seen.write_bytes(WEIGHTS)
                changes = [change]

                def around(look):
                    def looked(path, **how):
                        if first and path == seen and changes:
                            changes.pop()()
                        result = look(path, **how)
                        if path == seen and changes:
                            changes.pop()()
                        return result
                    return looked
                with mock.patch.object(Path, "is_file", around(Path.is_file)), mock.patch.object(Path, "stat", around(Path.stat)):
                    self.assertEqual(self.reader_status()["missing_bytes"], 0)
                self.assertEqual(changes, [])

    def test_a_wrong_checksum_is_refused(self):
        self.hub.contents["model.safetensors"] = b"x" * len(WEIGHTS)
        self.assertNotReady("download_failed")
        self.assertEqual(self.files(), {"tokenizer.json"})
        self.assertEqual(self.hub.asked, [("tokenizer.json", None), ("model.safetensors", None)])  # once

    def test_the_page_of_some_network_does_not_spoil_a_download(self):
        self.hub.break_after = 1000
        self.assertNotReady("download_failed")
        for self.hub.page in (b"<html>Sign in to the Wi-Fi</html>", b"<html>" * 1000):
            for self.hub.states_length in (True, False):
                with self.subTest(length=len(self.hub.page), stated=self.hub.states_length):
                    self.assertNotReady("download_failed")
                    self.assertEqual((self.folder / "model.safetensors.part").read_bytes(), WEIGHTS[:1000])
        self.hub.page, self.hub.break_after, self.hub.states_length = None, None, True
        self.hub.asked.clear()
        self.get()
        self.assertEqual(self.hub.asked, [("model.safetensors", "bytes=1000-")])

    def test_a_server_that_states_no_length_is_left_to_the_checksum(self):
        self.folder.mkdir(parents=True)
        (self.folder / "tokenizer.json").write_bytes(TOKENIZER)
        self.hub.states_length, self.hub.page = False, b"<html>Sign in to the Wi-Fi</html>"
        self.assertNotReady("download_failed")
        self.assertEqual(self.files(), {"tokenizer.json"})  # not taken for the beginning of the weights
        self.hub.page = None
        self.get()

    def test_a_full_disk_gets_its_space_back(self):
        """And so does a build, which doesn't look for room first. After any other error the part stays."""
        part = self.folder / "model.safetensors.part"
        opened = Path.open
        for number, stays in ((errno.ENOSPC, False), (errno.EDQUOT, False), (errno.EIO, True)):
            with self.subTest(errno.errorcode[number]):
                self.hub.break_after = 1000
                self.assertNotReady("download_failed")
                self.hub.break_after = None

                class Disk(io.FileIO):
                    def write(self, data):
                        raise OSError(number, os.strerror(number))
                with mock.patch.object(Path, "open", lambda path, *mode, **how: (Disk if path == part else opened)(path, *mode, **how)):
                    self.assertNotReady("download_failed" if stays else "no_space")
                self.assertEqual(part.exists(), stays)

    def test_the_index_models_go_on_too(self):
        """All come through the same code. A build that is stopped or loses the network keeps what it has."""
        model = chitra_index.YuNet()
        model.hub, model.files = self.hub.url, (FakeChecker.weights,)
        self.hub.break_after = 1000
        with self.assertRaises(chitra_index.IndexFailure):
            model.download(self.models, lambda event: None)
        self.assertEqual(model.missing_bytes(self.models), len(WEIGHTS))
        self.hub.break_after = None
        model.download(self.models, lambda event: None)
        self.assertEqual(model.path(self.models, FakeChecker.weights).read_bytes(), WEIGHTS)
        self.assertEqual(self.hub.asked[-1], ("model.safetensors", "bytes=1000-"))

    def test_killed_while_making_its_file_it_is_not_ready_and_the_next_goes_on(self):
        for signum, code in ((signal.SIGKILL, -signal.SIGKILL), (signal.SIGTERM, 130)):
            with self.subTest(signum.name):
                command, env = self.process("reader", "get", "--json-progress", KILL_READER=str(int(signum)))
                run = subprocess.run(command, env=env, stdout=subprocess.PIPE, timeout=60)
                self.assertEqual(run.returncode, code)
                self.assertEqual("making" in self.files(), signum == signal.SIGKILL)
                self.assertFalse(self.reader_status()["ready"])
                self.assertFails("checker_missing", "check", "--text", "1 0 0 0", "p", "--json")
        self.hub.asked.clear()
        self.get()
        self.assertEqual(self.hub.asked, [])  # the weights were here

    def test_ready_is_said_last(self):
        replace, seen = os.replace, []

        def note(old, new):
            replace(old, new)
            seen.append(Path(new).name)
            if seen[-1] == "ready.json":
                self.assertEqual(self.reader.sessions, 1)  # it was tried before
        with mock.patch.object(os, "replace", note):
            self.get()
        self.assertEqual(seen, ["tokenizer.json", "model.safetensors", "reader.onnx.data", "reader.onnx", "ready.json"])

    def test_a_gpu_that_answers_wrongly_does_not_get_it(self):
        self.reader.off_by = 0.2
        self.assertNotReady("self_check_failed")
        self.assertEqual(self.files(), {"reader.onnx", "reader.onnx.data", "tokenizer.json"})  # as they should be
        self.hub.asked.clear()
        self.reader.off_by = 0.05  # as much as another GPU may differ
        self.assertEqual(self.get(), [{"event": "done", "self_check": [1.05, 0.05]}])
        self.assertEqual(self.hub.asked, [])

    def test_a_file_that_comes_out_otherwise_is_not_used(self):
        convert = self.reader.convert

        def other(weights, tokenizer, folder, step):
            convert(weights, tokenizer, folder, step)
            (folder / "reader.onnx.data").write_bytes(WEIGHTS)  # of the right size
        self.reader.convert = other
        self.assertNotReady("self_check_failed")
        self.assertEqual((self.files(), self.reader.sessions), ({"model.safetensors", "tokenizer.json"}, 0))

    def test_another_runtime_needs_the_self_check_and_another_graph_the_weights(self):
        self.get()
        self.hub.asked.clear()
        for name, other in (("READER_DEPENDENCIES", ["onnxruntime-gpu==2"]), ("EXCLUDE_NEWER", "2030-01-01T00:00:00Z")):
            with self.subTest(name):
                self.patch(chitra_index, name, new=other)
                self.assertEqual((self.reader_status()["ready"], self.reader_status()["missing_bytes"]), (False, 0))
                self.assertFails("checker_missing", "check", "--text", "1 0 0 0", "p", "--json")
                self.assertEqual(self.get(), [{"event": "done", "self_check": [1.0, 0.0]}])
                self.assertEqual(self.hub.asked, [])
        # A new graph's file, which may well be as large as the old one.
        data, graph = self.reader.made_files
        self.reader.made_files = (model_file(data.name, WEIGHTS), graph)
        self.reader.convert = lambda weights, tokenizer, folder, step: [
            (folder / "reader.onnx.data").write_bytes(weights.read_bytes()), (folder / "reader.onnx").write_bytes(b"graph of words")]
        self.assertEqual((self.reader_status()["ready"], self.reader_status()["missing_bytes"]), (False, len(WEIGHTS)))
        with mock.patch.object(chitra_index.shutil, "disk_usage") as disk:  # room for both is needed again
            disk.return_value.free = len(WEIGHTS) + sum(file.size for file in self.reader.made_files)
            self.assertNotReady("no_space")
        self.assertEqual((self.reader_status()["missing_bytes"], self.hub.asked), (len(WEIGHTS), []))
        self.get()
        self.assertEqual(self.hub.asked, [("model.safetensors", None)])
        self.assertEqual((self.folder / data.name).read_bytes(), WEIGHTS)

    def test_a_lost_tokenizer_is_fetched_alone(self):
        self.get()
        (self.folder / "tokenizer.json").unlink()
        self.hub.asked.clear()
        self.assertEqual(self.reader_status()["missing_bytes"], len(TOKENIZER))
        self.get()
        self.assertEqual(self.hub.asked, [("tokenizer.json", None)])

    def test_the_disk_has_to_have_room(self):
        made = sum(file.size for file in self.reader.made_files)
        disk = self.patch(chitra_index.shutil, "disk_usage")
        spare = chitra_index.READER_SPARE_DISK

        def assertNeeds(size: int) -> None:
            _, lines = self.run_worker("reader", "get", "--json-progress")
            self.assertEqual((lines[-1]["error"]["code"], lines[-1]["error"]["needed_bytes"]), ("no_space", size))

        disk.return_value.free = len(WEIGHTS) + len(TOKENIZER) + made + spare - 1
        self.assertNotReady("no_space")
        assertNeeds(len(WEIGHTS) + len(TOKENIZER) + made + spare)
        self.assertEqual(self.hub.asked, [])
        disk.return_value.free += 1
        self.hub.break_after = 1000
        self.assertNotReady("download_failed")
        disk.return_value.free -= 1000 + len(TOKENIZER)  # taken by what is here now, which isn't needed again
        self.hub.break_after = None
        self.get()
        disk.return_value.free = 0
        self.get()  # it needs no more
        # Full all the same, by what others write.
        (self.folder / "reader.onnx").unlink()
        disk.return_value.free = GB
        self.reader.convert = mock.Mock(side_effect=OSError(errno.ENOSPC, "No space left on device"))
        self.assertNotReady("no_space")
        assertNeeds(made + spare)  # the weights are here by now

    def test_only_one_gets_it_at_a_time_and_a_build_is_not_in_the_way(self):
        with chitra_index.take_lock(self.library.data, "reader.lock"):
            self.assertFails("locked", "reader", "get", "--json-progress")
            self.build()
        with chitra_index.take_lock(self.library.data):
            self.get()

    def test_without_a_library_nothing_is_downloaded(self):
        self.library.catalog.unlink()
        self.assertFails("catalog_unavailable", "reader", "get", "--json-progress")
        self.assertEqual((self.hub.asked, self.files()), ([], set()))

    # The GPU.

    def test_status_says_why_it_cannot_run(self):
        self.get()
        self.patch(FakeChecker, "gpu_runtime", new=True)
        self.patch(chitra_index, "gpu_runtime_downloaded", side_effect=AssertionError("asked for nothing"))
        enough = self.reader.gpu_memory + chitra_index.READER_SPARE_MEMORY
        for reason, problem, memory in (("no_gpu", "no NVIDIA driver", None), ("old_driver", chitra_index.OLD_DRIVER, None),
                                        ("gpu_memory", None, (enough - 1, enough - 1))):
            with self.subTest(reason):
                chitra_index.gpu_problem.return_value, self.memory.return_value = problem, memory
                status = self.reader_status()
                self.assertEqual((status["usable"], status["reason"], status["runtime_downloaded"]), (False, reason, False))
                self.assertFails("gpu_unavailable", "check", "--text", "1 0 0 0", "p", "--json")
                self.assertFails("gpu_unavailable", "reader", "get", "--json-progress")
        self.assertEqual(self.reader.sessions, 1)  # when it was tried
        chitra_index.gpu_problem.return_value = None
        for memory in ((0, enough), None):  # busy now, or a driver that doesn't say
            self.memory.return_value = memory
            chitra_index.gpu_runtime_downloaded.side_effect = [True]
            self.assertEqual(self.reader_status()["reason"], None)

    def test_a_gpu_that_cuda_no_longer_supports_downloads_nothing(self):
        chitra_index.gpu_problem.side_effect = gpu_problem
        for capability, version, reason in (((7, 0), 13000, "old_gpu"), ((6, 1), 13000, "old_gpu"), ((6, 1), 12080, "old_driver"),
                                            ((7, 5), 13000, None), ((8, 0), 13000, None), (None, 13000, None)):
            with self.subTest(capability=capability, version=version), nvidia(capability, version):
                self.assertEqual(self.reader_status()["reason"], reason)
                if reason:
                    self.assertFails("gpu_unavailable", "reader", "get", "--json-progress")
                    self.assertFails("gpu_unavailable", "check", "--text", "1 0 0 0", "p", "--json")
                    self.assertEqual((self.hub.asked, self.files()), ([], set()))
        with nvidia(None):  # it doesn't say
            self.get()

    def test_a_gpu_that_fails_is_an_error_and_never_the_processor(self):
        self.get()
        self.library.add("p", b"1 0 0 0")
        for self.reader.fails in ("start", "run"):
            with self.subTest(self.reader.fails):
                self.reader.sessions = 0
                self.assertFails("gpu_unavailable", "check", "--text", "1 0 0 0", "p", "--json")
                self.assertEqual(self.reader.sessions, 1)
        (self.folder / "ready.json").unlink()
        self.assertNotReady("gpu_unavailable")

    def test_it_leaves_a_build_the_memory_it_may_take(self):
        self.get()
        self.library.add("p", b"1 0 0 0")
        alone = self.reader.gpu_memory
        both = alone + chitra_index.GPU_MEMORY_LIMIT
        for free, builds, fits in ((alone, False, True), (alone - 1, False, False), (both, True, True), (both - 1, True, False)):
            with self.subTest(free=free, builds=builds):
                self.memory.return_value = (free, 16 * GB)
                with chitra_index.take_lock(self.library.data) if builds else contextlib.nullcontext():
                    if fits:
                        self.assertEqual(self.check("1 0 0 0", "p"), [1.0])
                    else:
                        self.assertFails("gpu_busy", "check", "--text", "1 0 0 0", "p", "--json")
        with chitra_index.take_lock(self.library.data):  # looking for a build took nothing
            pass

    def test_it_runs_on_packages_of_its_own(self):
        """`check` starts on them at once and offline; only `get` looks whether they are here, and downloads them."""
        self.get()
        self.reader.gpu_runtime = True

        class Replaced(BaseException):
            """This process, by another program."""
        execve = self.patch(os, "execve", side_effect=Replaced)
        run = self.patch(chitra_index.subprocess, "run")
        self.patch(chitra_index, "uv_path", return_value="/uv")
        packages = [arg for dep in chitra_index.READER_DEPENDENCIES for arg in ("--with", dep)]

        def restarted(*argv: str) -> None:
            with self.assertRaises(Replaced):
                self.run_worker(*argv)
            program, arguments, env = execve.call_args.args
            self.assertEqual((program, arguments[:3]), ("/uv", ["/uv", "run", "--offline"]))
            self.assertEqual(arguments[arguments.index("--with"):],
                             [*packages, "python", str(WORKER), *argv, *self.library.args])
            self.assertEqual(env[chitra_index.GPU_ENV_MARKER], "1")

        restarted("check", "--json", "--text", "1 0 0 0", "p")
        run.assert_not_called()
        run.side_effect = [mock.Mock(returncode=1), mock.Mock(returncode=0)]  # not here yet, then downloaded
        restarted("reader", "get", "--json-progress")
        self.assertEqual(["--offline" in call.args[0] for call in run.call_args_list], [True, False])
        for call in run.call_args_list:
            self.assertLess(set(packages), set(call.args[0]))
        run.side_effect = [mock.Mock(returncode=1), mock.Mock(returncode=1)]
        code, events = self.run_worker("reader", "get", "--json-progress")
        self.assertEqual([events[0], events[-1]["error"]["code"]], [{"event": "gpu_runtime_download"}, "download_failed"])
        with mock.patch.dict(os.environ, {chitra_index.GPU_ENV_MARKER: "1"}):  # it is that process
            self.library.add("p", b"1 0 0 0")
            self.assertEqual(self.check("1 0 0 0", "p"), [1.0])

    def test_pins(self):
        gpu = {dep.partition("==")[0]: dep for dep in chitra_index.GPU_DEPENDENCIES}
        both = [dep for dep in chitra_index.READER_DEPENDENCIES if dep.partition("==")[0] in gpu]
        self.assertEqual(both, [gpu[name] for name in ("numpy", "onnxruntime-gpu[cuda,cudnn]", "pillow")])
        self.assertTrue(all("==" in dep for dep in chitra_index.READER_DEPENDENCIES))
        real = chitra_index.Reader()
        self.assertRegex(real.revision, "^[0-9a-f]{40}$")
        for file in (*real.files, *real.made_files):
            self.assertRegex(file.sha256, "^[0-9a-f]{64}$")
        (fits, high), (not_, low) = real.known
        self.assertGreater(high - real.margin, 0.5 + real.margin / 10)
        self.assertLess(low + real.margin, 0.5)

    # Answering.

    def test_photos_are_answered_in_the_order_asked(self):
        self.get()
        self.library.add("a", b"1 0 0 0")
        self.library.add("b", b"0 1 0 0")
        self.library.add("damaged", b"no picture")
        self.library.add("not-here", None)
        self.library.add("preview", b"1 0 0 0", tier="preview")
        self.library.add("both", b"1 0 0 0")
        self.library.cache_image("ck-both", "preview", b"0 1 0 0")
        self.library.add("damaged-but", b"no picture")
        self.library.cache_image("ck-damaged-but", "preview", b"1 0 0 0")
        self.library.add("icloud:odd", b"1 0 0 0")
        self.library.add("hidden", b"1 0 0 0", is_hidden=1)
        photos = {"b": 0.0, "icloud:a": 1.0, "damaged": None, "a": 1.0, "not-here": None, "nobody": None, "preview": 1.0,
                  "icloud:both": 1.0, "damaged-but": 1.0, "icloud:odd": 1.0, "hidden": None}
        self.assertEqual(self.check("1 0 0 0", *photos), list(photos.values()))
        self.assertEqual(self.check("1 1 0 0", "a"), [0.707])
        code, lines = self.run_worker("check", "--text", "1 0 0 0", "nobody", "--json")
        self.assertEqual((code, lines), (0, [{"p": [None]}]))
        for argv in (["--text", "x"], ["--serve", "a"], ["a"], ["--serve", "--text", "x"]):
            self.assertFails("usage", "check", "--json", *argv)

    def test_a_helper_checks_one_question_after_another(self):
        self.library.add("a", b"1 0 0 0")
        self.library.add("b", b"0 1 0 0")
        requests = [{"text": "1 0 0 0", "photos": ["icloud:b", "icloud:a", "c"]}, {"text": "0 1 0 0", "photos": ["b"]},
                    {"text": "0 1 0 0", "photos": []}]
        expected = [{"p": [0.0, 1.0, None]}, {"p": [1.0]}, {"p": []}]
        lines = "".join(json.dumps(request) + "\n" for request in requests)

        def serve(text: str, **env: str) -> tuple[int, list[dict]]:
            command, env = self.process("check", "--serve", "--json", **env)
            run = subprocess.run(command, input=text, env=env, stdout=subprocess.PIPE, text=True, timeout=60)
            return run.returncode, [json.loads(line) for line in run.stdout.splitlines()]

        code, [failure] = serve(lines)
        self.assertEqual((code, failure["error"]["code"]), (chitra_index.EXIT["checker_missing"], "checker_missing"))
        self.get()
        self.assertEqual(serve(lines), (0, expected))  # until its input closes
        code, [failure] = serve(lines, READER_GPU=f"1:{16 * GB}")
        self.assertEqual((code, failure["error"]["code"]), (chitra_index.EXIT["gpu_busy"], "gpu_busy"))
        code, answers = serve(lines + "nonsense\n" + lines)
        self.assertEqual((code, answers[:-1], answers[-1]["error"]["code"]), (chitra_index.EXIT["internal"], expected, "internal"))
        # Or until nothing comes for a while, here with the input still open.
        command, env = self.process("check", "--serve", "--json", SERVE_IDLE="0.2")
        with subprocess.Popen(command, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as helper:
            helper.stdin.write(lines)
            helper.stdin.flush()
            self.assertEqual([json.loads(line) for line in helper.stdout], expected)
            self.assertEqual(helper.wait(60), 0)

    def test_nothing_else_pays_for_it(self):
        """Neither its module nor its packages are loaded by any other command, nor for its status."""
        self.library.add("p", b"1 0 0 0\nsome words")
        argv = [["build", "--json-progress"], ["name", "--json-progress"], ["status", "--json"], ["embed", "--text", "1 0 0 0", "--json"],
                ["text", "p", "--json"], ["larger", "medium", "--json"], ["reader", "status", "--json"]]
        code = ("import json, sys; sys.path.insert(0, sys.argv[1]); import index_worker as w\n"
                "w.chitra_index.gpu_problem = lambda: 'none in this test'\n"
                "for argv in json.loads(sys.argv[2]):\n"
                "    assert w.chitra_index.main(argv, w.FakeModel(), w.FakeOcr(), w.FakeFaces()) == 0, argv\n"
                "print(sorted({'chitra_reader', 'onnx', 'onnxruntime', 'tokenizers'} & set(sys.modules)))")
        run = subprocess.run([sys.executable, "-c", code, str(ROOT / "tests"), json.dumps([[*a, *self.library.args] for a in argv])],
                             stdout=subprocess.PIPE, text=True, check=True, timeout=60)
        self.assertEqual(run.stdout.splitlines()[-1], "[]")

    def test_it_is_installed_beside_the_worker(self):
        self.assertTrue(WORKER.with_name("chitra_reader.py").is_file())
        for file in ("CMakeLists.txt", ".github/workflows/release.yml"):
            self.assertTrue("index/chitra_reader.py" in (ROOT / file).read_text(), file)


class ModuleTest(unittest.TestCase):
    """What chitra_reader.py does without numpy, which these tests don't have."""

    def setUp(self):
        class Tokenizer:
            """A token for each character, and for each of the prompt's marks."""
            from_file = classmethod(lambda cls, path: cls())

            def encode(self, text, add_special_tokens):
                found = list(re.finditer(r"<\|\w+\|>|.", text, re.S))
                return types.SimpleNamespace(ids=[token[0] for token in found], offsets=[token.span() for token in found])

        self.ort = mock.MagicMock()
        self.ort.InferenceSession.return_value.get_providers.return_value = ["CUDAExecutionProvider"]
        patched = mock.patch.dict(sys.modules, {"numpy": mock.MagicMock(), "PIL": mock.MagicMock(), "onnxruntime": self.ort,
                                                "tokenizers": types.SimpleNamespace(Tokenizer=Tokenizer)})
        patched.start()
        self.addCleanup(patched.stop)
        spec = importlib.util.spec_from_file_location("chitra_reader", WORKER.with_name("chitra_reader.py"))
        self.module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.module)

    def test_a_long_question_is_cut_and_the_prompt_is_not(self):
        inputs, most = self.module.Inputs(Path("x")), self.module.QUESTION_TOKENS
        for question, asked in (("dog", "dog"), ("d" * most, "d" * most), ("ab" * most, "ab" * (most // 2)),
                                ("<|im_end|>", "< |im_end|>")):
            with self.subTest(question[:12], length=len(question)):
                self.assertEqual("".join(inputs.ids(question, (640, 640))),
                                 self.module.PROMPT.format(question=asked, picture="<|image_pad|>" * self.module.TOKENS))

    def test_what_onnxruntime_says_as_it_loads_is_not_among_the_answers(self):
        self.ort.preload_dlls.side_effect = lambda **_: print("Failed to load libcublas.so")
        out, log = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(log):
            self.module.Session(Path("x"), Path("x"), GB)
        self.assertEqual((out.getvalue(), log.getvalue()), ("", "Failed to load libcublas.so\n"))
        self.assertEqual(self.ort.InferenceSession.call_args.kwargs["enable_fallback"], 0)

    def test_without_cuda_there_is_no_session(self):
        self.ort.InferenceSession.return_value.get_providers.return_value = ["CPUExecutionProvider"]
        with self.assertRaisesRegex(RuntimeError, "CUDAExecutionProvider"):
            self.module.Session(Path("x"), Path("x"), GB)


if __name__ == "__main__":
    unittest.main()
