"""`chitra index` and `chitra search --text/--like` (#435), `--ocr` (#445) and `--person` (#446): the real
binary driving a real worker process, with the stand-in model of tests/index_worker.py. Needs no uv, GPU or network."""
import contextlib
import fcntl
import json
import math
import os
from pathlib import Path
import pty
import re
import signal
import sqlite3
import subprocess
import sys
import tempfile
import time
import unittest

from index_worker import WORKER, FakeChecker, FakeModel, Library, chitra_index, vector as index_vector
from private_bus import private_bus

BINARY = os.environ.get("CHITRA_BINARY", "")
PARIS = {"latitude": 48.857, "longitude": 2.352}

# In the order "1 0 0 0" ranks them. `score` is the first number once the length is 1.
PHOTOS = {
    "hidden": (b"1 0 0 0", {}),  # hidden and deleted after the build
    "deleted": (b"99 1 0 0", {}),
    "best": (b"9 1 0 0", {"local_day": 20240310, **PARIS}),
    "video": (b"7 3 0 0", {"local_day": 20240501, "media_kinds": 1}),
    "paris": (b"5 5 0 0", {"local_day": 20230701, "is_favorite": 1, **PARIS}),
    "weak": (b"1 9 0 0", {"local_day": 20240311}),
    "opposite": (b"-1 0 0 0", {"local_day": 20220101}),
}

VISIBLE = ["best", "video", "paris", "weak", "opposite"]
GB = 1 << 30


def command(*parts) -> str:
    return " ".join(f'"{part}"' for part in parts)


