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
qa_journeys = _load("chitra_qa_journeys", "qa_journeys.py")
qa_ci = _load("chitra_qa_ci", "qa_ci.py")
ROOT = SCRIPTS_DIR.parent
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

    def test_a_tree_from_another_generator_is_rebuilt_from_scratch(self):
        build = self.root / "build/qa-pr"
        build.mkdir(parents=True)
        cache = build / "CMakeCache.txt"
        cache.write_text("CMAKE_GENERATOR:INTERNAL=Ninja\n")
        qa.drop_tree_of_other_generator(build, "Ninja")
        self.assertTrue(cache.is_file(), "a tree of the same generator is kept for incremental builds")
        cache.write_text("CMAKE_GENERATOR:INTERNAL=Unix Makefiles\n")
        qa.drop_tree_of_other_generator(build, "Ninja")
        self.assertFalse(build.exists(), "cmake refuses to reconfigure a Makefile tree as Ninja")
        qa.drop_tree_of_other_generator(build, "Ninja")  # no tree yet: nothing to do
        cmd = qa.cmake_configure_command(self.root, build, "pr", generator="Ninja")
        self.assertEqual(cmd[cmd.index("-G") + 1], "Ninja")

    def test_container_build_trees_and_ccache_are_separate_from_host_builds(self):
        container_root = self.root / "build/container"
        self.assertEqual(qa.build_dir_for_profile(self.root, "pr", container_root), container_root / "qa-pr")
        cmd = qa.cmake_configure_command(self.root, self.root / "b", "pr", "/usr/bin/ccache")
        self.assertIn("-DCMAKE_CXX_COMPILER_LAUNCHER=/usr/bin/ccache", cmd)
        self.assertFalse(any("LAUNCHER" in str(a) for a in qa.cmake_configure_command(self.root, self.root / "b", "pr")))

    def test_scorecard_says_whether_the_toolchain_was_pinned(self):
        etc = self.root / "etc"
        etc.mkdir()
        unpinned = qa.environment_identity(etc)
        self.assertEqual(unpinned, {"pinned": False})
        self.assertIn("unpinned", qa.describe_environment(unpinned))
        (etc / "chitra-ci-snapshot").write_text("2026/12/08\n")
        (etc / "chitra-ci-packages.txt").write_text("qt6-base 6.12.1-1\n")
        pinned = qa.environment_identity(etc)
        self.assertEqual(pinned["arch_snapshot"], "2026/12/08")
        self.assertIn("2026/12/08", qa.describe_environment(pinned))
        (etc / "chitra-ci-packages.txt").write_text("qt6-base 6.12.2-1\n")
        self.assertNotEqual(qa.environment_identity(etc)["packages_sha256"], pinned["packages_sha256"])

    def test_container_image_is_rebuilt_when_ci_files_change(self):
        ci = self.root / "ci"
        ci.mkdir()
        (ci / "arch-snapshot").write_text("2026/12/08\n")
        first = qa.container_image_tag(ci)
        self.assertEqual(first, qa.container_image_tag(ci))
        (ci / "arch-snapshot").write_text("2026/12/15\n")
        self.assertNotEqual(first, qa.container_image_tag(ci))

    def test_container_runs_as_the_caller_and_sees_a_worktree_git_dir(self):
        root, common = Path("/w/chitra-wt"), Path("/w/chitra/.git")
        cmd = qa.container_run_command("/usr/bin/podman", "img", root, common, ["true"], 1000, 1000)
        self.assertIn("--userns=keep-id", cmd)
        self.assertIn(f"{root}:{root}", cmd)
        self.assertIn(f"{common}:{common}:ro", cmd)
        self.assertEqual(cmd[-2:], ["img", "true"])
        docker = qa.container_run_command("/usr/bin/docker", "img", root, root / ".git", ["true"], 1000, 1001)
        self.assertIn("1000:1001", docker)
        self.assertFalse(any(a.endswith(":ro") for a in docker), "a plain checkout's .git is already mounted")

    def test_container_venv_reinstalls_the_sidecar_every_run(self):
        # uv keeps an installed wheel whose version didn't change, so after a rebase that
        # adds a migration the reused container venv kept stale sidecar code (#74). A real
        # uv run isn't used here: tests run with a throwaway HOME, so CI's uv cache is out
        # of reach offline.
        self.assertIn("--reinstall-package chitra-sync", qa.CONTAINER_SIDECAR_SYNC)
        self.assertIn("--no-editable", qa.CONTAINER_SIDECAR_SYNC)

    def test_failure_digest_names_the_failing_assertion_and_keeps_the_tail(self):
        log = "\n".join([f"noise {i}" for i in range(500)] + [
            "FAIL!  : ChitraTests::photoRowModel() 'timings.last() < 50' returned FALSE.",
            *[f"more noise {i}" for i in range(100)], "Errors while running CTest"])
        digest = qa.failure_digest(log)
        self.assertIn("FAIL!  : ChitraTests::photoRowModel()", digest)
        self.assertIn("Errors while running CTest", digest)
        self.assertNotIn("noise 10\n", digest)
        self.assertLess(len(digest.splitlines()), 80)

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


