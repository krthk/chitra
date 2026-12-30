"""`chitra --demo` as a user runs it (#178): the real binary, offscreen, with its real data,
cache and temporary folders pointed at disposable ones the test can inspect."""
import json
import os
from pathlib import Path
import shutil
import signal
import struct
import subprocess
import tempfile
import time
import unittest
import zlib

BINARY = os.environ.get("CHITRA_BINARY", "")
# ctest runs this under dbus-run-session: a bus of its own, where any Chitra name is ours.
PRIVATE_BUS = os.environ.get("CHITRA_TEST_PRIVATE_BUS") == "1" and bool(os.environ.get("DBUS_SESSION_BUS_ADDRESS"))

# Stands in for chitra-sync: it only records that something started it.
SIDECAR = """#!/bin/sh
touch "$(dirname "$0")/sidecar-started"
exit 1
"""


def tree(root: Path) -> dict[str, bytes]:
    return {str(p.relative_to(root)): (p.read_bytes() if p.is_file() else b"")
            for p in sorted(root.rglob("*"))}


def png_colors(path: Path) -> int:
    """Distinct RGB colours in an 8-bit RGB/RGBA PNG (what QImage::save writes), stdlib only."""
    data = path.read_bytes()
    pos, chunks, header = 8, [], None
    while pos < len(data):
        length, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + length]
        if kind == b"IHDR":
            header = struct.unpack(">IIBBBBB", body)
        elif kind == b"IDAT":
            chunks.append(body)
        pos += 12 + length
    width, height, depth, color_type = header[:4]
    assert depth == 8 and color_type in (2, 6), header
    channels = 3 if color_type == 2 else 4
    raw = zlib.decompress(b"".join(chunks))
    stride = width * channels
    prev = bytearray(stride)
    colors = set()
    for y in range(height):
        row_start = y * (stride + 1)
        kind, row = raw[row_start], bytearray(raw[row_start + 1:row_start + 1 + stride])
        for i in range(stride):
            left = row[i - channels] if i >= channels else 0
            up = prev[i]
            corner = prev[i - channels] if i >= channels else 0
            if kind == 1:
                row[i] = (row[i] + left) & 0xFF
            elif kind == 2:
                row[i] = (row[i] + up) & 0xFF
            elif kind == 3:
                row[i] = (row[i] + (left + up) // 2) & 0xFF
            elif kind == 4:
                p = left + up - corner
                pa, pb, pc = abs(p - left), abs(p - up), abs(p - corner)
                row[i] = (row[i] + (left if pa <= pb and pa <= pc else up if pb <= pc else corner)) & 0xFF
        for x in range(0, stride, channels * 4):  # every 4th pixel is plenty
            colors.add(bytes(row[x:x + 3]))
        prev = row
    return len(colors)


def chitra_owner():
    """The process holding a Chitra instance name on this (private, ctest) session bus, or
    None. Found by prefix, so it doesn't depend on how SingleInstance spells the name."""
    def call(method, *args):
        return subprocess.run(["dbus-send", "--session", "--print-reply", "--dest=org.freedesktop.DBus",
                               "/org/freedesktop/DBus", f"org.freedesktop.DBus.{method}", *args],
                              capture_output=True, text=True, timeout=10).stdout
    names = [w.strip('"') for w in call("ListNames").split() if w.startswith('"org.chitra.Chitra')]
    if not names:
        return None
    words = call("GetConnectionUnixProcessID", f"string:{names[0]}").split()
    return int(words[-1]) if "uint32" in words else None


def wait_for(condition, what: str, proc=None, guard: float = 60):
    """Polls until `condition()`; the guard only catches a hang, it times nothing."""
    deadline = time.monotonic() + guard
    while time.monotonic() < deadline:
        if condition():
            return
        if proc is not None and proc.poll() is not None:
            raise AssertionError(f"{what}: the process exited first ({proc.returncode})")
        time.sleep(0.05)
    raise AssertionError(f"{what}: not within {guard} s")


@unittest.skipUnless(BINARY and Path(BINARY).is_file(), "CHITRA_BINARY not set (run through ctest)")
class DemoModeTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="chitra-demo-test-")
        self.root = Path(self.temp.name)
        for name in ("home", "data", "cache", "config", "tmp"):
            (self.root / name).mkdir()
        # Sentinels: anything the app adds, changes or removes here shows in tree().
        (self.root / "data/keep.txt").write_text("real data\n")
        (self.root / "cache/keep.txt").write_text("real cache\n")
        (self.root / "config/keep.txt").write_text("real config\n")
        sidecar = self.root / "sidecar.sh"
        sidecar.write_text(SIDECAR)
        sidecar.chmod(0o755)

    def tearDown(self):
        self.temp.cleanup()

    def env(self, shot: Path, delay_ms: int) -> dict[str, str]:
        keep = {k: v for k, v in os.environ.items()
                if k in ("PATH", "LANG", "LC_ALL", "DBUS_SESSION_BUS_ADDRESS")
                or k.startswith("ASAN_") or k.startswith("UBSAN_")}
        return {**keep,
                "HOME": str(self.root / "home"),
                "XDG_DATA_HOME": str(self.root / "data"),
                "XDG_CACHE_HOME": str(self.root / "cache"),
                "XDG_CONFIG_HOME": str(self.root / "config"),
                "TMPDIR": str(self.root / "tmp"),
                "CHITRA_SYNC_BIN": str(self.root / "sidecar.sh"),
                "CHITRA_SEARCH_INDEX": "manual",  # or a run could go on after the app, while the folder is deleted
                "QT_QPA_PLATFORM": "offscreen",
                "QT_QUICK_BACKEND": "software",
                "OMARCHY_LOOK_SCREENSHOT": str(shot),
                "OMARCHY_LOOK_SIZE": "1120x740",
                "OMARCHY_LOOK_DELAY_MS": str(delay_ms)}

    def test_demo_keeps_out_of_real_folders_and_cleans_up(self):
        data_before, cache_before = tree(self.root / "data"), tree(self.root / "cache")
        shot = self.root / "demo.png"
        proc = subprocess.Popen([BINARY, "--demo"], env=self.env(shot, 2500),
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        # While it runs, the demo lives in one temporary folder holding the sample catalog.
        catalog = None
        deadline = time.monotonic() + 60
        while catalog is None and proc.poll() is None and time.monotonic() < deadline:
            found = list((self.root / "tmp").glob("chitra-demo-*/data/chitra/catalog.db"))
            catalog = found[0] if found else None
            time.sleep(0.05)
        output = proc.communicate(timeout=60)[0]
        self.assertEqual(proc.returncode, 0, output)
        self.assertIsNotNone(catalog, "the demo never made its temporary folder")

        self.assertEqual(list((self.root / "tmp").iterdir()), [], "the demo left its temporary folder behind")
        self.assertEqual(tree(self.root / "data"), data_before)
        self.assertEqual(tree(self.root / "cache"), cache_before)
        self.assertFalse((self.root / "sidecar-started").exists(), "the demo started chitra-sync")
        # It drew the sample photos, not an empty start screen.
        self.assertGreater(png_colors(shot), 3000)

    def test_normal_launch_uses_the_same_folders(self):
        """Control: without --demo, the same environment does reach the real folders and the
        sidecar, so the test above would see a demo that did."""
        shot = self.root / "normal.png"
        result = subprocess.run([BINARY], env=self.env(shot, 500), capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((self.root / "data/chitra/catalog.db").exists())
        self.assertTrue((self.root / "sidecar-started").exists())
        self.assertLess(png_colors(shot), 3000)

    def isolated_binary_without_demo(self) -> Path:
        """A copy of the real binary with no sibling demo/ or ../share/chitra/demo."""
        dest = self.root / "isolated/bin/chitra"
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(BINARY, dest)
        return dest

    def test_demo_with_missing_sample_library_exits_nonzero_and_leaves_real_folders_alone(self):
        """`chitra --demo` must fail instead of falling back to the user's real library."""
        data_before = tree(self.root / "data")
        cache_before = tree(self.root / "cache")
        config_before = tree(self.root / "config")
        shot = self.root / "missing.png"
        env = self.env(shot, 500)
        empty_sys = self.root / "sysdata"
        empty_sys.mkdir()
        env["XDG_DATA_DIRS"] = str(empty_sys)
        result = subprocess.run([str(self.isolated_binary_without_demo()), "--demo"],
                                env=env, capture_output=True, text=True, timeout=60)
        self.assertNotEqual(result.returncode, 0, result.stderr)
        self.assertIn("not installed", result.stderr)
        self.assertFalse(shot.exists(), "failed --demo opened a window")
        self.assertEqual(tree(self.root / "data"), data_before)
        self.assertEqual(tree(self.root / "cache"), cache_before)
        self.assertEqual(tree(self.root / "config"), config_before)
        self.assertFalse((self.root / "sidecar-started").exists(), "failed --demo started chitra-sync")
        self.assertEqual(list((self.root / "tmp").iterdir()), [])

    def test_demo_that_cannot_start_exits_nonzero_and_leaves_real_folders_alone(self):
        """A demo that can't create its temporary folder must exit non-zero and never touch
        the real catalog, cache, config or sidecar."""
        data_before = tree(self.root / "data")
        cache_before = tree(self.root / "cache")
        config_before = tree(self.root / "config")
        shot = self.root / "fallback.png"
        env = self.env(shot, 500)
        # A file, not a folder: nothing can be made in it, even as root (CI containers).
        not_a_folder = self.root / "not-a-folder"
        not_a_folder.write_text("")
        env["TMPDIR"] = str(not_a_folder)
        result = subprocess.run([BINARY, "--demo"], env=env, capture_output=True, text=True, timeout=60)
        self.assertNotEqual(result.returncode, 0, result.stderr)
        self.assertIn("temporary folder", result.stderr)
        self.assertFalse(shot.exists(), "failed --demo opened a window")
        self.assertEqual(tree(self.root / "data"), data_before)
        self.assertEqual(tree(self.root / "cache"), cache_before)
        self.assertEqual(tree(self.root / "config"), config_before)
        self.assertFalse((self.root / "sidecar-started").exists(), "failed --demo started chitra-sync")

    def stop(self, proc):
        if proc.poll() is None:
            proc.terminate()
        proc.communicate(timeout=60)

    @unittest.skipUnless(PRIVATE_BUS and shutil.which("dbus-monitor"), "needs ctest's private session bus")
    def test_demo_does_not_forward_to_a_running_chitra(self):
        """Single instance (#251) is for the real library: `--demo` beside a running Chitra
        opens its own demo window and leaves the running one alone."""
        normal = subprocess.Popen([BINARY], env=self.env(self.root / "normal.png", 60000),
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        monitor = None
        try:
            wait_for(lambda: chitra_owner() == normal.pid, "normal Chitra owns the name", normal)
            log = self.root / "monitor.log"
            with log.open("w") as out:
                monitor = subprocess.Popen(["dbus-monitor", "--session",
                                            "type='method_call',interface='org.freedesktop.Application'"],
                                           stdout=out, stderr=subprocess.STDOUT)
            wait_for(lambda: log.stat().st_size > 0, "dbus-monitor is listening", monitor)
            shot = self.root / "demo.png"
            result = subprocess.run([BINARY, "--demo"], env=self.env(shot, 1000),
                                    capture_output=True, text=True, timeout=120)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertTrue(shot.exists(), "the demo forwarded instead of opening its own window")
            self.assertGreater(png_colors(shot), 3000)
            self.assertEqual(chitra_owner(), normal.pid)
        finally:
            if monitor is not None:
                monitor.terminate()
                monitor.wait(timeout=30)
            self.stop(normal)
        self.assertNotIn("member=Activate", log.read_text())

    @unittest.skipUnless(PRIVATE_BUS and shutil.which("dbus-monitor"), "needs ctest's private session bus")
    def test_failed_demo_does_not_activate_running_chitra(self):
        """A demo that cannot start must exit non-zero and never raise or forward to a
        running Chitra window on the user's real library."""
        normal = subprocess.Popen([BINARY], env=self.env(self.root / "normal.png", 60000),
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        monitor = None
        try:
            wait_for(lambda: chitra_owner() == normal.pid, "normal Chitra owns the name", normal)
            log = self.root / "failed-monitor.log"
            with log.open("w") as out:
                monitor = subprocess.Popen(["dbus-monitor", "--session",
                                            "type='method_call',interface='org.freedesktop.Application'"],
                                           stdout=out, stderr=subprocess.STDOUT)
            wait_for(lambda: log.stat().st_size > 0, "dbus-monitor is listening", monitor)

            empty_sys = self.root / "sysdata"
            empty_sys.mkdir()
            not_a_folder = self.root / "not-a-folder"
            not_a_folder.write_text("")

            cases = [
                ("missing", str(self.isolated_binary_without_demo()),
                 {"XDG_DATA_DIRS": str(empty_sys)}, "not installed"),
                ("tmpdir", BINARY, {"TMPDIR": str(not_a_folder)}, "temporary folder"),
            ]
            for label, exe, extra_env, expected_err in cases:
                with self.subTest(case=label):
                    shot = self.root / f"failed-{label}.png"
                    env = {**self.env(shot, 500), **extra_env}
                    result = subprocess.run([exe, "--demo"], env=env,
                                            capture_output=True, text=True, timeout=120)
                    self.assertNotEqual(result.returncode, 0, result.stderr)
                    self.assertIn(expected_err, result.stderr)
                    self.assertFalse(shot.exists(), "the failed demo opened a window")
                    self.assertEqual(chitra_owner(), normal.pid)
        finally:
            if monitor is not None:
                monitor.terminate()
                monitor.wait(timeout=30)
            self.stop(normal)
        bus_log = log.read_text()
        self.assertNotIn("member=Activate", bus_log)
        self.assertNotIn("member=Open", bus_log)

    @unittest.skipUnless(PRIVATE_BUS, "needs ctest's private session bus")
    def test_normal_launch_beside_a_demo_becomes_the_instance(self):
        """A running demo holds no name, so launching Chitra opens the real library
        rather than raising the demo window."""
        demo = subprocess.Popen([BINARY, "--demo"], env=self.env(self.root / "demo.png", 60000),
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        try:
            wait_for(lambda: list((self.root / "tmp").glob("chitra-demo-*/data/chitra/catalog.db")),
                     "the demo is up", demo)
            self.assertIsNone(chitra_owner())
            shot = self.root / "normal.png"
            normal = subprocess.Popen([BINARY], env=self.env(shot, 1500),
                                      stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            wait_for(lambda: chitra_owner() == normal.pid or normal.poll() is not None, "a launch outcome")
            self.assertEqual(chitra_owner(), normal.pid, "the launch forwarded to the demo")
            normal.communicate(timeout=120)
            self.assertEqual(normal.returncode, 0)
            self.assertTrue(shot.exists())
            self.assertTrue((self.root / "data/chitra/catalog.db").exists())
        finally:
            self.stop(demo)

    def test_an_unknown_word_is_reported_without_a_display(self):
        """A mistyped command or file name (#674) opened the window, or aborted where there is no display."""
        env = self.env(self.root / "none.png", 0)
        for name in ("QT_QPA_PLATFORM", "OMARCHY_LOOK_SCREENSHOT"):  # and no DISPLAY or WAYLAND_DISPLAY
            del env[name]
        for word in ("indx", "missing.jpg"):
            with self.subTest(word=word):
                result = subprocess.run([BINARY, word], env=env, capture_output=True, text=True, timeout=30)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(f"'{word}' is not a command", result.stderr)
                self.assertIn("Usage:", result.stderr)
                self.assertEqual(result.stdout, "")  # which a script reads as the answer

    def test_a_signal_quits_as_closing_the_window_does(self):
        """An update, a logout and Ctrl+C (#774): the demo takes its folder with it, and the recording of
        normal Chitra ends as after any quit, not as after a crash."""
        for sent in (signal.SIGTERM, signal.SIGINT):
            with self.subTest(sent=sent.name, run="demo"):
                demo = subprocess.Popen([BINARY, "--demo"], env=self.env(self.root / "demo.png", 600000),
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
                self.addCleanup(self.stop, demo)
                wait_for(lambda: list((self.root / "tmp").glob("chitra-demo-*/data/chitra/catalog.db")),
                         "the demo is up", demo)
                demo.send_signal(sent)
                output = demo.communicate(timeout=60)[0]
                self.assertEqual(demo.returncode, 0, output)
                self.assertEqual(list((self.root / "tmp").iterdir()), [], "the demo left its temporary folder behind")
            with self.subTest(sent=sent.name, run="recorded"):
                records = self.root / f"recording-{sent.name}"
                app = subprocess.Popen([BINARY], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                       env={**self.env(self.root / "normal.png", 600000), "CHITRA_RECORD": "1",
                                            "CHITRA_RECORD_DIR": str(records)})
                self.addCleanup(self.stop, app)
                wait_for(lambda: list(records.glob("*.jsonl")), "the recording has begun", app)
                app.send_signal(sent)
                output = app.communicate(timeout=60)[0]
                self.assertEqual(app.returncode, 0, output)
                events = [json.loads(line) for file in records.glob("*.jsonl") for line in file.read_text().splitlines()]
                self.assertEqual([e["ev"] for e in events if e["ev"] == "quit"], ["quit"])

    def test_help_lists_demo(self):
        result = subprocess.run([BINARY, "--help"], capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 0)
        self.assertIn("--demo", result.stdout)

    def test_config_print_defaults_prints_and_exits_without_starting(self):
        before = {n: tree(self.root / n) for n in ("data", "cache", "config", "home")}
        result = subprocess.run([BINARY, "config", "--print-defaults"], env=self.env(self.root / "none.png", 0),
                                capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("[icloud]", result.stdout)
        self.assertIn("CHITRA_ICLOUD_WRITES", result.stdout)
        self.assertFalse((self.root / "none.png").exists(), "no window was opened")
        self.assertEqual(before, {n: tree(self.root / n) for n in before}, "nothing was created")
        bad = subprocess.run([BINARY, "config"], env=self.env(self.root / "none.png", 0),
                             capture_output=True, text=True, timeout=30)
        self.assertEqual(bad.returncode, 2)
        self.assertIn("--print-defaults", bad.stderr)

    def test_help_lists_config_print_defaults(self):
        result = subprocess.run([BINARY, "--help"], capture_output=True, text=True, timeout=30)
        self.assertIn("config --print-defaults", result.stdout)


if __name__ == "__main__":
    unittest.main()