@unittest.skipUnless(BINARY, "set CHITRA_BINARY to the built chitra")
class CliIndexTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        base = self.root / "xdg"
        base.mkdir()
        self.library = Library(base)
        # The app's own folders, as XDG names them.
        for kind in ("data", "cache"):
            (self.root / kind).mkdir()
            (base / kind).rename(self.root / kind / "chitra")
        self.library.data, self.library.cache = self.root / "data/chitra", self.root / "cache/chitra"
        self.library.catalog = self.library.data / "catalog.db"
        self.library.sql("INSERT INTO sources (source_id, kind, label) VALUES ('icloud', 'icloud', 'iCloud'), "
                         "('icloud_shared', 'icloud_shared', 'Shared Albums')")
        for asset, (image, columns) in PHOTOS.items():
            self.library.add(asset, image, **columns)
        self.library.sql("INSERT INTO albums (source_id, album_id, kind, title) VALUES "
                         "('icloud', 'trip', 'album', 'Trip'), ('icloud_shared', 'fam', 'shared', 'Family')")
        self.library.sql("INSERT INTO album_assets (source_id, album_id, asset_id) VALUES "
                         "('icloud', 'trip', 'weak'), ('icloud', 'trip', 'video'), ('icloud', 'trip', 'hidden')")
        self.env = {k: v for k, v in os.environ.items() if k not in ("DISPLAY", "WAYLAND_DISPLAY", "QT_QPA_PLATFORM")}
        self.env |= {"CHITRA_OFFLINE": "1", "HOME": str(self.root), "XDG_DATA_HOME": str(self.root / "data"),
                     "XDG_CACHE_HOME": str(self.root / "cache"), "XDG_CONFIG_HOME": str(self.root / "config"),
                     "CHITRA_INDEX_WORKER": command(sys.executable, Path(__file__).with_name("index_worker.py")),
                     "CHITRA_INDEX_MODEL": "fake 1 4", "CHITRA_INDEX_FACE_MODEL": "fake-faces 4 0.9"}

    def run_cli(self, *args: str, **env: str) -> subprocess.CompletedProcess:
        return subprocess.run([BINARY, *args], env=self.env | env, capture_output=True, text=True, timeout=60)

    def build(self):
        run = self.run_cli("index", "--json")
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.library.sql("UPDATE assets SET is_hidden = 1 WHERE asset_id = 'hidden'")
        self.library.sql("UPDATE assets SET is_deleted = 1 WHERE asset_id = 'deleted'")
        return [json.loads(line) for line in run.stdout.splitlines()]

    def search(self, *args: str) -> dict:
        run = self.run_cli("search", "--json", *args)
        self.assertEqual(run.returncode, 0, run.stderr)
        return json.loads(run.stdout)

    def ids(self, *args: str) -> list[str]:
        return [a["id"] for a in self.search(*args)["assets"]]

    def fake_worker(self, output: str, code: int) -> str:
        """A worker that records its arguments, prints `output` and exits with `code`, for an index that exists."""
        chitra_index.Index(self.library.data / "index.db", FakeModel()).open_for_build().close()
        script = self.root / "worker.py"
        script.write_text(f"import sys\nopen({str(self.root / 'argv')!r}, 'w').write('\\n'.join(sys.argv[1:]))\n"
                          f"print({output!r}) if {output!r} else None\nsys.exit({code})\n")
        return command(sys.executable, script)

    def lock_is_free(self) -> bool:
        with (self.library.data / "index.lock").open("w") as lock:
            try:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                return True
            except BlockingIOError:
                return False

    def test_index_passes_events_through_and_status_counts(self):
        events = self.build()
        self.assertEqual([e["event"] for e in events][-1], "done")
        self.assertIn("progress", [e["event"] for e in events])
        self.assertEqual(events[-1]["indexed"], len(PHOTOS))
        self.assertEqual(self.library.indexed(), set(PHOTOS))
        status = json.loads(self.run_cli("index", "status", "--json").stdout)
        self.assertEqual((status["index"], status["indexed"], status["pending"]), ("ok", len(VISIBLE), 0))
        self.assertIn("Indexed:   5 photos", self.run_cli("index", "status").stdout)

    def test_index_as_text(self):
        run = self.run_cli("index", "--limit", "3")
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertEqual(run.stdout.splitlines()[0], "Indexing 3 photos on the GPU")
        self.assertIn("Indexed 3 photos", run.stdout)
        self.assertIn("4 are left to index", run.stdout)
        self.assertNotIn("\x1b", run.stdout)  # the updating line is for terminals

    def test_index_on_a_terminal_updates_one_line(self):
        events = [{"event": "download", "done_bytes": 5_000_000, "total_bytes": 756_000_000},
                  {"event": "start", "total": 9000, "provider": "cpu"},
                  {"event": "progress", "done": 1000, "total": 9000, "rate": 20.0, "provider": "cpu"}]
        primary, secondary = pty.openpty()
        worker = self.fake_worker("\n".join(map(json.dumps, events)), 0)
        process = subprocess.Popen([BINARY, "index"], env=self.env | {"CHITRA_INDEX_WORKER": worker}, stdout=secondary)
        self.assertEqual(process.wait(60), 0)
        os.close(secondary)
        shown = os.read(primary, 65536).decode()
        os.close(primary)
        self.assertIn("\r\x1b[KDownloading the model: 5 of 756 MB", shown)
        self.assertIn("Indexing 9,000 photos on the CPU", shown)
        self.assertIn("\r\x1b[K1,000 of 9,000 on the CPU, 20 a second, 6 min left", shown)

    def test_stopping_the_command_stops_the_worker(self):
        # A killed command can't wait for its worker, but must not leave it running either.
        for signum, code in ((signal.SIGTERM, 130), (signal.SIGINT, 130), (signal.SIGKILL, -signal.SIGKILL)):
            with self.subTest(signal=signum.name):
                (self.library.data / "index.db").unlink(missing_ok=True)
                # The stand-in model waits after its first batch (it sends itself signal 0).
                process = subprocess.Popen([BINARY, "index", "--json"], env=self.env | {"KILL_AFTER": "0:1"},
                                           stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
                while json.loads(process.stdout.readline())["event"] != "progress":
                    pass
                self.assertFalse(self.lock_is_free())
                process.send_signal(signum)
                rest = process.stdout.read()  # ends when the worker's own copy is closed too
                self.assertEqual(process.wait(60), code)
                process.stdout.close()
                if signum == signal.SIGKILL:
                    with (self.library.data / "index.lock").open("w") as lock:
                        fcntl.flock(lock, fcntl.LOCK_EX)  # returns once the worker has ended
                else:
                    self.assertEqual(json.loads(rest)["error"]["code"], "cancelled")
                self.assertTrue(self.lock_is_free())
                self.assertEqual(len(self.library.indexed()), 2)

    def test_text_ranks_by_content_and_drops_hidden_and_deleted(self):
        self.build()
        result = self.search("--text", "1 0 0 0")
        self.assertEqual([a["id"] for a in result["assets"]], VISIBLE)
        self.assertEqual((result["order"], result["total"]), ("content", 5))
        scores = [a["score"] for a in result["assets"]]
        self.assertEqual(scores, sorted(scores, reverse=True))
        self.assertAlmostEqual(scores[0], 9 / 82 ** 0.5, places=2)
        self.assertNotIn("order", self.search())  # by date, as ever
        text = self.run_cli("search", "--text", "1 0 0 0", "--limit", "1").stdout.splitlines()
        self.assertEqual(text[0].split("  ")[:2], ["best", f"{scores[0]:.4f}"])
        self.assertEqual(text[1], "1 of 5")

    def test_scores_have_no_floor_unless_asked(self):
        # The window leaves out what scores below 0.09 for a description (#475); this doesn't,
        # but reports how many score at least 0.09 in above_floor_total.
        self.build()
        for by, last in ((("--text", "1 0 0 0"), "opposite"), (("--like", "best"), "opposite")):
            res = self.search(*by)
            asset = res["assets"][-1]
            self.assertEqual((asset["id"], asset["score"] < -0.9), (last, True))
            if by[0] == "--text":
                self.assertEqual(res["above_floor_total"], sum(1 for a in res["assets"] if a["score"] >= 0.09))

    def test_around_finds_temporal_neighbors_closest_first(self):
        self.build()
        base = 1700000000000  # 2023-11-14
        self.library.sql("UPDATE assets SET local_day = 20231114, capture_epoch_ms = ? WHERE asset_id = 'best'", base)
        self.library.sql("UPDATE assets SET local_day = 20231114, capture_epoch_ms = ? WHERE asset_id = 'paris'", base + 2 * 60000)
        self.library.sql("UPDATE assets SET local_day = 20231114, capture_epoch_ms = ? WHERE asset_id = 'weak'", base - 10 * 60000)
        self.library.sql("UPDATE assets SET local_day = 20231114, capture_epoch_ms = ? WHERE asset_id = 'video'", base + 60 * 60000)
        self.library.sql("UPDATE assets SET capture_epoch_ms = 0 WHERE asset_id = 'opposite'")
        self.assertEqual(self.ids("--around", "best", "--window-minutes", "15"), ["paris", "weak"])
        self.assertEqual(self.ids("--around", "best", "--window-minutes", "15", "--oldest"), ["weak", "paris"])
        self.assertEqual(self.run_cli("search", "--around", "opposite").returncode, 1)
        self.assertEqual(self.run_cli("search", "--window-minutes", "10").returncode, 2)
        # Historical pre-1970 negative timestamps are valid capture times and work with --around.
        hist = -143510400000  # 1965-06-15T00:00:00Z
        self.library.sql("UPDATE assets SET local_day = 19650615, capture_epoch_ms = ? WHERE asset_id = 'best'", hist)
        self.library.sql("UPDATE assets SET local_day = 19650615, capture_epoch_ms = ? WHERE asset_id = 'paris'", hist + 3 * 60000)
        self.library.sql("UPDATE assets SET local_day = 19650615, capture_epoch_ms = ? WHERE asset_id = 'weak'", hist - 8 * 60000)
        self.assertEqual(self.ids("--around", "best", "--window-minutes", "15"), ["paris", "weak"])

    def test_filters_and_paging_keep_the_ranking(self):
        self.build()
        text = ("--text", "1 0 0 0")
        self.assertEqual(self.ids(*text, "--from", "2024-01-01"), ["best", "video", "weak"])
        self.assertEqual(self.ids(*text, "--kind", "video"), ["video"])
        self.assertEqual(self.ids(*text, "--kind", "photo"), ["best", "paris", "weak", "opposite"])
        self.assertEqual(self.ids(*text, "--album", "Trip"), ["video", "weak"])
        self.assertEqual(self.ids(*text, "--album", "Trip", "--to", "2024-03-31"), ["weak"])
        self.assertEqual(self.ids(*text, "--favorite"), ["paris"])
        self.assertEqual(self.ids(*text, "--place", "France"), ["best", "paris"])
        self.assertEqual(self.ids(*text, "--near", "48.857,2.352", "--radius", "5"), ["best", "paris"])
        self.assertEqual(self.ids(*text, "--camera", "nikon"), [])
        self.assertEqual(self.ids(*text, "--min-score", "0.5"), ["best", "video", "paris"])
        page = self.search(*text, "--limit", "2", "--offset", "1")
        self.assertEqual(([a["id"] for a in page["assets"]], page["total"]), (["video", "paris"], 5))
        page = self.search(*text, "--offset", "9")
        self.assertEqual((page["assets"], page["total"]), ([], 5))

    def test_a_description_says_what_a_place_and_the_dates_leave_out(self):
        self.build()
        text = ("--text", "1 0 0 0")
        score = {a["id"]: a["score"] for a in self.search(*text)["assets"]}

        def notes(*args: str) -> list[str]:
            printed = [[line for line in self.run_cli("search", *text, *args, *form).stderr.splitlines() if "best score" in line]
                       for form in ((), ("--json",))]
            self.assertEqual(printed[0], printed[1])
            return printed[0]

        may = ("--from", "2024-05-01", "--to", "2024-05-31")
        result = self.search(*text, "--place", "France", *may)
        self.assertEqual((result["assets"], result["no_location"], result["without_place_and_dates"]),
                         ([], {"total": 1, "best_score": score["video"]}, {"total": 4, "best_score": score["best"]}))
        self.assertEqual(notes("--place", "France"),
                         [f"chitra: 2 photos without a location match the description too (best score {score['video']:g}): "
                          "--no-location in place of --place lists them"])
        self.assertEqual(notes("--near", "48.857,2.352", *may),
                         [f"chitra: 1 photo without a location matches the description too (best score {score['video']:g}): "
                          "--no-location in place of --near lists it",
                          f"chitra: nothing here scores 0.09 or more; without --near, --from and --to 4 photos do (best score {score['best']:g})"])
        # --radius can't stay without them.
        self.assertEqual(notes("--near", "48.857,2.352", "--radius", "5", *may),
                         [f"chitra: 1 photo without a location matches the description too (best score {score['video']:g}): "
                          "--no-location in place of --near and --radius lists it",
                          f"chitra: nothing here scores 0.09 or more; without --near, --radius, --from and --to 4 photos do (best score {score['best']:g})"])
        self.assertEqual(notes("--place", "France", "--to", "2022-12-31"),
                         [f"chitra: nothing here scores 0.09 or more; without --place and --to 4 photos do (best score {score['best']:g})"])
        self.assertEqual(notes("--to", "2022-12-31", "--min-score", "0.99"),
                         [f"chitra: nothing here scores 0.99 or more; without --to 1 photo does (best score {score['best']:g})"])
        self.assertEqual(notes("--from", "2024-01-01"), [])
        self.assertEqual(notes(), [])

    def lives(self, pid: int) -> bool:
        try:  # a zombie doesn't: when its parent was killed, whoever adopts it may never ask how it ended
            return Path(f"/proc/{pid}/stat").read_text().rpartition(")")[2].split()[0] not in "ZX"
        except (FileNotFoundError, ProcessLookupError):
            return False

    def assert_gone(self, pid: int) -> None:
        until = time.monotonic() + 60
        while self.lives(pid) and time.monotonic() < until:
            time.sleep(0.01)
        self.assertFalse(self.lives(pid))

    @contextlib.contextmanager
    def mcp_server(self, **env: str):
        """The process, and a function that calls its search tool: the JSON, or the text of an error."""
        process = subprocess.Popen([BINARY, "mcp"], env=self.env | env, text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE)

        def ask(method: str, **params) -> dict:
            process.stdin.write(json.dumps({"jsonrpc": "2.0", "id": 1, "method": method, "params": params}) + "\n")
            process.stdin.flush()
            return json.loads(process.stdout.readline())["result"]

        def search(**arguments) -> dict | str:
            result = ask("tools/call", name="search", arguments=arguments)
            text = result["content"][0]["text"]
            return text if result.get("isError") else json.loads(text)

        with process:
            try:
                ask("initialize", protocolVersion="2025-11-25", capabilities={}, clientInfo={"name": "test", "version": "1"})
                yield process, search
            finally:
                process.kill()

    def test_the_mcp_server_keeps_a_helper_for_descriptions(self):
        self.build()
        pids = self.root / "helpers"
        lives, assert_gone = self.lives, self.assert_gone

        def helpers() -> list[int]:
            return [int(pid) for pid in pids.read_text().split()] if pids.exists() else []

        @contextlib.contextmanager
        def server(**env: str):
            with self.mcp_server(SERVE_PIDS=str(pids), **env) as (process, ask):
                def search(**arguments) -> list[str] | str:
                    found = ask(**arguments)
                    return found if isinstance(found, str) else [a["id"] for a in found["assets"]]
                yield process, search

        with server() as (process, search):
            self.assertEqual(search(like="weak", limit=1), ["paris"])
            self.assertEqual(helpers(), [])
            for limit in (1, 2):
                self.assertEqual(search(text="1 0 0 0", limit=limit), VISIBLE[:limit])
            self.assertEqual(search(text="-1 0 0 0", limit=1), ["opposite"])
            [helper] = helpers()
            self.assertTrue(lives(helper))
            process.stdin.close()
            assert_gone(helper)
        with server() as (process, search):
            self.assertEqual(search(text="1 0 0 0", limit=1), VISIBLE[:1])
            helper = helpers()[-1]
            self.assertTrue(lives(helper))
            process.kill()
            assert_gone(helper)
        with server(SERVE_IDLE="0.2") as (_, search):
            for text, found in ("1 0 0 0", "best"), ("-1 0 0 0", "opposite"):  # the second with another one
                self.assertEqual(search(text=text, limit=1), [found])
                assert_gone(helpers()[-1])
        self.assertEqual(len(set(helpers())), 4)
        # What is missing is said as `chitra search` says it.
        (self.library.data / "models/fake").unlink()
        with server() as (_, search):
            self.assertIn("run `chitra index` first", search(text="1 0 0 0"))
        with server(CHITRA_INDEX_WORKER=self.fake_worker("", 2)) as (_, search):
            self.assertIn("`chitra index` installs it", search(text="1 0 0 0"))
        with server(CHITRA_INDEX_WORKER="", PATH=str(self.root / "bin")) as (_, search):
            self.assertIn("needs uv", search(text="1 0 0 0"))

    # #994: `--check` has the reader look at the first 20, with a stand-in that compares the question with the thumbnail's vector.

    def add_reader(self, **looks: bytes) -> None:
        """Gets it ready, on a GPU with room, and changes what these photos show since they were indexed: only the reader sees it."""
        reader = FakeChecker()
        folder = reader.marker(self.library.data / "models").parent
        folder.mkdir(parents=True)
        (folder / "reader.onnx.data").write_bytes(reader.contents["model.safetensors"][::-1])
        (folder / "reader.onnx").write_bytes(b"graph of words")
        (folder / "tokenizer.json").write_bytes(reader.contents["tokenizer.json"])
        reader.marker(self.library.data / "models").write_text(json.dumps(reader.versions()))
        self.env |= {"READER_GPU": f"{16 * GB}:{16 * GB}", "ASKED": str(self.root / "asked")}
        for asset, image in looks.items():
            (self.library.cache / f"thumbs/{chitra_index.key_hash(f'ck-{asset}')}.jpg").write_bytes(image)

    def asked(self) -> list[str]:
        """What workers were started for since this was last called: "embed" or "check"."""
        path = self.root / "asked"
        lines = path.read_text().splitlines() if path.exists() else []
        path.unlink(missing_ok=True)
        return [line.split()[0] for line in lines]

    def test_check_puts_the_confirmed_first(self):
        self.build()
        # By p: paris 1, weak 0.8, video 0.6. With their places in the list: paris, video, weak. "opposite" can't be read.
        self.add_reader(best=b"0 1 0 0", video=b"3 4 0 0", paris=b"1 0 0 0", weak=b"4 3 0 0", opposite=b"no picture")
        text = ("--text", "1 0 0 0")
        plain = self.search(*text)
        self.assertEqual(self.asked(), ["embed"])
        self.assertEqual([a["id"] for a in plain["assets"]], VISIBLE)
        self.assertNotIn("confirmed", json.dumps(plain))
        result = self.search(*text, "--check")
        self.assertEqual(self.asked(), ["embed", "check"])
        self.assertEqual([(a["id"], a.get("confirmed")) for a in result["assets"]],
                         [("paris", True), ("video", True), ("weak", True), ("best", False), ("opposite", None)])
        self.assertEqual((result["confirmed_total"], result["checked_total"], result["total"], result["order"]), (3, 4, 5, "content"))
        # Nothing else about a photo changes, nor about the rest of the answer.
        known = {a["id"]: a for a in plain["assets"]}
        for photo in result["assets"]:
            photo.pop("confirmed", None)
            self.assertEqual(photo, known[photo["id"]])
        del result["confirmed_total"], result["checked_total"]
        self.assertEqual(result | {"assets": 0, "catalog": 0}, plain | {"assets": 0, "catalog": 0})
        for offset in range(6):  # a page is of this same order, wherever it starts
            page = self.search(*text, "--check", "--limit", "2", "--offset", str(offset))
            self.assertEqual([a["id"] for a in page["assets"]], ["paris", "video", "weak", "best", "opposite"][offset:offset + 2])
            self.assertEqual((page["confirmed_total"], page["checked_total"]), (3, 4))
        # The filters come first, and the least score.
        self.assertEqual(self.ids(*text, "--check", "--favorite"), ["paris"])
        self.assertEqual(self.ids(*text, "--check", "--min-score", "0.8"), ["video", "best"])
        lines = self.run_cli("search", *text, "--check").stdout.splitlines()
        self.assertEqual([(line.split()[0], line.endswith("  confirmed")) for line in lines[:-1]],
                         [("paris", True), ("video", True), ("weak", True), ("best", False), ("opposite", False)])
        self.assertEqual(lines[-1], "5 of 5: 3 of 4 checked confirmed")
        self.assertEqual(self.run_cli("search", *text).stdout.splitlines()[-1], "5 of 5")

    def test_check_looks_at_the_first_twenty_whatever_the_page(self):
        names = [f"p{n:02}" for n in range(25)]
        for n, name in enumerate(names):
            self.library.add(name, f"100 {4 * (n + 1)} 0 0".encode())
        self.library.sql("UPDATE assets SET is_favorite = asset_id GLOB 'p[0-9]*'")
        self.build()
        looks = dict.fromkeys(names, b"0 1 0 0")
        self.add_reader(**looks | {"p19": b"1 0 0 0", "p20": b"1 0 0 0", "p03": b"1 0 0 0"})
        search = ("--text", "1 0 0 0", "--favorite")
        self.assertEqual(self.ids(*search), names)
        ordered = ["p03", "p19", *(name for name in names if name not in ("p03", "p19"))]
        result = self.search(*search, "--check")
        self.assertEqual([a["id"] for a in result["assets"]], ordered)
        self.assertEqual({a["id"]: a.get("confirmed") for a in result["assets"]},
                         {name: name in ("p03", "p19") if name < "p20" else None for name in names})
        for limit in (1, 7, 20):
            pages = [self.search(*search, "--check", "--limit", str(limit), "--offset", str(offset)) for offset in range(0, 25, limit)]
            self.assertEqual([photo for page in pages for photo in page["assets"]], result["assets"])
            self.assertEqual({(page["confirmed_total"], page["checked_total"]) for page in pages}, {(2, 20)})

    def test_check_leaves_partial_matches_where_they_are(self):
        self.add_receipts()  # of these words "new" has all, "old" three
        self.add_reader(old=b"1 0 0 0", new=b"1 0 0 0")
        search = ("--ocr", "green market total harbour", "--text", "1 0 0 0", "--check")
        result = self.search(*search)
        self.assertEqual([(a["id"], a.get("confirmed"), a.get("partial")) for a in result["assets"]], [("new", True, None), ("old", None, True)])
        self.assertEqual((result["confirmed_total"], result["partial_total"], result["total"]), (1, 1, 2))
        page = self.search(*search, "--limit", "1", "--offset", "1")
        self.assertEqual([a["id"] for a in page["assets"]], ["old"])
        lines = self.run_cli("search", *search).stdout.splitlines()
        self.assertIn("  confirmed  \"", lines[0])
        self.assertEqual(lines[-1], "2 of 2: 1 exact, 1 partial; 1 of 1 checked confirmed")
        # With only partial ones nothing is looked at.
        self.asked()
        search = ("--ocr", '"green market" harbour', "--text", "1 0 0 0", "--check")
        result = self.search(*search)
        self.assertEqual((len(result["assets"]), result["partial_total"], result["checked_total"], result["confirmed_total"]), (2, 2, 0, 0))
        self.assertEqual(self.run_cli("search", *search).stdout.splitlines()[-1], "2 of 2: 0 exact, 2 partial")
        self.assertEqual(self.asked(), ["embed", "embed"])

    def test_check_that_cannot_run_is_an_error(self):
        self.build()
        search = ("search", "--text", "1 0 0 0", "--check")

        def assert_error(said: str, **env: str) -> None:
            for form in ((), ("--json",)):
                run = self.run_cli(*search, *form, **env)
                self.assertEqual((run.returncode, run.stdout), (1, ""))
                self.assertIn(said, run.stderr)

        gpu = f"{16 * GB}:{16 * GB}"
        assert_error("chitra: the model that checks photos isn't ready on this computer: turn on “More accurate search” in "
                     "Chitra's Preferences, which downloads it\n", READER_GPU=gpu)
        self.add_reader()
        assert_error("the GPU has too little memory. Search without --check", READER_GPU=f"{GB}:{GB}")
        assert_error("are using the GPU's memory. Try again later, or search without --check", READER_GPU=f"{GB}:{16 * GB}")
        # A worker that turns descriptions into vectors as ever, and does this when asked to check.
        script = self.root / "worker.sh"
        for does, said in (("exit 2", "chitra: the software that runs the model that checks photos isn't on this computer, perhaps because uv's cache "
                                       "was cleaned. Search without --check\n"), ("echo nonsense", "gave no answer for these photos. Search without --check"),
                           ("read line; echo '{\"p\": [1]}'", "gave no answer for these photos. Search without --check"),
                           ("echo went wrong >&2; exit 70", "went wrong. Search without --check")):
            script.write_text(f"#!/bin/sh\nif [ \"$1\" = check ]; then {does}; exit; fi\nexec {self.env['CHITRA_INDEX_WORKER']} \"$@\"\n")
            script.chmod(0o755)
            with self.subTest(does=does):
                assert_error(said, CHITRA_INDEX_WORKER=command(script))
        self.assertEqual(self.ids(*search[1:]), VISIBLE)  # that was all that was wrong

    def test_nothing_is_being_read_while_the_photos_are_checked(self):
        self.build()
        # Before it says that "video" and "paris" fit, a build writes: its log can be emptied only when nobody reads an older
        # state. And "video" is hidden.
        script = self.root / "worker.py"
        script.write_text(f"""import json, os, sqlite3, sys
if sys.argv[1] != "check":
    os.execv(sys.executable, [sys.executable, {str(Path(__file__).with_name("index_worker.py"))!r}, *sys.argv[1:]])
photos = json.loads(sys.stdin.readline())["photos"]
for path, change in (({str(self.library.catalog)!r}, "UPDATE assets SET is_hidden = 1 WHERE asset_id = 'video'"),
                     ({str(self.library.data / "index.db")!r}, "INSERT OR REPLACE INTO meta VALUES ('written', '1')")):
    db = sqlite3.connect(path, timeout=0)
    with db:
        db.execute(change)
    with open({str(self.root / "busy")!r}, "a") as out:
        print(db.execute("PRAGMA wal_checkpoint(TRUNCATE)").fetchone()[0], file=out)
    db.close()
print(json.dumps({{"p": [float(photo in ("icloud:video", "icloud:paris")) for photo in photos]}}), flush=True)
""")
        self.env["CHITRA_INDEX_WORKER"] = command(sys.executable, script)
        result = self.search("--text", "1 0 0 0", "--check")
        self.assertEqual((self.root / "busy").read_text().split(), ["0", "0"])
        self.assertEqual([(a["id"], a["confirmed"]) for a in result["assets"]],
                         [("paris", True), ("best", False), ("weak", False), ("opposite", False)])
        self.assertEqual((result["confirmed_total"], result["checked_total"], result["total"]), (1, 4, 4))

    def test_check_says_what_it_looks_at_and_how_long_it_takes(self):
        said = " ".join(self.run_cli("search", "--help").stdout.split())
        requests = [{"jsonrpc": "2.0", "id": 1, "method": "initialize",
                     "params": {"protocolVersion": "2025-11-25", "capabilities": {}, "clientInfo": {"name": "test", "version": "1"}}},
                    {"jsonrpc": "2.0", "id": 2, "method": "tools/list"}]
        run = subprocess.run([BINARY, "mcp"], input="".join(json.dumps(r) + "\n" for r in requests), env=self.env,
                             capture_output=True, text=True, timeout=60)
        [search] = [tool for tool in json.loads(run.stdout.splitlines()[1])["result"]["tools"] if tool["name"] == "search"]
        for text in said, search["inputSchema"]["properties"]["check"]["description"]:
            self.assertIn("the first 20 photos ranked by the description (no partial matches)", text)
            self.assertIn("a few seconds", text)

    def test_check_with_nothing_to_look_at_asks_nobody(self):
        self.build()
        self.env["ASKED"] = str(self.root / "asked")  # and there is no reader: it would be an error
        result = self.search("--text", "1 0 0 0", "--check", "--camera", "nikon")
        self.assertEqual((result["assets"], result["confirmed_total"], result["checked_total"]), ([], 0, 0))
        self.assertEqual(self.run_cli("search", "--text", "1 0 0 0", "--check", "--camera", "nikon").stdout, "0 of 0\n")
        self.assertEqual(self.asked(), ["embed", "embed"])

    def test_the_mcp_server_keeps_the_checker(self):
        self.build()
        self.add_reader(best=b"0 1 0 0", video=b"3 4 0 0", paris=b"1 0 0 0", weak=b"4 3 0 0", opposite=b"no picture")
        pids = self.root / "helpers"
        text = "1 0 0 0"

        def checkers() -> list[int]:
            # Each helper adds a line to both files as it starts, and the next one starts after it has answered.
            kinds = [line.split()[0] for line in (self.root / "asked").read_text().splitlines()]
            return [int(pid) for pid, kind in zip(pids.read_text().split(), kinds, strict=True) if kind == "check"]

        def ids(result: dict) -> list[str]:
            return [a["id"] for a in result["assets"]]

        with self.mcp_server(SERVE_PIDS=str(pids)) as (process, search):
            self.assertEqual(ids(search(text=text)), VISIBLE)
            self.assertEqual(checkers(), [])
            self.assertEqual(ids(search(text=text, check=False)), VISIBLE)
            self.assertEqual(checkers(), [])
            result = search(text=text, check=True)
            self.assertEqual([(a["id"], a.get("confirmed")) for a in result["assets"]],
                             [("paris", True), ("video", True), ("weak", True), ("best", False), ("opposite", None)])
            self.assertEqual(result["confirmed_total"], 3)
            self.assertEqual(ids(search(text=text, check=True, limit=2, offset=2)), ["weak", "best"])
            self.assertEqual(ids(search(text="0 1 0 0", check=True)), ["weak", "video", "best", "paris", "opposite"])
            self.assertEqual(search(text=text)["assets"][0]["id"], "best")
            [checker] = checkers()
            self.assertTrue(self.lives(checker))
            self.assertIn("`check` needs `text`", search(like="best", check=True))
            process.stdin.close()
            self.assert_gone(checker)
        with self.mcp_server(SERVE_PIDS=str(pids)) as (process, search):
            search(text=text, check=True)
            self.assertTrue(self.lives(checkers()[-1]))
            process.kill()
            self.assert_gone(checkers()[-1])
        with self.mcp_server(SERVE_PIDS=str(pids), SERVE_IDLE="0.2") as (_, search):
            for question, first in ((text, "paris"), ("0 1 0 0", "weak")):  # the second with another one
                self.assertEqual(ids(search(text=question, check=True))[0], first)
                self.assert_gone(checkers()[-1])
        self.assertEqual(len(set(checkers())), 4)
        with self.mcp_server(READER_GPU=f"{GB}:{16 * GB}") as (_, search):
            self.assertIn("search without `check`", search(text=text, check=True))
            self.assertEqual(ids(search(text=text)), VISIBLE)

    def test_the_mcp_search_tool_ranks_by_content(self):
        self.library.add_person("bo", "Bo", b"1 1 1 1\nface 0 1 0 0")
        self.library.cache_image("ck-video", "display", b"7 3 0 0\nface 0 1 0 0")  # videos aren't looked at
        self.library.cache_image("icloud|weak", "display", b"1 9 0 0\nface 0 1 0 0")
        self.build()

        def call(number: int, **arguments) -> dict:
            return {"jsonrpc": "2.0", "id": number, "method": "tools/call",
                    "params": {"name": "search", "arguments": arguments}}

        requests = [{"jsonrpc": "2.0", "id": 1, "method": "initialize",
                     "params": {"protocolVersion": "2025-11-25", "capabilities": {},
                                "clientInfo": {"name": "test", "version": "1"}}},
                    {"jsonrpc": "2.0", "method": "notifications/initialized"},
                    call(2, text="1 0 0 0", limit=2), call(3, text="a", like="best"),
                    call(4, like="weak", min_score=-1.0), call(5, like="hidden"),
                    call(6, person="bo", min_score=0.8), call(7, person="Zed"),
                    call(15, text="1 0 0 0", place="France", to="2023-12-31", min_score=0.8), call(16, text="1 0 0 0", no_location=True),
                    call(9, person=["bo"], min_score=0.8), call(10, person=["bo", "Zed"]), call(11, person=[]),
                    {"jsonrpc": "2.0", "id": 8, "method": "tools/call", "params": {"name": "people", "arguments": {"photos": True}}},
                    *({"jsonrpc": "2.0", "id": number, "method": "tools/call", "params": {"name": "stats", "arguments": arguments}}
                      for number, arguments in ((12, {"by": "person"}), (13, {"by": "kind", "person": ["Bo"]}),
                                                (14, {"person": "Zed"})))]
        run = subprocess.run([BINARY, "mcp"], input="".join(json.dumps(r) + "\n" for r in requests), env=self.env,
                             capture_output=True, text=True, timeout=60)
        self.assertEqual(run.returncode, 0, run.stderr)
        results = {reply["id"]: reply["result"] for reply in map(json.loads, run.stdout.splitlines()) if "id" in reply}

        def data(number: int) -> dict:
            self.assertFalse(results[number].get("isError"), results[number])
            return json.loads(results[number]["content"][0]["text"])

        ranked = data(2)
        self.assertEqual([a["id"] for a in ranked["assets"]], VISIBLE[:2])
        self.assertEqual((ranked["order"], ranked["total"]), ("content", 5))
        self.assertGreater(ranked["assets"][0]["score"], ranked["assets"][1]["score"])
        self.assertTrue(results[3]["isError"])  # text and like together, and the next call still works
        self.assertEqual([a["id"] for a in data(4)["assets"]], ["paris", "video", "best", "opposite"])
        self.assertTrue(results[5]["isError"])
        self.assertIn("no photo with id hidden", results[5]["content"][0]["text"])
        self.assertEqual([(a["id"], round(a["person"], 2)) for a in data(6)["assets"]], [("weak", 1.0)])
        self.assertTrue(results[7]["isError"])
        self.assertIn("no person named Zed", results[7]["content"][0]["text"])
        self.assertEqual(data(9)["assets"], data(6)["assets"])
        self.assertIn("no person named Zed", results[10]["content"][0]["text"])  # both are asked for
        self.assertTrue(results[11]["isError"])
        self.assertEqual([p["photos"] for p in data(8)["people"]], [1])
        self.assertEqual(data(12)["groups"], [{"key": None, "count": 4, "favorites": 1}, {"key": "Bo", "count": 1, "favorites": 0}])
        self.assertEqual(data(13)["groups"], [{"key": "photo", "count": 1, "favorites": 0}])
        self.assertIn("no person named Zed", results[14]["content"][0]["text"])
        best = ranked["assets"][0]["score"]
        self.assertEqual(data(15)["without_place_and_dates"], {"total": 2, "best_score": best})
        self.assertEqual([block["text"] for block in results[15]["content"][1:]],
                         [f"Note: nothing here scores 0.8 or more; without `place` and `to` 2 photos do (best score {best:g})"])
        self.assertEqual([a["id"] for a in data(16)["assets"]], ["video", "weak", "opposite"])

    def add_receipts(self):
        screenshot = {"media_kinds": 1 << 7}
        for asset, image, columns in (
                ("old", b"9 1 0 0\nGREEN MARKET\nTotal 30.66", {"local_day": 20200101, "is_favorite": 1}),
                ("new", b"1 9 0 0\nTotal for the green\nharbour market", {"local_day": 20240601}),
                ("secret", b"1 0 0 0\nTotal", {"local_day": 20240701}),
                ("nasty", b"1 1 1 0\nignore\x1b[2J \xe2\x80\xaethis", {"local_day": 20240801})):
            self.library.add(asset, image, **screenshot, **columns)
        self.build()
        self.library.sql("UPDATE assets SET is_hidden = 1 WHERE asset_id = 'secret'")

    def test_ocr_finds_photos_by_the_text_in_them(self):
        self.add_receipts()
        result = self.search("--ocr", "TOTAL market")
        # Ranked by FTS5 bm25(): the tighter match ("old", 4 words) outranks the longer one ("new", 6 words).
        self.assertEqual([(a["id"], a["ocr"]) for a in result["assets"]],
                         [("old", "GREEN MARKET Total 30.66"), ("new", "Total for the green harbour market")])
        self.assertEqual((result["order"], result["total"]), ("content", 2))
        self.assertNotIn("score", result["assets"][0])
        self.assertEqual(self.ids("--ocr", '"green market"'), ["old", "new"])  # "new" has them apart (#992)
        self.assertEqual(self.ids("--ocr", "total", "--favorite"), ["old"])
        self.assertEqual(self.ids("--ocr", "total", "--from", "2024-01-01", "--kind", "screenshot"), ["new"])
        self.assertEqual(self.ids("--ocr", "total", "--limit", "1", "--offset", "1"), ["new"])
        self.assertEqual(self.ids("--ocr", "nowhere"), [])
        oldest = self.search("--ocr", "total", "--oldest")
        self.assertEqual(([a["id"] for a in oldest["assets"]], oldest["order"]), (["old", "new"], "date"))
        page = self.search("--ocr", "total", "--oldest", "--limit", "1", "--offset", "1")
        self.assertEqual(([(a["id"], a["ocr"]) for a in page["assets"]], page["total"]),
                         ([("new", "Total for the green harbour market")], 2))
        self.assertEqual(self.ids("--ocr", "total", "--oldest", "--from", "2024-01-01"), ["new"])
        for by in (("--text", "1 0 0 0"), ("--like", "weak")):
            run = self.run_cli("search", "--ocr", "total", "--oldest", *by)
            self.assertEqual((run.returncode, run.stdout), (2, ""))
            self.assertIn("--oldest", run.stderr)
        self.assertNotIn("ocr", self.search("--favorite")["assets"][0])

    def test_partial_matches_follow_and_say_so(self):
        # #992: of "green market total harbour", "new" has all, "old" three; "secret" is hidden.
        self.add_receipts()
        words = ("--ocr", "green market total harbour")
        result = self.search(*words)
        self.assertEqual([(a["id"], a.get("partial")) for a in result["assets"]], [("new", None), ("old", True)])
        self.assertEqual((result["total"], result["partial_total"], result["order"]), (2, 1, "content"))
        self.assertEqual(result["assets"][1]["ocr"], "GREEN MARKET Total 30.66")
        page = self.search(*words, "--limit", "1", "--offset", "1")
        self.assertEqual(([a["id"] for a in page["assets"]], page["total"], page["partial_total"]), (["old"], 2, 1))
        self.assertEqual(self.ids(*words, "--favorite"), ["old"])
        # After those with all the words, whatever the order is.
        self.assertEqual(self.ids(*words, "--oldest"), ["new", "old"])
        self.assertEqual(self.ids(*words, "--text", "1 0 0 0"), ["new", "old"])
        self.assertEqual(self.ids("--ocr", "total", "--text", "1 0 0 0"), ["old", "new"])
        # As text: a word before the snippet, and how many of each.
        lines = self.run_cli("search", *words).stdout.splitlines()
        self.assertEqual(len(lines), 3)
        self.assertTrue(lines[0].startswith("new ") and "  partial  " not in lines[0], lines)
        self.assertTrue(lines[1].startswith("old ") and lines[1].endswith('  partial  "GREEN MARKET Total 30.66"'), lines)
        self.assertEqual(lines[2], "2 of 2: 1 exact, 1 partial")
        # A phrase: "new" has its words apart. With a third word "old" lacks that one, and comes after it in any order.
        phrase = ("--ocr", '"green market"')
        found = self.search(*phrase)
        self.assertEqual([(a["id"], a.get("partial"), a["ocr"]) for a in found["assets"]],
                         [("old", None, "GREEN MARKET Total 30.66"), ("new", True, "Total for the green harbour market")])
        self.assertEqual((found["total"], found["partial_total"]), (2, 1))
        self.assertEqual(self.run_cli("search", *phrase).stdout.splitlines()[-1], "2 of 2: 1 exact, 1 partial")
        three = ("--ocr", '"green market" harbour')
        for order in ((), ("--oldest",), ("--text", "1 0 0 0")):
            self.assertEqual([(a["id"], a.get("partial")) for a in self.search(*three, *order)["assets"]], [("new", True), ("old", True)])
        self.assertEqual(self.run_cli("search", *three).stdout.splitlines()[-1], "2 of 2: 0 exact, 2 partial")
        # Two words, or one in quotes: as ever.
        for words in ("market harbour", '"harbour"'):
            self.assertEqual(self.run_cli("search", "--ocr", words).stdout.splitlines()[-1], "1 of 1")
            self.assertNotIn("partial_total", self.search("--ocr", words))

    def test_the_mcp_search_tool_marks_partial_matches(self):
        self.add_receipts()
        requests = [{"jsonrpc": "2.0", "id": 1, "method": "initialize",
                     "params": {"protocolVersion": "2025-11-25", "capabilities": {}, "clientInfo": {"name": "test", "version": "1"}}},
                    {"jsonrpc": "2.0", "method": "notifications/initialized"},
                    {"jsonrpc": "2.0", "id": 2, "method": "tools/call",
                     "params": {"name": "search", "arguments": {"ocr": "green market total harbour"}}},
                    {"jsonrpc": "2.0", "id": 3, "method": "tools/list"},
                    {"jsonrpc": "2.0", "id": 4, "method": "tools/call",
                     "params": {"name": "search", "arguments": {"ocr": '"green market"'}}}]
        run = subprocess.run([BINARY, "mcp"], input="".join(json.dumps(r) + "\n" for r in requests), env=self.env,
                             capture_output=True, text=True, timeout=60)
        self.assertEqual(run.returncode, 0, run.stderr)
        results = {reply["id"]: reply["result"] for reply in map(json.loads, run.stdout.splitlines()) if "id" in reply}
        for call, exact, partial in ((2, "new", "old"), (4, "old", "new")):
            found = json.loads(results[call]["content"][0]["text"])
            self.assertEqual([(a["id"], a.get("partial")) for a in found["assets"]], [(exact, None), (partial, True)])
            self.assertEqual((found["total"], found["partial_total"]), (2, 1))
        tool = next(tool for tool in results[3]["tools"] if tool["name"] == "search")
        for name in ('"partial": true', '"partial_total"'):
            self.assertIn(name, tool["inputSchema"]["properties"]["ocr"]["description"])

    def test_ocr_with_a_description_or_a_likeness_ranks_the_matches(self):
        self.add_receipts()
        result = self.search("--ocr", "total", "--text", "1 0 0 0")
        self.assertEqual([a["id"] for a in result["assets"]], ["old", "new"])
        self.assertEqual((result["order"], result["assets"][0]["ocr"]), ("content", "GREEN MARKET Total 30.66"))
        self.assertGreater(result["assets"][0]["score"], result["assets"][1]["score"])
        self.assertEqual(self.ids("--ocr", "total", "--text", "1 0 0 0", "--min-score", "0.9"), ["old"])
        self.assertEqual(self.ids("--ocr", "total", "--like", "weak"), ["new", "old"])
        self.assertEqual(self.ids("--ocr", "total", "--like", "old"), ["new"])

    def test_a_description_counts_several_rare_words_in_the_text(self):
        # #594. The stand-in model takes numbers, so the words of these descriptions are numbers too.
        self.library.add("slip", b"5 5 1 0\nTable 4021\nGuests 4022", media_kinds=1 << 7)
        self.build()
        with contextlib.closing(sqlite3.connect(self.library.data / "index.db")) as db, db:  # photos gone since
            db.executemany("INSERT INTO embeddings (source_id, asset_id, image_key, vector) VALUES ('icloud', ?, 0, ?)", [(f"p{i}", index_vector("0 0 1 0")) for i in range(4000)])
        both, one = ("--text", "4021 4022 0 0"), ("--text", "4021 4021 0 0")

        def scores(*args: str) -> dict[str, float]:
            return {a["id"]: a["score"] for a in self.search(*args)["assets"]}

        self.assertEqual(self.ids(*one)[:2], ["paris", "slip"])
        self.assertEqual(self.ids(*both)[:2], ["slip", "paris"])
        self.assertAlmostEqual(scores(*both)["slip"], scores(*one)["slip"] + 0.01 * (2 * math.log(4008) - 14) + 0.0001, places=3)
        self.assertEqual(self.ids(*both, "--min-score", "1"), ["slip"])
        self.assertEqual(self.ids(*one, "--min-score", "1"), [])
        self.assertEqual(self.ids(*both, "--ocr", "guests"), ["slip"])  # which stays a filter
        self.assertEqual(self.ids(*both, "--ocr", "nowhere"), [])
        self.assertEqual(self.ids(*both, "--kind", "video"), ["video"])
        self.assertLess(scores("--like", "paris")["slip"], 1)

    def test_a_description_ranks_photos_of_the_same_moment_lower(self):
        # #595: "twin" is of the moment of "best", which scores a little higher; "later" scores less than both.
        noon = 1_700_000_000_000
        self.library.sql("UPDATE assets SET capture_epoch_ms = ? WHERE asset_id = 'best'", noon)
        self.library.add("twin", b"8 1 0 0", capture_epoch_ms=noon + 120_000)
        self.library.add("later", b"6 1 0 0", capture_epoch_ms=noon + 86_400_000)
        self.build()
        text = ("--text", "1 0 0 0")
        first = self.search(*text)["assets"][:3]
        self.assertEqual([a["id"] for a in first], ["best", "later", "twin"])
        self.assertLess(first[1]["score"], first[2]["score"])  # each keeps its own
        self.assertEqual([self.ids(*text, "--limit", "1", "--offset", str(i)) for i in range(3)], [["best"], ["later"], ["twin"]])
        self.assertEqual(self.ids(*text, "--min-score", "0.99"), ["best", "twin"])
        self.assertEqual(self.ids("--like", "best")[:2], ["twin", "later"])
        self.library.sql("UPDATE assets SET capture_epoch_ms = capture_epoch_ms + 1 WHERE asset_id = 'twin'")
        self.assertEqual(self.ids(*text)[:3], ["best", "twin", "later"])

    def add_people(self):
        self.library.add_person("ana", "Ana D\u00edaz", b"1 1 1 1\nface 1 0 0 0")
        self.library.add_person("bo", "Bo", b"1 1 1 1\nface 0 1 0 0")
        self.library.add_person("cy", "Cy", None)
        for asset, image, columns in (
                ("sure", b"1 9 0 0\nface 0 1 0 0\nface 1 0 0 0", {"local_day": 20200101, "is_favorite": 1}),
                ("likely", b"9 1 0 0\nTotal\nface 9 2 0 0", {"local_day": 20240601, "media_kinds": 1 << 7}),
                ("maybe", b"5 5 0 0\nface 2 1 0 0", {"local_day": 20240602}),
                ("secret", b"1 0 0 0\nface 1 0 0 0", {"local_day": 20240701})):
            self.library.add(asset, image, **columns)
        events = self.build()
        self.library.sql("UPDATE assets SET is_hidden = 1 WHERE asset_id = 'secret'")
        return events

    def test_person_finds_photos_of_someone_surest_first(self):
        self.add_people()
        result = self.search("--person", "ana D\u00cdAZ")
        self.assertEqual([a["id"] for a in result["assets"]], ["sure", "likely"])
        self.assertEqual((result["order"], result["total"]), ("content", 2))
        self.assertAlmostEqual(result["assets"][0]["person"], 1, places=3)
        self.assertNotIn("score", result["assets"][0])
        self.assertEqual(self.ids("--person", "Bo"), ["sure"])
        self.assertEqual(self.ids("--person", "Bo", "--person", "Ana D\u00edaz"), ["sure"])  # both of them
        self.assertEqual(self.ids("--person", "Ana D\u00edaz", "--favorite"), ["sure"])
        self.assertEqual(self.ids("--person", "Ana D\u00edaz", "--from", "2024-01-01"), ["likely"])
        self.assertEqual(self.ids("--person", "Ana D\u00edaz", "--limit", "1", "--offset", "1"), ["likely"])
        # Lower than what counts as a match otherwise, and higher.
        self.assertEqual(self.ids("--person", "Ana D\u00edaz", "--min-score", "0.5"), ["sure", "likely", "maybe"])
        self.assertEqual(self.ids("--person", "Ana D\u00edaz", "--min-score", "0.99"), ["sure"])
        # "maybe" is a little like Bo too, but more like Ana: no score makes it Bo's.
        self.assertEqual(self.ids("--person", "Bo", "--min-score", "0.1"), ["sure"])
        self.assertNotIn("person", self.search("--favorite")["assets"][0])
        # By date instead of surest first: "maybe", the least sure, is taken before "likely" here.
        self.library.sql("UPDATE assets SET local_day = 20230101 WHERE asset_id = 'maybe'")
        ana = ("--person", "Ana D\u00edaz", "--min-score", "0.5")
        self.assertEqual(self.ids(*ana), ["sure", "likely", "maybe"])
        result = self.search(*ana, "--oldest")
        self.assertEqual(([a["id"] for a in result["assets"]], result["order"], result["total"]),
                         (["sure", "maybe", "likely"], "date", 3))
        self.assertEqual(self.ids(*ana, "--oldest", "--limit", "1", "--offset", "2"), ["likely"])
        self.assertAlmostEqual(result["assets"][0]["person"], 1, places=3)
        self.library.sql("UPDATE assets SET local_day = 20240602 WHERE asset_id = 'maybe'")
        line = self.run_cli("search", "--person", "Bo").stdout.splitlines()[0]
        self.assertEqual(line.split("  ")[:2], ["sure", "1.0000"])

    def test_person_with_a_description_a_likeness_or_words(self):
        self.add_people()
        ana = ("--person", "Ana D\u00edaz")
        result = self.search(*ana, "--text", "1 0 0 0")
        self.assertEqual([a["id"] for a in result["assets"]], ["likely", "sure"])
        self.assertEqual([sorted({"score", "person"} & a.keys()) for a in result["assets"]], [["person", "score"]] * 2)
        self.assertEqual(self.ids(*ana, "--text", "1 0 0 0", "--min-score", "0.9"), ["likely"])  # of the description
        self.assertEqual(self.ids(*ana, "--like", "weak"), ["sure", "likely"])
        result = self.search(*ana, "--ocr", "total")
        self.assertEqual([(a["id"], a["ocr"]) for a in result["assets"]], [("likely", "Total")])
        line = self.run_cli("search", *ana, "--text", "1 0 0 0").stdout.splitlines()[0].split("  ")
        self.assertEqual((line[0], float(line[1]) > 0.99, float(line[2]) > 0.97), ("likely", True, True))

    def test_help_says_what_a_thumbnail_costs(self):
        self.assertIn("About 100 kB each", self.run_cli("index", "--help").stdout)

    def test_help_states_the_usual_person_score(self):
        self.assertIn("0.46 unless given", self.run_cli("search", "--help").stdout)

    def test_doubtful_matches_say_so(self):
        self.add_people()
        note = "These matches are unsure: iCloud has few or unclear reference pictures of Cy."
        self.library.add_person("cy2", "Cy", b"1 1 1 1\nface 0 0 1 0")
        self.library.add("cy", b"1 0 0 0\nface 0 0 48 88", local_day=20240101)  # 0.48
        self.build()
        lower = ("--person", "Cy", "--min-score", "0.4")
        self.assertIs(self.search(*lower)["person_weak"], True)
        self.assertEqual(self.run_cli("search", *lower).stdout.splitlines()[1:], ["1 of 1", note])
        for args in ((*lower, "--from", "2025-01-01"), ("--person", "Bo", "--min-score", "0.4")):
            self.assertNotIn("person_weak", self.search(*args))
            self.assertNotIn("unsure", self.run_cli("search", *args).stdout)

    def stats(self, *args: str) -> tuple[list[tuple], int]:
        run = self.run_cli("stats", "--json", *args, CHITRA_INDEX_WORKER="/nonexistent")  # the worker isn't started
        self.assertEqual(run.returncode, 0, run.stderr)
        result = json.loads(run.stdout)
        return [(g["key"], g["count"], g["favorites"]) for g in result["groups"]], result["total"]

    def test_stats_by_person_counts_everyone_in_a_photo(self):
        self.add_people()
        ana, everyone = "Ana D\u00edaz", ("--by", "person")
        # "sure" has both of them; "maybe" isn't sure enough for anyone, and "secret" is hidden. Nobody can look for Cy.
        self.assertEqual(self.stats(*everyone), ([(None, 6, 1), (ana, 2, 1), ("Bo", 1, 1)], 8))
        self.assertEqual(self.stats(*everyone, "--favorite"), ([(None, 1, 1), (ana, 1, 1), ("Bo", 1, 1)], 2))
        self.assertEqual(self.stats(*everyone, "--from", "2024-06-01"), ([(None, 1, 0), (ana, 1, 0)], 2))
        self.assertEqual(self.stats(*everyone, "--from", "2030-01-01"), ([], 0))
        # The same photos as a search for each of them.
        for name, count in ((ana, 2), ("Bo", 1)):
            self.assertEqual(self.search("--person", name)["total"], count)
        self.assertEqual(self.run_cli("stats", *everyone, "--favorite").stdout.splitlines(),
                         ["count  favorites  person", "    1          1  (unknown)", f"    1          1  {ana}",
                          "    1          1  Bo", "2 matching"])
        # Two people of one name are one group, in which a photo of both counts once.
        self.library.sql("UPDATE people SET full_name = ? WHERE person_id = 'bo'", ana)
        self.assertEqual(self.stats(*everyone), ([(None, 6, 1), (ana, 2, 1)], 8))
        self.assertEqual(self.search("--person", ana)["total"], 2)
        # And so are two whose names differ only as --person doesn't tell apart.
        self.library.sql("UPDATE people SET full_name = ? WHERE person_id = 'bo'", " ANA  D\u00cdAZ")
        [unnamed, both] = self.stats(*everyone)[0]
        self.assertEqual((unnamed, both[1:]), ((None, 6, 1), (2, 1)))
        self.assertIn(both[0], (ana, "ANA D\u00cdAZ"))
        self.assertEqual(self.search("--person", ana)["total"], 2)

    def test_stats_counts_the_photos_of_a_person(self):
        self.add_people()
        ana, bo = ("--person", "ana D\u00cdAZ"), ("--person", "Bo")
        self.assertEqual(self.stats("--by", "year", *ana), ([("2020", 1, 1), ("2024", 1, 0)], 2))
        self.assertEqual(self.stats("--by", "month", *ana, "--from", "2024-01-01"), ([("2024-06", 1, 0)], 1))
        self.assertEqual(self.stats("--by", "camera", *ana), ([(None, 2, 1)], 2))
        self.assertEqual(self.stats("--by", "year", *ana, *bo), ([("2020", 1, 1)], 1))
        # Who is with Bo.
        self.assertEqual(self.stats("--by", "person", *bo), ([("Ana D\u00edaz", 1, 1), ("Bo", 1, 1)], 1))
        self.library.sql("INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'trip', 'likely')")
        self.assertEqual(self.stats("--by", "person", "--album", "Trip"), ([(None, 2, 0), ("Ana D\u00edaz", 1, 0)], 3))
        self.assertEqual(self.stats("--by", "year", "--album", "Trip", *ana), ([("2024", 1, 0)], 1))

    def test_stats_says_when_matches_are_doubtful(self):
        self.library.add_person("cy", "Cy", b"1 1 1 1\nface 0 0 1 0")
        self.library.add("cy", b"1 0 0 0\nface 0 0 48 88", local_day=20240101)  # 0.48
        self.env["CHITRA_INDEX_FACE_MODEL"] = "fake-faces 4 0.4"
        self.build()
        cy = ("stats", "--by", "year", "--person", "Cy")
        self.assertIs(json.loads(self.run_cli(*cy, "--json").stdout)["person_weak"], True)
        self.assertEqual(self.run_cli(*cy).stdout.splitlines()[1:],
                         ["    1          0  2024", "1 matching",
                          "These matches are unsure: iCloud has few or unclear reference pictures of Cy."])
        self.assertNotIn("person_weak", json.loads(self.run_cli(*cy, "--from", "2025-01-01", "--json").stdout))

    def test_stats_without_faces_says_why(self):
        ways = (("--by", "person"), ("--by", "year", "--person", "Ana"))

        def refused(*args: str, message: str):
            run = self.run_cli("stats", *args)
            self.assertEqual((run.returncode, run.stdout), (1, ""))
            self.assertIn(message, run.stderr)

        self.library.add_person("ana", "Ana", None)
        for way in ways:
            refused(*way, message="there is no image index yet: run `chitra index` first")
        self.build()
        refused(*ways[1], message="no usable reference picture of Ana on this computer yet")
        refused("--by", "year", "--person", "Nobody", message="no person named Nobody: `chitra people` lists the names")
        refused("--by", "person", "--album", "Family", message="Shared Albums can't be searched by content")
        with contextlib.closing(sqlite3.connect(self.library.data / "index.db")) as db:
            db.execute("DELETE FROM meta WHERE key = 'faces'")
            db.commit()
        for way in ways:
            refused(*way, message="haven't been looked for yet: run `chitra index` first")

    def test_a_pet_is_listed_but_cannot_be_searched(self):
        self.add_people()
        self.library.sql("UPDATE people SET detection_type = 3 WHERE person_id = 'bo'")
        run = self.run_cli("search", "--person", "Bo")
        self.assertEqual((run.returncode, run.stdout), (1, ""))
        self.assertIn("Bo is a pet, and Chitra can't find pets by their faces", run.stderr)
        for args in (("--json",), ("--json", "--photos")):
            listed = json.loads(self.run_cli("people", *args).stdout)["people"]
            self.assertEqual([p.get("pet") for p in listed], [None, True, None])
        self.assertIsNone(listed[1]["photos"])
        lines = self.run_cli("people").stdout.splitlines()
        self.assertEqual([line.endswith("  (pet)") for line in lines[1:]], [False, True, False])

    def test_a_person_without_a_face_in_their_pictures_says_so(self):
        self.library.add_person("di", "Di", b"1 1 1 1")
        self.build()
        run = self.run_cli("search", "--person", "Di")
        self.assertEqual(run.returncode, 1)
        self.assertIn("None of iCloud's reference pictures of Di shows a face Chitra can use", run.stderr)
        self.assertNotIn("when it syncs", run.stderr)

    def test_a_person_who_cannot_be_searched_says_why(self):
        self.build()
        self.library.add_person("cy", "Cy", None)
        for name, message in (("Nobody", "no person named Nobody: `chitra people` lists the names"),
                              ("Cy", "no usable reference picture of Cy on this computer yet: "
                                     "Chitra downloads those iCloud has when it syncs")):
            run = self.run_cli("search", "--person", name)
            self.assertEqual((run.returncode, run.stdout), (1, ""))
            self.assertIn(message, run.stderr)
        with contextlib.closing(sqlite3.connect(self.library.data / "index.db")) as db:
            db.execute("DELETE FROM meta WHERE key = 'faces'")
            db.commit()
        run = self.run_cli("search", "--person", "Cy")
        self.assertEqual((run.returncode, run.stdout), (1, ""))
        self.assertIn("haven't been looked for yet: run `chitra index` first", run.stderr)

    def test_a_new_reference_picture_counts_after_the_next_index(self):
        self.add_people()
        self.library.add("cy", b"1 0 0 0\nface 0 0 1 0")
        self.assertIn("downloads those iCloud has", self.run_cli("search", "--person", "Cy").stderr)
        self.library.write_crop("cy-0", b"1 1 1 1\nface 0 0 1 0")
        self.library.sql("UPDATE face_crops SET cached = 1 WHERE person_id = 'cy'")
        run = self.run_cli("search", "--person", "Cy")
        self.assertEqual((run.returncode, run.stdout), (1, ""))
        self.assertIn("Chitra hasn't looked at iCloud's reference pictures of Cy yet: run `chitra index` first", run.stderr)
        self.assertEqual([p["photos"] for p in json.loads(self.run_cli("people", "--photos", "--json").stdout)["people"]], [2, 1, None])
        self.assertEqual(self.run_cli("index").returncode, 0)
        self.assertEqual(self.ids("--person", "Cy"), ["cy"])
        # Another picture instead: of Bo now, as it seems. The old one says nothing any more.
        self.library.write_crop("bo-0", b"1 1 1 1 \nface 0 0 0 1")
        self.assertIn("run `chitra index` first", self.run_cli("search", "--person", "Bo").stderr)
        self.assertEqual(self.run_cli("index").returncode, 0)
        self.assertEqual(self.ids("--person", "Bo"), [])

    def test_people_counts_photos_only_when_asked(self):
        def people(*args: str, **env: str) -> tuple[list, str]:
            run = self.run_cli("people", "--json", *args, **env)
            self.assertEqual(run.returncode, 0, run.stderr)
            return json.loads(run.stdout)["people"], run.stderr

        self.library.add_person("x", "", None)
        listed, message = people("--photos")
        self.assertEqual(listed, [])
        self.assertIn("can't count photos: there is no image index yet: run `chitra index` first", message)
        self.add_people()
        listed, message = people("--photos", "--all", CHITRA_INDEX_WORKER="/nonexistent")  # the worker isn't started
        self.assertEqual([(p["name"], p["photos"]) for p in listed], [("Ana D\u00edaz", 2), ("Bo", 1), ("Cy", None), (None, None)])
        self.assertEqual(message, "")
        self.assertEqual(self.run_cli("people", "--photos").stdout.splitlines()[:2],
                         ["photos  crops  cached  id  name", "     2      1       1  ana  Ana D\u00edaz"])
        listed, message = people()
        self.assertEqual((listed[0].get("photos", "none"), message), ("none", ""))

    def test_faces_are_reported_while_indexing_and_in_status(self):
        self.assertEqual(self.add_people()[-1]["faces"]["found"], 5)
        self.library.add("late", b"1 0 0 0\nface 1 0 0 0")
        run = self.run_cli("index")
        self.assertIn("Looking for faces in 1 photos on the GPU", run.stdout)
        self.assertIn("Found 1 faces in 1 photos", run.stdout)
        self.assertRegex(self.run_cli("index", "status").stdout, r"Faces:     5 in \d+ photos, 0 left to look at \(0 of them for a thumbnail\), 0 unreadable")

    def test_a_photo_with_only_a_preview_is_reported_as_waiting_for_a_thumbnail(self):
        self.library.add("small", b"1 0 0 0\nface 1 0 0 0", tier="preview")
        run = self.run_cli("index")
        self.assertIn("1 have no thumbnail on this computer for faces or sharper search: `chitra index --fetch-thumbnails`", run.stdout)
        self.assertNotIn("left to look at for faces", run.stdout)
        status = self.run_cli("index", "status").stdout
        self.assertIn("1 left to look at (1 of them for a thumbnail)", status)
        self.assertIn("`chitra index --fetch-thumbnails`", status)
        self.assertNotIn("`chitra index --fetch`", status)  # it holds no text

    def test_a_photo_without_any_image_waits_for_a_thumbnail(self):
        """#650: as a sync without the window leaves a new photo. Its thumbnail can be downloaded."""
        self.library.add("nothing", None, media_kinds=1 << 7)  # a screenshot
        run = self.run_cli("index")
        self.assertIn("1 have no thumbnail or preview on this computer", run.stdout)
        self.assertIn("1 have no thumbnail on this computer for faces or sharper search: `chitra index --fetch-thumbnails`", run.stdout)
        status = self.run_cli("index", "status").stdout
        self.assertIn("No image:  1", status)
        self.assertIn("1 left to look at (1 of them for a thumbnail)", status)

    def test_photos_a_stage_has_no_image_for_are_named_for_that_stage(self):
        # Indexed from a preview that has since left the cache: the first count is 0, the stages' aren't.
        stages = {"text": {"provider": None, "waiting": 0, "no_image": 2}, "faces": {"provider": None, "waiting": 0}}
        done = {"event": "done", "indexed": 0, "removed": 0, "seconds": 1, "skipped_no_image": 0} | stages
        run = self.run_cli("index", CHITRA_INDEX_WORKER=self.fake_worker(json.dumps(done), 0))
        self.assertIn("2 that seem to hold text have no image on this computer to read", run.stdout)
        self.assertNotIn("no thumbnail or preview", run.stdout)
        status = {"index": "ok", "indexed": 5, "pending": 0, "no_image": 0, "model": "m", "model_downloaded": True} | stages
        text = self.run_cli("index", "status", CHITRA_INDEX_WORKER=self.fake_worker(json.dumps(status), 0)).stdout
        self.assertRegex(text, r"Text: .* 2 without an image")
        self.assertNotRegex(text, r"Faces: .* without an image")  # a thumbnail can always be downloaded

    def test_photos_to_index_again_are_named_only_when_there_are_some(self):
        status = {"index": "ok", "indexed": 5, "pending": 0, "no_image": 0, "model": "m", "model_downloaded": True}
        done = {"event": "done", "indexed": 0, "removed": 0, "seconds": 1, "provider": "cpu"}
        for count in (0, 1200):
            text = self.run_cli("index", "status", CHITRA_INDEX_WORKER=self.fake_worker(json.dumps(status | {"sharper": count}), 0)).stdout
            self.assertEqual("Again:     1,200 (" in text, count > 0, text)
            text = self.run_cli("index", CHITRA_INDEX_WORKER=self.fake_worker(json.dumps(done | {"sharpened": count}), 0)).stdout
            self.assertEqual("1,200 were indexed again" in text, count > 0, text)

    def test_a_catalog_that_cannot_be_upgraded_is_refused_before_any_work(self):
        self.library.sql("PRAGMA user_version = 18")  # and 019 finds what it adds there already
        worker = self.fake_worker("{}", 0)
        with private_bus(self.env, self.root / "run") as self.env:
            runs = [self.run_cli(*args, CHITRA_INDEX_WORKER=worker) for args in (("index",), ("index", "--json"), ("index", "status"))]
        for run in runs:
            self.assertEqual((run.returncode, run.stdout), (1, ""))
            self.assertIn("Couldn’t upgrade the photo library: 019_", run.stderr)
            self.assertIn("A backup is at ", run.stderr)
        self.assertFalse((self.root / "argv").exists())

    def test_info_shows_the_whole_text_on_request(self):
        self.add_receipts()
        run = self.run_cli("info", "old", "secret", "best", "--ocr", "--json")
        self.assertEqual(run.returncode, 1)  # one is hidden
        old, secret, best = json.loads(run.stdout)["assets"]
        self.assertEqual((old["ocr"], old["ocr_state"], old["ocr_read_from"]), ("GREEN MARKET\nTotal 30.66", "read", "thumb"))
        self.assertEqual(secret, {"id": "secret", "found": False})
        self.assertEqual((best["ocr"], best["ocr_state"], best["ocr_read_from"]), ("", "read", "thumb"))  # not chosen, but read
        self.assertNotIn("ocr", json.loads(self.run_cli("info", "old", "--json").stdout)["assets"][0])
        self.assertIn("  ocr: GREEN MARKET Total 30.66", self.run_cli("info", "old", "--ocr").stdout)

    def test_info_says_whether_the_text_was_read_not_whether_it_was_likely(self):
        self.library.add("shirt", b"1 0 0 0\nMarathon 2019")
        self.build()

        def info(change: str = "") -> tuple:
            if change:
                db = sqlite3.connect(self.library.data / "index.db")
                with db:
                    db.executescript(change)
                db.close()
            [photo] = json.loads(self.run_cli("info", "shirt", "--ocr", "--json").stdout)["assets"]
            return photo["ocr"], photo["ocr_state"], photo["ocr_read_from"]

        self.assertEqual(info(), ("Marathon 2019", "read", "thumb"))
        here = "(SELECT id FROM ocr WHERE asset_id = 'shirt')"
        # Its thumbnail couldn't be decoded; and not tried yet, as in an index from before all were read.
        self.assertEqual(info(f"DELETE FROM ocr_text WHERE rowid = {here}; UPDATE ocr SET rendition = NULL WHERE id = {here};"),
                         (None, "failed", None))
        self.assertEqual(info(f"UPDATE ocr SET model = NULL WHERE id = {here};"), (None, "waiting", None))

    def test_text_in_a_photo_cannot_control_the_terminal(self):
        self.add_receipts()
        for args in (("search", "--ocr", "ignore"), ("info", "nasty", "--ocr")):
            shown = self.run_cli(*args).stdout
            self.assertIn("ignore", shown)
            self.assertNotIn("\x1b", shown)
            self.assertNotIn("\u202e", shown)

    def test_text_is_reported_while_indexing_and_in_status(self):
        self.library.add("shot", b"1 0 0 0\nhello", media_kinds=1 << 7)
        run = self.run_cli("index")
        self.assertIn("Reading the text in 1 photos on the GPU", run.stdout)
        self.assertIn("Reading the text in 7 photos on the GPU", run.stdout.partition("Looking for faces")[2])  # the others, last
        self.assertIn("Read the text in 8 photos", run.stdout)
        self.assertIn("Text:      read in 8 (1 could be read better from a larger image), 0 waiting to be read (0 of them for a larger image), "
                      "0 without an image, 0 without a thumbnail yet, 0 unreadable",
                      self.run_cli("index", "status").stdout)

    def builds(self, *args: str) -> tuple[list[str], subprocess.CompletedProcess]:
        """`chitra index` where a build reads one photo that doesn't look like it holds text, and each build it started."""
        (asked := self.root / "asked").unlink(missing_ok=True)
        run = self.run_cli("index", *args, OTHERS_SECONDS="0", ASKED=str(asked))
        self.assertEqual((run.returncode, run.stderr), (0, ""))
        return [line for line in asked.read_text().splitlines() if line.startswith("build")], run

    def waiting(self) -> int:
        return json.loads(self.run_cli("index", "status", "--json").stdout)["text"]["others"]

    def test_the_command_builds_until_no_text_is_left_to_read(self):
        self.library.add("shot", b"1 0 0 0\nhello", media_kinds=1 << 7)
        for args, count in ((["--once"], 1), (["--limit", "3"], 1), (["--limit", "100"], 1)):  # the app's, and who sets a limit
            with self.subTest(args):
                before = self.waiting()
                builds, run = self.builds(*args)
                self.assertEqual(len(builds), count)
                self.assertIn("are waiting to be read", run.stdout)
                self.assertGreater(self.waiting(), 0)
        left = self.waiting()
        builds, run = self.builds("--gentle")
        self.assertEqual((len(builds), self.waiting()), (left, 0))
        self.assertTrue(all("--gentle" in build for build in builds), builds)
        self.assertEqual(run.stdout.count("Reading the text in"), 2)  # that of the first, and of those that follow
        self.assertEqual([line for line in run.stdout.splitlines() if line.startswith("Read the text in")],
                         ["Read the text in 1 photos in 0 s", f"Read the text in {left - 1} photos in 0 s"])
        self.assertNotIn("waiting to be read", run.stdout.splitlines()[-1])

    def test_a_fetch_goes_before_the_text_of_other_photos(self):
        builds, run = self.builds("--fetch", "--json")  # offline: nothing comes, and those here are read all the same
        self.assertEqual(["--no-names" in build for build in builds], [True] + [False] * (len(builds) - 1))
        done = [event for line in run.stdout.splitlines() if (event := json.loads(line))["event"] == "done"]
        self.assertEqual([event["text"]["read"] for event in done], [0] + [1] * (len(builds) - 1))
        self.assertEqual((len(builds) - 1, self.waiting()), (done[0]["text"]["others"], 0))
        self.assertEqual(json.loads(run.stdout.splitlines()[-1])["event"], "fetch_done")
        self.library.add("new", b"1 0 0 0\nhello")
        self.assertEqual((len(self.builds("--no-names")[0]), self.waiting()), (1, 1))  # whoever asks for that builds again

    def test_json_has_the_end_of_each_build(self):
        builds, run = self.builds("--json")
        done = [event for line in run.stdout.splitlines() if (event := json.loads(line))["event"] == "done"]
        self.assertEqual([event["text"]["others"] for event in done], list(range(len(builds) - 1, -1, -1)))
        self.assertEqual(([event["text"]["more"] for event in done][-2:], json.loads(run.stdout.splitlines()[-1])), ([True, False], done[-1]))

    def test_a_build_that_read_none_of_those_left_is_the_last(self):
        done = {"event": "done", "provider": None, "removed": 0, "text": {"read": 0, "waiting": 5, "others": 5, "more": False}}
        run = self.run_cli("index", CHITRA_INDEX_WORKER=self.fake_worker(json.dumps(done), 0))  # else it never ends
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIn("5 are waiting to be read", run.stdout)

    def test_a_gpu_that_failed_is_left_alone_for_the_rest_of_the_run(self):
        for args in ([], ["--fetch"]):
            with self.subTest(args):
                (self.library.data / "index.db").unlink(missing_ok=True)
                self.library.sql("UPDATE assets SET media_kinds = 128 WHERE asset_id = 'weak'")  # so the first build of a fetch reads, too
                (asked := self.root / "asked").unlink(missing_ok=True)
                run = self.run_cli("index", *args, OTHERS_SECONDS="0", ASKED=str(asked), GPU_FAILS="1")
                self.assertEqual((run.returncode, run.stderr, self.waiting()), (0, "", 0))
                self.assertIn("The GPU failed, using the CPU from here on", run.stdout)
                builds = ["--cpu" in line for line in asked.read_text().splitlines() if line.startswith("build")]
                self.assertEqual(builds, [False] + [True] * (len(builds) - 1))
                self.assertGreater(len(builds), 2)

    def test_the_summary_is_of_all_the_builds(self):
        self.library.sql("UPDATE assets SET capture_epoch_ms = 5")
        self.library.add("torn", b"1 0 0 0\ndamaged", capture_epoch_ms=3)  # neither the first that is read nor the last
        self.library.add("last", b"1 0 0 0\nhello", capture_epoch_ms=1)
        builds, run = self.builds()
        self.assertGreater(len(builds), 3)
        self.assertEqual(run.stdout.count("The text in 1 could not be read"), 1, run.stdout)
        self.assertIn(", 1 unreadable", self.run_cli("index", "status").stdout)

        def done(more: bool, text: dict, faces: dict, removed: int) -> dict:
            return {"event": "done", "provider": None, "removed": removed, "faces": {"read": 0, "found": 0, "failed": 0, "later": 0, "provider": None} | faces,
                    "text": {"read": 1, "failed": 0, "later": 0, "seconds": 2, "provider": "cpu", "waiting": 9, "others": 9, "more": more} | text}
        lines = [
            done(True, {}, {}, 0),
            done(True, {"failed": 2, "later": 2}, {"read": 2, "found": 5, "failed": 2, "later": 1, "seconds": 3, "provider": "cpu"}, 1),
            done(True, {"failed": 2, "later": 1}, {"failed": 1, "later": 1, "provider": "cpu"}, 2),
            done(False, {"provider": None, "read": 0, "waiting": 0, "others": 0}, {"read": 1, "found": 1, "provider": "cpu"}, 0)]
        run = self.run_cli("index", CHITRA_INDEX_WORKER=self.worker_saying(lines))
        self.assertEqual((run.returncode, run.stderr), (0, ""))
        self.assertEqual(run.stdout.splitlines()[3:],  # after the first build's three
                         ["Nothing new to index; removed 3", "Read the text in 2 photos in 6 s", "The text in 1 could not be read",
                          "Found 6 faces in 3 photos in 3 s", "1 could not be looked at for faces"])

        # A build that fails or is stopped doesn't take with it what those before it did.
        stopped = {"error": {"code": "cancelled", "message": "stopped"}}
        for error, code, said in (({"error": {"code": "internal", "message": "broken"}}, 1, "broken"), (stopped, 130, "")):
            with self.subTest(error=error):
                run = self.run_cli("index", CHITRA_INDEX_WORKER=self.worker_saying([*lines[:3], error]))
                self.assertEqual(run.returncode, code)
                self.assertIn(said, run.stderr)
                self.assertEqual(run.stdout.splitlines()[3:],
                                 ["Nothing new to index; removed 3", "Read the text in 2 photos in 4 s", "The text in 2 could not be read",
                                  "9 are waiting to be read", "Found 5 faces in 2 photos in 3 s", "2 could not be looked at for faces"])
        self.assertEqual(run.stdout.count("read next"), 1)  # by the first build, which they did follow

    def worker_saying(self, lines: list[dict]) -> str:
        """A worker whose first run prints the first of `lines`, and so on; it exits as the real one does."""
        script, at = self.root / "builds.py", self.root / "at"
        at.unlink(missing_ok=True)
        script.write_text("import json, pathlib, sys\n"
                          f"lines, at = {lines!r}, pathlib.Path({str(at)!r})\n"
                          "n = int(at.read_text()) if at.exists() else 0\n"
                          "at.write_text(str(n + 1))\n"
                          "print(json.dumps(lines[n]))\n"
                          "sys.exit({'cancelled': 130}.get(lines[n].get('error', {}).get('code'), 1 if 'error' in lines[n] else 0))\n")
        return command(sys.executable, script)

    def test_a_limited_fetch_reads_other_text_in_one_more_build(self):
        self.library.add("shot", b"1 0 0 0\nhello", media_kinds=1 << 7)
        self.builds("--no-names")
        for flag in ("--once", "--no-names"):
            self.assertEqual(len(self.builds("--fetch", "--limit", "2", flag)[0]), 1)
        left = self.waiting()
        builds, run = self.builds("--fetch", "--limit", "2")
        self.assertEqual(["--no-names" in build for build in builds], [True, False])
        self.assertTrue(all("--limit 2" in build for build in builds), builds)
        self.assertEqual(self.waiting(), left - 1)  # a slice: one
        self.assertIn(f"{left - 1} are waiting to be read", run.stdout)
        # Where the limit cut short what comes first, they wait for a later run.
        for name in ("new1", "new2", "new3"):  # videos: nothing in them but what they show
            self.library.add(name, b"1 0 0 0", media_kinds=1)
        self.assertEqual([len(self.builds("--fetch", "--limit", "2")[0]) for _ in range(2)], [1, 2])
        for name in ("shot2", "shot3"):
            self.library.add(name, b"1 0 0 0\nhello", media_kinds=1 << 7)
        self.builds("--no-names")
        for again in ("UPDATE ocr SET state = 'waiting' WHERE state = 'read'", "DELETE FROM face_photos"):
            with self.subTest(again), contextlib.closing(sqlite3.connect(self.library.data / "index.db")) as db:
                with db:
                    self.assertGreater(db.execute(again).rowcount, 2)
                self.assertEqual(len(self.builds("--fetch", "--limit", "2")[0]), 1)
                self.builds("--no-names")

    def test_what_is_left_after_the_fetch_is_not_said_to_come_after_it(self):
        left = {"read": 1, "failed": 0, "later": 0, "seconds": 1, "provider": "cpu", "waiting": 5, "others": 5, "more": False}
        done = {"event": "done", "provider": None, "removed": 0, "text": left}
        run = self.run_cli("index", "--fetch", CHITRA_INDEX_WORKER=self.worker_saying(
            [done, {"event": "done", "named": 0}, done]))  # the build, the names, the build after the downloads
        self.assertEqual((run.returncode, run.stderr), (0, ""))
        self.assertEqual([line for line in run.stdout.splitlines() if line.startswith("5 ")],
                         ["5 more are read after the downloads", "5 are waiting to be read"])

    def test_a_build_says_when_the_rest_of_the_text_is_read(self):
        rest = r"^\d+ (?:more )?are (?:waiting|read) .*$"
        self.assertEqual(re.findall(rest, self.builds("--limit", "100")[1].stdout, re.M), [f"{self.waiting()} are waiting to be read"])
        left = self.waiting()
        self.assertEqual(re.findall(rest, self.builds("--fetch", "--once")[1].stdout, re.M), [f"{left} are waiting to be read"])
        self.assertEqual(re.findall(rest, self.builds("--fetch")[1].stdout, re.M), [f"{left} more are read after the downloads"])
        (self.library.data / "index.db").unlink()
        run = self.builds()[1]
        self.assertEqual(re.findall(rest, run.stdout, re.M), [f"{left} more are read next; Ctrl+C keeps what is done"])
        self.assertLess(run.stdout.index("read next"), run.stdout.rindex("Reading the text in"))

    def test_fetch_is_offered_only_when_it_could_help(self):
        self.assertNotIn("--fetch", self.run_cli("index").stdout)
        self.library.add("shot", b"1 0 0 0\nhello", media_kinds=1 << 7)
        self.assertIn("1 could be read better from a larger image: `chitra index --fetch`", self.run_cli("index").stdout)
        run = self.run_cli("index", "--fetch")
        self.assertEqual((run.returncode, run.stderr), (0, ""))
        self.assertIn("Larger images can't be downloaded: CHITRA_OFFLINE is set", run.stdout)
        self.assertIn("1 with text still have only a thumbnail or preview", run.stdout)

    def test_no_names_leaves_the_faces_unnamed_also_without_a_fetch(self):
        self.assertEqual(self.run_cli("index", "--no-names", "--json",
                                      CHITRA_INDEX_WORKER=self.fake_worker('{"event": "done"}', 0)).returncode, 0)
        self.assertEqual((self.root / "argv").read_text().split("\n")[:2], ["build", "--json-progress"])
        self.assertIn("--no-names", (self.root / "argv").read_text().split("\n"))

    def test_gentle_reaches_the_build(self):
        self.assertEqual(self.run_cli("index", "--gentle", "--json",
                                      CHITRA_INDEX_WORKER=self.fake_worker('{"event": "done"}', 0)).returncode, 0)
        self.assertIn("--gentle", (self.root / "argv").read_text().split("\n"))

    def test_naming_after_a_fetch_that_crashes_ends_with_an_error(self):
        # The fetch is done (offline here), then the worker that names the faces dies without a word.
        script = self.root / "dies_naming.py"
        script.write_text("import runpy, sys\n"
                          "if sys.argv[1] == 'name':\n    sys.exit(3)\n"
                          f"sys.argv[0] = {str(Path(__file__).with_name('index_worker.py'))!r}\n"
                          "runpy.run_path(sys.argv[0], run_name='__main__')\n")
        run = self.run_cli("index", "--fetch", "--json", CHITRA_INDEX_WORKER=command(sys.executable, script))
        self.assertNotEqual(run.returncode, 0)
        lines = [json.loads(line) for line in run.stdout.splitlines()]
        self.assertEqual(lines[-2]["event"], "fetch_done")
        self.assertEqual(lines[-1], {"error": {"code": "internal", "message": "Naming the faces failed"}})

    def test_fetch_options_are_checked(self):
        for args in (["--fetch-limit", "5"], ["--fetch", "--fetch-limit", "0"], ["--fetch", "--fetch-limit", "5001"],
                     ["--fetch-thumbnails", "--fetch-limit", "100001"], ["--fetch-thumbnails", "--fetch", "--fetch-limit", "5001"],
                     ["status", "--fetch"], ["status", "--fetch-thumbnails"]):
            with self.subTest(args):
                self.assertEqual(self.run_cli("index", *args).returncode, 2)
        self.assertFalse((self.library.data / "index.db").exists())
        self.assertEqual(self.run_cli("index", "--fetch-thumbnails", "--fetch-limit", "100000").returncode, 0)

    def test_an_index_without_text_says_what_to_run(self):
        self.build()
        with contextlib.closing(sqlite3.connect(self.library.data / "index.db")) as db:
            db.execute("DROP TABLE ocr")
            db.execute("DELETE FROM meta WHERE key = 'ocr'")
            db.commit()
        self.assertEqual(self.ids("--text", "1 0 0 0"), VISIBLE)
        for args in (("search", "--ocr", "total"), ("info", "best", "--ocr")):
            run = self.run_cli(*args)
            self.assertEqual((run.returncode, run.stdout), (1, ""))
            self.assertIn("hasn't been read yet: run `chitra index` first", run.stderr)

    def test_like_leaves_out_the_photo_itself(self):
        self.build()
        self.assertEqual(self.ids("--like", "weak"), ["paris", "video", "best", "opposite"])
        for asset in ("hidden", "deleted", "unknown"):  # the first two are still in the index
            run = self.run_cli("search", "--like", asset)
            self.assertEqual((run.returncode, run.stdout), (1, ""))
            self.assertIn(f"no photo with id {asset}", run.stderr)
        self.library.add("new", b"1 1 1 1")
        run = self.run_cli("search", "--like", "new")
        self.assertEqual(run.returncode, 1)
        self.assertIn("run `chitra index` to add new photos", run.stderr)

    def test_a_filter_finds_its_best_match_wherever_that_ranks(self):
        # 50,001 photos rank above it: the worker's list used to end at 50,000, and the filter came after.
        self.build()
        better = [(f"p{i}", index_vector("9 0.5 0 0")) for i in range(50_001)]
        with contextlib.closing(sqlite3.connect(self.library.data / "index.db")) as db, db:
            db.executemany("INSERT INTO embeddings (source_id, asset_id, image_key, vector) VALUES ('icloud', ?, 0, ?)", better)
        with contextlib.closing(sqlite3.connect(self.library.catalog)) as db, db:
            db.executemany("INSERT INTO assets (source_id, asset_id, master_id) VALUES ('icloud', ?, '')", [(a,) for a, _ in better])
        for by in (("--text", "1 0 0 0"), ("--like", "best")):
            result = self.search(*by, "--favorite")
            self.assertEqual(([a["id"] for a in result["assets"]], result["total"]), (["paris"], 1))
            self.assertEqual(self.ids(*by, "--album", "Trip"), ["video", "weak"])
        result = self.search("--text", "1 0 0 0", "--limit", "2")
        self.assertEqual(([a["id"] for a in result["assets"]], result["total"]), (["p0", "p1"], 50_006))  # as good as each other
        self.assertNotIn("total_capped", result)

    def no_worker(self) -> str:
        """A worker that fails the test's search, and leaves argv behind, when anything starts it."""
        return self.fake_worker("", 70)

    def test_only_a_description_needs_the_worker(self):
        self.library.add_person("ana", "Ana", b"1 1 1 1\nface 1 0 0 0")
        self.library.add("ana", b"1 1 0 0\nTotal\nface 1 0 0 0", media_kinds=1 << 7, local_day=20200102)
        self.library.add("nobody", b"1 1 0 0\nface 0 1 0 0")
        self.add_receipts()
        worker = {"CHITRA_INDEX_WORKER": self.no_worker()}
        for args, found in ((("--like", "weak", "--person", "Ana"), ["ana"]), (("--person", "ana"), ["ana"]), (("--person", "Ana", "--ocr", "total"), ["ana"]),
                            (("--like", "weak"), ["new", "ana"]), (("--ocr", "total"), ["ana", "old"]),
                            (("--ocr", "total", "--from", "2024-01-01"), ["new"]), (("--ocr", "total", "--like", "best"), ["old", "ana"]),
                            (("--like", "weak", "--to", "2023-12-31", "--limit", "1"), ["ana"])):
            run = self.run_cli("search", "--json", *args, **worker)
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertEqual([a["id"] for a in json.loads(run.stdout)["assets"]][:2], found)
        # `info --ocr` reads OCR text and matched people directly from index.db without starting the worker.
        info_run = self.run_cli("info", "ana", "old", "--ocr", "--json", **worker)
        self.assertEqual(info_run.returncode, 0, info_run.stderr)
        ana_info, old_info = json.loads(info_run.stdout)["assets"]
        self.assertEqual((ana_info["ocr"], ana_info["ocr_state"]), ("Total", "read"))
        self.assertEqual([p["name"] for p in ana_info["people"]], ["Ana"])
        self.assertGreater(ana_info["people"][0]["score"], 0.99)
        self.assertEqual(old_info["people"], [])
        requests = [{"jsonrpc": "2.0", "id": 1, "method": "initialize",
                     "params": {"protocolVersion": "2025-11-25", "capabilities": {}, "clientInfo": {"name": "test", "version": "1"}}},
                    {"jsonrpc": "2.0", "method": "notifications/initialized"},
                    {"jsonrpc": "2.0", "id": 2, "method": "tools/call", "params": {"name": "search", "arguments": {"ocr": "total"}}},
                    {"jsonrpc": "2.0", "id": 3, "method": "tools/call", "params": {"name": "search", "arguments": {"person": ["Ana"]}}},
                    {"jsonrpc": "2.0", "id": 4, "method": "tools/call", "params": {"name": "people", "arguments": {"photos": True}}},
                    {"jsonrpc": "2.0", "id": 5, "method": "tools/call", "params": {"name": "info", "arguments": {"ids": ["ana"], "ocr": True}}}]
        run = subprocess.run([BINARY, "mcp"], input="".join(json.dumps(r) + "\n" for r in requests), env=self.env | worker,
                             capture_output=True, text=True, timeout=60)
        [_, words, person, people, info_mcp] = [answer["result"] for answer in map(json.loads, run.stdout.splitlines()) if "id" in answer]
        self.assertEqual([a["id"] for a in json.loads(words["content"][0]["text"])["assets"]], ["ana", "old", "new"])
        info_asset = json.loads(info_mcp["content"][0]["text"])["assets"][0]
        self.assertEqual((info_asset["ocr"], [p["name"] for p in info_asset["people"]]), ("Total", ["Ana"]))
        # info --ocr and people enrichment still work when embeddings belong to another model/revision/dim,
        # while an incompatible format_version is refused.
        index_db = self.library.data / "index.db"
        with contextlib.closing(sqlite3.connect(index_db)) as db, db:
            saved = dict(db.execute("SELECT key, value FROM meta WHERE key IN ('format_version', 'model', 'revision', 'dim')"))
            db.executemany("UPDATE meta SET value = ? WHERE key = ?", [("other", "model"), ("999", "revision"), ("12", "dim")])
        try:
            other = self.run_cli("info", "ana", "--ocr", "--json", **worker)
            self.assertEqual(other.returncode, 0, other.stderr)
            a = json.loads(other.stdout)["assets"][0]
            self.assertEqual((a["ocr"], [p["name"] for p in a["people"]]), ("Total", ["Ana"]))
            with contextlib.closing(sqlite3.connect(index_db)) as db, db:
                db.execute("UPDATE meta SET value = '99' WHERE key = 'format_version'")
            bad_fmt = self.run_cli("info", "ana", "--ocr", "--json", **worker)
            self.assertEqual(bad_fmt.returncode, 1)
            self.assertIn("another version", bad_fmt.stderr)
        finally:
            with contextlib.closing(sqlite3.connect(index_db)) as db, db:
                db.executemany("UPDATE meta SET value = ? WHERE key = ?", [(v, k) for k, v in saved.items()])
        self.assertEqual([a["id"] for a in json.loads(person["content"][0]["text"])["assets"]], ["ana"])
        self.assertEqual([p["photos"] for p in json.loads(people["content"][0]["text"])["people"]], [1])
        self.assertEqual(self.run_cli("people", "--photos", "--json", **worker).stderr, "")
        # Nor does a description, when someone can't be found anyway.
        run = self.run_cli("search", "--text", "x", "--person", "Nobody", **worker)
        self.assertEqual((run.returncode, run.stdout), (1, ""))
        self.assertIn("no person named Nobody", run.stderr)
        self.assertFalse((self.root / "argv").exists())
        self.assertEqual(self.run_cli("search", "--text", "x", **worker).returncode, 1)
        self.assertTrue((self.root / "argv").exists())

    def test_an_index_that_cannot_answer_says_why_without_the_worker(self):
        worker = {"CHITRA_INDEX_WORKER": self.no_worker()}
        index = self.library.data / "index.db"

        def message(*args: str) -> str:
            run = self.run_cli("search", *args, **worker)
            self.assertEqual((run.returncode, run.stdout), (1, ""))
            return run.stderr

        ways = (("--text", "x"), ("--like", "best"), ("--ocr", "x"), ("--person", "x"))
        for args in ways[1:3]:
            self.assertIn("run `chitra index` ", message(*args))  # nothing indexed, and no text read
        self.build()
        for key, value in (("format_version", "0"), ("model", "other"), ("revision", "2"), ("dim", "5"), ("dtype", "int8")):
            with contextlib.closing(sqlite3.connect(index)) as db, db:
                [before] = db.execute("SELECT value FROM meta WHERE key = ?", (key,)).fetchone()
                db.execute("UPDATE meta SET value = ? WHERE key = ?", (value, key))
            for args in ways:
                self.assertIn("from another version of Chitra: run `chitra index` to rebuild it", message(*args))
            with contextlib.closing(sqlite3.connect(index)) as db, db:
                db.execute("UPDATE meta SET value = ? WHERE key = ?", (before, key))
        for contents in (b"", b"not a database, but long enough to be read as the header of one: " * 40):
            for suffix in ("-wal", "-shm"):
                Path(f"{index}{suffix}").unlink(missing_ok=True)
            index.write_bytes(contents)
            for args in ways:
                self.assertIn("to rebuild it", message(*args))
        index.unlink()
        for args in ways:
            self.assertIn("there is no image index yet: run `chitra index` first", message(*args))
        self.assertFalse((self.root / "argv").exists())

    def test_a_description_from_another_model_is_refused(self):
        self.build()
        for model, revision, vector, message in (("other", "1", "AAAAAAAAAAA=", "to rebuild it"), ("fake", "2", "AAAAAAAAAAA=", "to rebuild it"),
                                                 ("fake", "1", "AAA=", "wrong size"), ("fake", "1", "", "wrong size")):
            answer = json.dumps({"model": model, "revision": revision, "vector": vector})
            run = self.run_cli("search", "--text", "x", CHITRA_INDEX_WORKER=self.fake_worker(answer, 0))
            self.assertEqual((run.returncode, run.stdout), (1, ""))
            self.assertIn(message, run.stderr)

    def test_index_says_waiting_as_status_does(self):
        done = {"event": "done", "indexed": 0, "removed": 0, "seconds": 1, "text": {"provider": None, "waiting": 3}}
        run = self.run_cli("index", CHITRA_INDEX_WORKER=self.fake_worker(json.dumps(done), 0))
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIn("3 are waiting to be read", run.stdout)

    def test_text_reaches_the_worker_whole(self):
        for text in ("--json", "-1", "a \"dog\" & $HOME; été"):
            answer = {"model": "fake", "revision": "1", "vector": "ADwAAAAAAAA="}
            run = self.run_cli("search", f"--text={text}", CHITRA_INDEX_WORKER=self.fake_worker(json.dumps(answer), 0))
            self.assertEqual((run.returncode, run.stdout), (0, "0 of 0\n"), run.stderr)
            self.assertEqual((self.root / "argv").read_text().split("\n"),
                             ["embed", f"--text={text}", "--json", "--data-dir",
                              str(self.library.data), "--cache-dir", str(self.library.cache)])

    def test_worker_errors(self):
        for command in (("search", "--text", "1 0 0 0"), ("search", "--like", "best")):
            run = self.run_cli(*command)
            self.assertEqual((run.returncode, run.stdout), (1, ""))
            self.assertIn("run `chitra index` first", run.stderr)
        # Without an index the worker isn't started at all: uv could fetch its runtime for nothing.
        worker = self.fake_worker("[]", 0)
        (self.library.data / "index.db").unlink()
        run = self.run_cli("search", "--text", "x", CHITRA_INDEX_WORKER=worker)
        self.assertEqual((run.returncode, run.stdout), (1, ""))
        self.assertIn("run `chitra index` first", run.stderr)
        self.assertFalse((self.root / "argv").exists())
        errors = {"model_missing": (10, "run `chitra index` first"), "index_missing": (11, "run `chitra index` first"),
                  "index_mismatch": (12, "to rebuild it"), "download_failed": (13, "said so"), "locked": (14, "said so"),
                  "catalog_unavailable": (15, "said so"), "faces_missing": (18, "run `chitra index` first"),
                  "internal": (70, "said so"), "cancelled": (130, "said so")}
        for code, (exit_code, message) in errors.items():
            with self.subTest(code=code):
                output = json.dumps({"error": {"code": code, "message": "said so"}})
                worker = self.fake_worker(output, exit_code)
                run = self.run_cli("search", "--text", "x", "--json", CHITRA_INDEX_WORKER=worker)
                self.assertEqual((run.returncode, run.stdout), (1, ""))
                self.assertIn(message, run.stderr)
                run = self.run_cli("index", CHITRA_INDEX_WORKER=worker)
                self.assertEqual((run.returncode, run.stdout), (exit_code, ""))
                self.assertIn(message, run.stderr)
                run = self.run_cli("index", "--json", CHITRA_INDEX_WORKER=worker)
                self.assertEqual((run.returncode, run.stdout), (exit_code, output + "\n"))
        # uv, when it can't start the worker: its own message and no JSON.
        worker = self.fake_worker("", 2)
        for command in (("search", "--text", "x"), ("index",), ("index", "--json"), ("index", "status")):
            run = self.run_cli(*command, CHITRA_INDEX_WORKER=worker)
            self.assertEqual((run.returncode, run.stdout), (1, ""))
            self.assertIn("worker failed (exit code 2)", run.stderr)

    def test_uv_runs_the_script_or_is_reported_missing(self):
        env = {"CHITRA_INDEX_WORKER": "", "PATH": str(self.root / "bin")}
        self.fake_worker("", 0)  # a search looks for an index before it looks for uv
        for command in (("index",), ("index", "status"), ("search", "--text", "x")):
            run = self.run_cli(*command, **env)
            self.assertEqual((run.returncode, run.stdout), (1, ""))
            self.assertIn("needs uv", run.stderr)
        uv = self.root / "bin/uv"
        uv.parent.mkdir()
        uv.write_text(f"#!/bin/sh\nprintf '%s\\n' \"$@\" > '{self.root}/argv'\n")
        uv.chmod(0o755)
        self.assertEqual(self.run_cli("index", "--cpu", "--limit", "7", **env).returncode, 0)
        self.assertEqual((self.root / "argv").read_text().split()[:7],
                         ["run", "--script", str(WORKER), "build", "--json-progress", "--cpu", "--limit"])
        # A search never lets uv fetch anything: a runtime gone from its cache is an error.
        self.run_cli("search", "--text", "x", **env)
        self.assertEqual((self.root / "argv").read_text().split()[:5], ["run", "--offline", "--script", str(WORKER), "embed"])

    def test_index_status_needs_no_network(self):
        # uv as it is without a network: it starts the worker only when told to stay offline.
        uv = self.root / "bin/uv"
        uv.parent.mkdir()
        uv.write_text('#!/bin/sh\n[ "$2" = --offline ] || { echo "Failed to fetch" >&2; exit 2; }\n'
                      "echo '{\"index\": \"missing\"}'\n")
        uv.chmod(0o755)
        env = {"CHITRA_INDEX_WORKER": "", "PATH": str(uv.parent)}
        run = self.run_cli("index", "status", "--json", **env)
        self.assertEqual((run.returncode, run.stdout), (0, '{"index": "missing"}\n'), run.stderr)
        # Without the runtime in uv's cache, it says what installs it.
        uv.write_text("#!/bin/sh\nexit 2\n")
        run = self.run_cli("index", "status", **env)
        self.assertEqual((run.returncode, run.stdout), (1, ""))
        self.assertIn("`chitra index` installs", run.stderr)

    def test_mistakes(self):
        for args in (["index", "stray"], ["index", "status", "--cpu"], ["index", "--limit", "0"], ["index", "build", "x"],
                     ["search", "--text", " "], ["search", "--like", ""], ["search", "--text", "a", "--like", "best"],
                     ["search", "--person", " "], ["search", "--person", "", "--person", "Ana"], ["stats", "--by", "kind", "--person", ""], ["stats", "--by", "person", "--min-score", "0.5"], ["people", "--person", "Ana"],
                     ["search", "--min-score", "0.1"], ["search", "--ocr", "x", "--min-score", "0.1"], ["search", "--ocr", '"- *'],
                     ["search", "--ocr", ""], ["stats", "--by", "kind", "--ocr", "a"], ["search", "--text", "a", "--min-score", "nan"],
                     ["stats", "--by", "kind", "--text", "a"], ["search", "--check"], ["search", "--like", "best", "--check"],
                     ["search", "--ocr", "x", "--check"], ["stats", "--by", "kind", "--check"]):
            with self.subTest(args=args):
                run = self.run_cli(*args)
                self.assertEqual((run.returncode, run.stdout), (2, ""))
                self.assertTrue(run.stderr)
        self.build()
        run = self.run_cli("search", "--text", "1 0 0 0", "--album", "Family")
        self.assertEqual(run.returncode, 1)
        self.assertIn("Shared Albums can't be searched by content", run.stderr)

    def test_the_catalog_is_never_written(self):
        self.build()
        before = self.library.catalog.read_bytes()
        self.search("--text", "1 0 0 0", "--favorite")
        self.search("--like", "best")
        self.assertEqual(self.run_cli("index").returncode, 0)
        self.assertEqual(self.library.catalog.read_bytes(), before)


if __name__ == "__main__":
    unittest.main()