class JourneyTests(unittest.TestCase):
    JOURNEYS = [{"id": "albums", "name": "Albums", "qt": ["ui::albums", "core::albumQueries"],
                 "steps": ["installed-smoke"], "bench": ["album_sort_call_p50_ms"]}]

    def test_every_journey_names_tests_and_metrics_that_exist(self):
        sources = {"chitra_tests": ROOT / "tests/chitra_tests.cpp", "chitra_ui_tests": ROOT / "tests/qa_ui_tests.cpp"}
        sys.path.insert(0, str(ROOT / "bench"))
        import benchlib
        qa_source = (SCRIPTS_DIR / "qa.py").read_text()
        journeys = qa_journeys.load(ROOT / "tests/journeys.json")
        self.assertGreaterEqual(len(journeys), 8)
        for journey in journeys:
            for test in journey.get("qt", []):
                suite, function = test.split("::")
                self.assertIn(suite, sources, test)
                self.assertIn(f"void {function}()", sources[suite].read_text(), f"{journey['id']}: {test}")
            for metric in journey.get("bench", []):
                self.assertTrue(metric in benchlib.POLICY or metric.startswith("startup_modules."), metric)
            for step in journey.get("steps", []):
                self.assertIn(f'("{step}"', qa_source, step)

    def test_qt_junit_folds_data_rows_and_reports_skips(self):
        reports = Path(tempfile.mkdtemp())
        self.addCleanup(lambda: __import__("shutil").rmtree(reports))
        (reports / "ui.xml").write_text("""<testsuite name="QaUiTests">
          <testcase name="albums(dark)"/><testcase name="albums(rtl)"><failure message="x"/></testcase>
          <testcase name="video"><skipped message="no ffmpeg"/></testcase>
          <testcase name="scrub(a)"><skipped/></testcase><testcase name="scrub(b)"/>
        </testsuite>""")
        self.assertEqual(qa_journeys.qt_results(reports),
                         {"ui::albums": "fail", "ui::video": "skip", "ui::scrub": "pass"})
        (reports / "core.xml").write_text("<testsuite><testcase name=")  # crashed mid-write
        results = qa_journeys.qt_results(reports)
        [row] = qa_journeys.evaluate([{"id": "j", "name": "J", "qt": ["core::anything"]}], results, {}, None)
        self.assertEqual(row["status"], "FAIL")
        self.assertIn("unreadable report for core", row["detail"])

    def test_journey_fails_on_missing_skipped_failed_or_bench_failure(self):
        ok_qt = {"ui::albums": "pass", "core::albumQueries": "pass"}
        steps = {"installed-smoke": "PASS"}
        [row] = qa_journeys.evaluate(self.JOURNEYS, ok_qt, steps, {"album_sort_call_p50_ms": "ok"})
        self.assertEqual((row["status"], row["detail"]), ("PASS", ""))
        for qt, bench, expected in [
            ({"ui::albums": "pass"}, {"album_sort_call_p50_ms": "ok"}, "missing test core::albumQueries"),
            ({**ok_qt, "ui::albums": "skip"}, {"album_sort_call_p50_ms": "ok"}, "skipped: ui::albums"),
            ({**ok_qt, "ui::albums": "fail"}, {"album_sort_call_p50_ms": "ok"}, "failed: ui::albums"),
            (ok_qt, {"album_sort_call_p50_ms": "fail"}, "bench failed"),
            (ok_qt, {}, "not measured"),
        ]:
            [row] = qa_journeys.evaluate(self.JOURNEYS, qt, steps, bench)
            self.assertEqual(row["status"], "FAIL", expected)
            self.assertIn(expected, row["detail"])

    def test_parts_a_profile_does_not_run_are_unchecked_not_failed(self):
        [row] = qa_journeys.evaluate(self.JOURNEYS, {"ui::albums": "pass", "core::albumQueries": "pass"},
                                     {"installed-smoke": "PASS"}, None)
        self.assertEqual(row["status"], "PASS")
        self.assertIn("not checked here: bench", row["detail"])
        [row] = qa_journeys.evaluate(self.JOURNEYS, None, {}, {"album_sort_call_p50_ms": "ok"})
        self.assertEqual(row["status"], "PASS")

    def test_ci_shares_cores_and_records_passes_by_tree(self):
        self.assertEqual(qa_ci.split_jobs(24, 3), 8)
        self.assertEqual(qa_ci.split_jobs(2, 3), 1)
        root = Path(tempfile.mkdtemp())
        self.addCleanup(lambda: __import__("shutil").rmtree(root))
        self.assertFalse(qa_ci.has_pass_record(root, "abc"))
        qa_ci.pass_record_dir(root).mkdir(parents=True)
        (qa_ci.pass_record_dir(root) / "abc.json").write_text("{}")
        self.assertTrue(qa_ci.has_pass_record(root, "abc"))
