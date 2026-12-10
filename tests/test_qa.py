"""Check the gate itself cannot turn failures, blank renders, or stale evidence into PASS."""
import importlib.util
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

SCRIPTS_DIR = Path(__file__).resolve().parents[1] / "scripts"


def _load(name: str, filename: str):
    spec = importlib.util.spec_from_file_location(name, SCRIPTS_DIR / filename)
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


qa = _load("chitra_qa", "qa.py")
qa_smoke = _load("chitra_qa_smoke", "qa_smoke.py")
qa_migrations = _load("chitra_qa_migrations", "qa_migrations.py")


class QaGateTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def step(self, code, timeout=5):
        return qa.execute_step("example", [sys.executable, "-c", code], self.root,
                               os.environ.copy(), self.root, timeout)

    def test_migration_check_rejects_a_catalog_that_was_not_upgraded(self):
        db = self.root / "data/chitra/catalog.db"
        qa_migrations.seed_v01(db)
        self.assertEqual(qa_migrations.query(db, "PRAGMA user_version"), [(0,)])
        with self.assertRaises(SystemExit) as ctx:
            qa_migrations.check_upgraded(db, expected_backups=1)
        self.assertIn("user_version 0", str(ctx.exception))

    def test_nonzero_command_is_failure_and_preserves_output(self):
        result = self.step("print('diagnostic evidence'); raise SystemExit(7)")
        self.assertEqual(result["status"], "FAIL")
        self.assertEqual(result["exit_code"], 7)
        self.assertIn("diagnostic evidence", (self.root / result["log"]).read_text())

    def test_timeout_is_failure(self):
        result = self.step("import time; time.sleep(10)", timeout=0.05)
        self.assertEqual(result["status"], "FAIL")
        self.assertIn("timeout", result["reason"])

    def test_missing_executable_is_failure(self):
        result = qa.execute_step("missing", [str(self.root / "missing")], self.root,
                                 os.environ.copy(), self.root, 5)
        self.assertEqual(result["status"], "FAIL")

    def test_success_is_recorded(self):
        self.assertEqual(self.step("print('ok')")["status"], "PASS")

    def test_report_cannot_claim_release_ready_or_hide_not_run(self):
        report = {"profile": "release", "commit": "abc", "dirty": True,
                  "steps": [{"name": "tests", "status": "FAIL", "log": "tests.log"},
                            {"name": "install", "status": "NOT_RUN", "log": ""}]}
        qa.write_report(self.root, report)
        text = (self.root / "scorecard.md").read_text()
        self.assertIn("FAIL", text)
        self.assertIn("NOT_RUN", text)
        self.assertIn("desktop", text.lower())
        self.assertFalse(report["passed"])
        checklist = (self.root / "release-checklist.md").read_text()
        self.assertIn("NOT_RUN", checklist)
        self.assertIn("./bin/qa desktop", checklist)

    def test_bench_scorecard_states_its_scope_and_gaps(self):
        report = {"profile": "bench", "commit": "abc", "dirty": False,
                  "steps": [{"name": "bench", "status": "FAIL", "log": "bench.log"}]}
        qa.write_report(self.root, report)
        text = (self.root / "scorecard.md").read_text()
        self.assertIn("FAIL", text)
        self.assertIn("offscreen", text)
        self.assertIn("baseline.json", text)
        self.assertIn("NOT_RUN", text)
        self.assertFalse(report["passed"])

    def test_build_dirs_are_isolated_and_build_type_is_specified_once(self):
        for profile in qa.PROFILES:
            build = qa.build_dir_for_profile(self.root, profile)
            self.assertNotEqual(build, self.root / "build")
            self.assertEqual(build, self.root / f"build/qa-{profile}")
            cmd = qa.cmake_configure_command(self.root, build, profile)
            build_type_flags = [arg for arg in cmd if isinstance(arg, str) and arg.startswith("-DCMAKE_BUILD_TYPE=")]
            self.assertEqual(len(build_type_flags), 1, f"Duplicate CMAKE_BUILD_TYPE for {profile}: {cmd}")
            expected = "-DCMAKE_BUILD_TYPE=Debug" if profile == "sanitizer" else "-DCMAKE_BUILD_TYPE=Release"
            self.assertEqual(build_type_flags[0], expected)

    def test_ctest_runs_serially_without_spare_cores(self):
        self.assertEqual(qa.ctest_parallelism(1), 1)
        self.assertEqual(qa.ctest_parallelism(2), 1)  # GitHub's private-repo runners
        self.assertEqual(qa.ctest_parallelism(8), 2)
        self.assertEqual(qa.ctest_parallelism(24), 6)
        self.assertEqual(qa.ctest_parallelism(128), 8)

    def test_source_manifest_detects_edits_to_untracked_files(self):
        subprocess.run(["git", "init", "-q", str(self.root)], check=True)
        source = self.root / "new_source.cpp"
        source.write_text("before")
        before = qa.source_manifest(self.root)
        source.write_text("after")
        self.assertNotEqual(before, qa.source_manifest(self.root))

    def test_linter_tool_failure_cannot_be_hidden_by_allowed_warning(self):
        tool = self.root / "qmllint"
        tool.write_text("#!" + sys.executable + "\nprint('Warning: Member \"layoutDirection\" not found on type \"QQmlApplication\"')\nraise SystemExit(42)\n")
        tool.chmod(0o755)
        result = subprocess.run([sys.executable, str(SCRIPTS_DIR / "qa_lint.py"), str(tool)],
                                capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)

    def test_smoke_pixel_inspector_rejects_blank_png_and_detects_red_fixture(self):
        blank = self.root / "blank.png"
        qa_smoke.write_solid_png(blank, 120, 80, (0x10, 0x10, 0x10))
        w, h, red, colors = qa_smoke.inspect_png_pixels(blank.read_bytes())
        self.assertEqual((w, h), (120, 80))
        self.assertEqual(red, 0)
        self.assertEqual(colors, 1)

        # Two-tone PNG containing a red tile region and background pixels.
        rows = []
        for y in range(80):
            if 10 <= y < 50:
                px = bytes((0xD0, 0x20, 0x40)) * 40 + bytes((0x20, 0x20, 0x28)) * 40 + bytes((0xEE, 0xEE, 0xEE)) * 40
            else:
                px = bytes((0x20, 0x20, 0x28)) * 120
            rows.append(b"\x00" + px)
        ihdr = struct.pack(">IIBBBBB", 120, 80, 8, 2, 0, 0, 0)
        composed = (b"\x89PNG\r\n\x1a\n"
                    + qa_smoke._png_chunk(b"IHDR", ihdr)
                    + qa_smoke._png_chunk(b"IDAT", zlib.compress(b"".join(rows)))
                    + qa_smoke._png_chunk(b"IEND", b""))
        w, h, red, colors = qa_smoke.inspect_png_pixels(composed)
        self.assertEqual((w, h), (120, 80))
        self.assertGreaterEqual(red, 200)
        self.assertGreaterEqual(colors, 3)


if __name__ == "__main__":
    unittest.main()
