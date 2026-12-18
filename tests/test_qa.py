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
qa_bench_base = _load("chitra_qa_bench_base", "qa_bench_base.py")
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
        self.assertEqual(qa_migrations.query(db, "PRAGMA user_version"), [(7,)])
        with self.assertRaises(SystemExit) as ctx:
            qa_migrations.check_upgraded(db)
        self.assertIn("user_version 7", str(ctx.exception))

    def test_nonzero_command_is_failure_and_preserves_output(self):
        result = self.step("print('diagnostic evidence'); raise SystemExit(7)")
        self.assertEqual(result["status"], "FAIL")
        self.assertEqual(result["exit_code"], 7)
        self.assertIn("diagnostic evidence", (self.root / result["log"]).read_text())

    def test_qt_partitions_run_every_function_once_and_propagate_failure(self):
        fake = self.root / "fake-qt"
        fake.write_text(f"#!{sys.executable}\n" + """import json, os, sys
if '-functions' in sys.argv:
    print(os.environ.get('FAKE_QT_FUNCTIONS', 'first()\\nsecond()\\nthird()'))
else:
    print(json.dumps(sys.argv[1:]))
    sys.exit(7 if 'second' in sys.argv else 0)
""")
        fake.chmod(0o755)
        import json
        seen = []
        for part, expected_code in ((0, 0), (1, 7), (2, 0)):
            report = self.root / f"reports/ui__part{part}.xml"
            result = subprocess.run([sys.executable, SCRIPTS_DIR / "qa_qt_partition.py", fake,
                                     str(part), "3", report], capture_output=True, text=True)
            self.assertEqual(result.returncode, expected_code, result.stderr)
            args = json.loads(result.stdout)
            seen.extend(args[:args.index("-o")])
            self.assertIn(f"{report},junitxml", args)
        self.assertCountEqual(seen, ["first", "second", "third"])
        # An empty partition must fail, rather than invoke Qt with no filters (all tests).
        result = subprocess.run([sys.executable, SCRIPTS_DIR / "qa_qt_partition.py", fake, "1", "2",
                                 self.root / "empty.xml"], capture_output=True, text=True,
                                env={**os.environ, "FAKE_QT_FUNCTIONS": "only()"})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("no test functions", result.stderr)
        # A part that isn't one of the N would silently repeat another part's tests.
        for part in ("3", "-1"):
            result = subprocess.run([sys.executable, SCRIPTS_DIR / "qa_qt_partition.py", fake, "--", part, "3",
                                     self.root / "outside.xml"], capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("between 0 and", result.stderr)
        # Functions that run in their own entry are left out; a renamed one must not go unnoticed.
        result = subprocess.run([sys.executable, SCRIPTS_DIR / "qa_qt_partition.py", fake, "0", "1",
                                 self.root / "rest.xml", "--except", "second"], capture_output=True, text=True)
        self.assertEqual(json.loads(result.stdout)[:3], ["first", "third", "-o"], result.stderr)
        result = subprocess.run([sys.executable, SCRIPTS_DIR / "qa_qt_partition.py", fake, "0", "1",
                                 self.root / "rest.xml", "--except", "renamed"], capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("no such test function: renamed", result.stderr)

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

    def test_upload_probe_is_only_offered_with_the_host_live_probe(self):
        for argv in (["pr", "--uploads"], ["live-probe", "--uploads", "--container"]):
            result = subprocess.run([sys.executable, str(SCRIPTS_DIR / "qa.py"), *argv],
                                    capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 2, argv)
            self.assertIn("--uploads only goes with the live-probe profile", result.stderr)

    def test_recently_deleted_probe_is_only_offered_with_the_host_live_probe(self):
        for argv in (["pr", "--recently-deleted"], ["live-probe", "--recently-deleted", "--container"]):
            result = subprocess.run([sys.executable, str(SCRIPTS_DIR / "qa.py"), *argv],
                                    capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 2, argv)
            self.assertIn("--recently-deleted only goes with the live-probe profile", result.stderr)

    def test_live_probe_scorecard_says_whether_the_upload_probe_ran(self):
        steps = [{"name": "live-probe", "status": "PASS", "log": "live-probe.log"}]
        qa.write_report(self.root, {"profile": "live-probe", "commit": "abc", "dirty": False, "steps": steps})
        self.assertNotIn("upload probe", (self.root / "scorecard.md").read_text())
        steps.append({"name": "upload-probe", "status": "PASS", "log": "upload-probe.log"})
        qa.write_report(self.root, {"profile": "live-probe", "commit": "abc", "dirty": False, "steps": steps})
        self.assertIn("the upload probe (`upload-probe.json`)", (self.root / "scorecard.md").read_text())

    def test_bench_scorecard_states_its_base_scope_and_gaps(self):
        report = {"profile": "bench-runtime", "commit": "abc", "dirty": False,
                  "bench_base": {"sha": "f" * 40, "mode": "pr", "reason": "merge-base with origin/master"},
                  "steps": [{"name": "bench", "status": "FAIL", "log": "bench.log"}]}
        qa.write_report(self.root, report)
        text = (self.root / "scorecard.md").read_text()
        self.assertIn("FAIL", text)
        self.assertIn("runtime part", text)
        self.assertIn(f"Base: `{'f' * 40}` (merge-base with origin/master)", text)
        self.assertIn("alternating order", text)
        self.assertIn("NOT_RUN", text)
        self.assertNotIn("baseline.json", text)
        self.assertFalse(report["passed"])

    def test_build_dirs_are_isolated_and_build_type_is_specified_once(self):
        for profile in qa.PROFILES:
            build = qa.build_dir_for_profile(self.root, profile)
            self.assertNotEqual(build, self.root / "build")
            # The bench parts share one Release build (and its base build).
            expected = "qa-bench" if profile.startswith("bench") else f"qa-{profile}"
            self.assertEqual(build, self.root / f"build/{expected}")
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

    def test_ctest_runs_one_suite_per_cpu_up_to_a_cap(self):
        self.assertEqual(qa.ctest_parallelism(1), 1)
        self.assertEqual(qa.ctest_parallelism(4), 4)  # GitHub's public-repo runners
        self.assertEqual(qa.ctest_parallelism(24), 8)
        self.assertEqual(qa.ctest_parallelism(128), 8)

    def test_sanitizer_suites_get_a_hang_guard_with_room(self):
        # The sanitizer UI suite passed at 179.9 s of a 180 s guard on a hosted runner (#247).
        self.assertEqual(qa.suite_timeout("pr"), 180)
        self.assertEqual(qa.suite_timeout("sanitizer"), 360)
        self.assertEqual(qa.suite_timeout("release"), 600)

    def test_the_tests_step_outlasts_suites_that_queue_for_a_cpu(self):
        # No suite hung, yet the pr suites together ran past the step's old 360 s limit on a hosted
        # runner and the last three never reported: 355 s had gone when the tenth started.
        self.assertEqual(qa.step_timeout("tests", qa.suite_timeout("pr")), 720)
        self.assertEqual(qa.step_timeout("build", 180), 600)
        self.assertEqual(qa.step_timeout("bench", 180), 1500)
        self.assertEqual(qa.step_timeout("desktop-ui-tests", 180), 360)
        self.assertEqual(qa.step_timeout("install", 180), 180)

    def test_whole_run_budget_covers_serial_suites(self):
        # Include the remaining suites while retaining the per-suite hang guard.
        completed_and_remaining = [47, 149, 117, 21, 1, 4, 25, 1, 3, 12, 4, 1]
        self.assertGreater(qa.step_timeout("tests", qa.suite_timeout("pr")), sum(completed_and_remaining))
        self.assertEqual(qa.suite_timeout("pr"), 180)  # individual hang detection stays intact

    def test_no_test_overrides_the_profile_time_limit(self):
        # A TIMEOUT property beats ctest --timeout: it capped the release matrix at 180 s, not 600 (#95).
        self.assertNotRegex((ROOT / "CMakeLists.txt").read_text(), r"TIMEOUT \d")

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

    def test_partition_reports_keep_missing_failed_and_unreadable_tests_red(self):
        with tempfile.TemporaryDirectory() as temp:
            reports = Path(temp)
            first = reports / "ui__part0.xml"
            second = reports / "ui__part_gestures.xml"
            first.write_text('<testsuite><testcase name="albums(dark)"/></testsuite>')
            second.write_text('<testsuite><testcase name="video"/><testcase name="albums(rtl)"><failure/></testcase></testsuite>')
            results = qa_journeys.qt_results(reports)
            self.assertEqual(results, {"ui::albums": "fail", "ui::video": "pass"})
            second.unlink()
            journey = [{"id": "j", "name": "J", "qt": ["ui::video"]}]
            [row] = qa_journeys.evaluate(journey, qa_journeys.qt_results(reports), {}, None)
            self.assertIn("missing test ui::video", row["detail"])
            second.write_text('<testsuite><testcase name=')
            [row] = qa_journeys.evaluate(journey, qa_journeys.qt_results(reports), {}, None)
            self.assertIn("unreadable report for ui", row["detail"])

    @staticmethod
    def bench(verdicts: dict, parts=("runtime",)) -> dict:
        return {"verdicts": verdicts, "parts": list(parts),
                "metric_parts": {"album_sort_call_p50_ms": "runtime", "album_sort_instructions": "static"}}

    def test_journey_fails_on_missing_skipped_failed_or_bench_failure(self):
        ok_qt = {"ui::albums": "pass", "core::albumQueries": "pass"}
        steps = {"installed-smoke": "PASS"}
        [row] = qa_journeys.evaluate(self.JOURNEYS, ok_qt, steps, self.bench({"album_sort_call_p50_ms": "ok"}))
        self.assertEqual((row["status"], row["detail"]), ("PASS", ""))
        [row] = qa_journeys.evaluate(self.JOURNEYS, ok_qt, steps, self.bench({"album_sort_call_p50_ms": "accepted"}))
        self.assertEqual(row["status"], "PASS", "a regression accepted with Perf-Accepted passes")
        for qt, bench, expected in [
            ({"ui::albums": "pass"}, {"album_sort_call_p50_ms": "ok"}, "missing test core::albumQueries"),
            ({**ok_qt, "ui::albums": "skip"}, {"album_sort_call_p50_ms": "ok"}, "skipped: ui::albums"),
            ({**ok_qt, "ui::albums": "fail"}, {"album_sort_call_p50_ms": "ok"}, "failed: ui::albums"),
            (ok_qt, {"album_sort_call_p50_ms": "fail"}, "bench failed"),
            (ok_qt, {}, "not measured"),
        ]:
            [row] = qa_journeys.evaluate(self.JOURNEYS, qt, steps, self.bench(bench))
            self.assertEqual(row["status"], "FAIL", expected)
            self.assertIn(expected, row["detail"])

    def test_parts_a_profile_does_not_run_are_unchecked_not_failed(self):
        [row] = qa_journeys.evaluate(self.JOURNEYS, {"ui::albums": "pass", "core::albumQueries": "pass"},
                                     {"installed-smoke": "PASS"}, None)
        self.assertEqual(row["status"], "PASS")
        self.assertIn("not checked here: bench", row["detail"])
        [row] = qa_journeys.evaluate(self.JOURNEYS, None, {}, self.bench({"album_sort_call_p50_ms": "ok"}))
        self.assertEqual(row["status"], "PASS")
        # The static bench job doesn't measure album timings: unchecked there, not "not measured".
        journeys = [{"id": "a", "name": "A", "bench": ["album_sort_call_p50_ms", "album_sort_instructions"]}]
        [row] = qa_journeys.evaluate(journeys, None, {}, self.bench({"album_sort_instructions": "ok"}, ["static"]))
        self.assertEqual(row["status"], "PASS")
        self.assertIn("album_sort_call_p50_ms (runtime bench)", row["detail"])

    def test_bench_verdicts_merge_both_parts(self):
        tmp = Path(tempfile.mkdtemp())
        self.addCleanup(lambda: __import__("shutil").rmtree(tmp))
        import json
        for part, metric, verdict in (("runtime", "album_sort_call_p50_ms", "ok"),
                                      ("static", "album_sort_instructions", "fail")):
            (tmp / f"{part}.json").write_text(json.dumps({
                "parts": [part], "metric_parts": self.bench({})["metric_parts"],
                "rows": [{"metric": metric, "status": verdict}, {"metric": "sanity", "status": "fail"}]}))
        bench = qa_journeys.bench_results([tmp / "runtime.json", tmp / "static.json"])
        self.assertEqual(bench["parts"], ["runtime", "static"])
        self.assertEqual(bench["verdicts"], {"album_sort_call_p50_ms": "ok", "album_sort_instructions": "fail"})

    def test_ci_shares_cores(self):
        self.assertEqual(qa_ci.split_jobs(24, 3), 8)
        self.assertEqual(qa_ci.split_jobs(2, 3), 1)


class TempRepoTestCase(unittest.TestCase):
    """A throwaway repository: the tests also run from a source archive, which has no history."""

    def setUp(self):
        self.repo = Path(tempfile.mkdtemp())
        self.addCleanup(lambda: __import__("shutil").rmtree(self.repo))
        self.git("init", "-q", "-b", "master")
        self.git("config", "user.email", "qa@example.invalid")
        self.git("config", "user.name", "QA")

    def git(self, *args, date="2026-01-01T00:00:00"):
        env = {**os.environ, "GIT_AUTHOR_DATE": date, "GIT_COMMITTER_DATE": date}
        return subprocess.check_output(["git", *args], cwd=self.repo, text=True, env=env).strip()

    def commit(self, message, date):
        self.git("commit", "-q", "--allow-empty", "-m", message, date=date)
        return self.git("rev-parse", "HEAD")


class BenchBaseTests(TempRepoTestCase):
    """scripts/qa_bench_base.py: which commit the bench compares with, and its context."""

    def test_pr_base_is_the_merge_base_with_master(self):
        base = self.commit("one", "2026-01-01T00:00:00")
        self.git("switch", "-q", "-c", "feat/x")
        self.commit("feat: x\n\nPerf-Accepted: rss_steady_mb +2%, why", "2026-01-02T00:00:00")
        got = qa_bench_base.resolve(self.repo, {})
        self.assertEqual((got["sha"], got["mode"]), (base, "pr"))
        ctx = qa_bench_base.context(self.repo, base, {})
        self.assertEqual(len(ctx["commit_messages"]), 1)
        self.assertIn("Perf-Accepted: rss_steady_mb +2%", ctx["commit_messages"][0])

    def test_stacked_pr_compares_with_its_base_branch(self):
        self.commit("one", "2026-01-01T00:00:00")
        self.git("switch", "-q", "-c", "feat/base")
        stacked_on = self.commit("base work", "2026-01-02T00:00:00")
        self.git("update-ref", "refs/remotes/origin/feat/base", stacked_on)
        self.git("switch", "-q", "-c", "feat/top")
        self.commit("top work", "2026-01-03T00:00:00")
        got = qa_bench_base.resolve(self.repo, {"GITHUB_BASE_REF": "feat/base"})
        self.assertEqual((got["sha"], got["reason"]), (stacked_on, "merge-base with origin/feat/base"))

    def test_explicit_base_for_aa_runs(self):
        head = self.commit("one", "2026-01-01T00:00:00")
        got = qa_bench_base.resolve(self.repo, {"CHITRA_BENCH_BASE": "HEAD"})
        self.assertEqual((got["sha"], got["mode"]), (head, "pr"))

    def test_master_push_compares_with_the_newest_anchor(self):
        first = self.commit("one", "2026-01-01T00:00:00")
        self.git("tag", "v0.1", date="2026-01-01T00:00:00")
        anchor = self.commit("two", "2026-02-01T00:00:00")
        self.git("tag", "-a", "perf-anchor/2026-02-01", "-m", "cleanup", date="2026-02-01T00:00:00")
        self.commit("three", "2026-03-01T00:00:00")
        got = qa_bench_base.resolve(self.repo, {"GITHUB_EVENT_NAME": "push"})
        self.assertEqual((got["sha"], got["mode"]), (anchor, "drift"))
        self.assertNotEqual(got["sha"], first)

    def test_master_push_without_an_anchor_compares_with_its_parent(self):
        parent = self.commit("one", "2026-01-01T00:00:00")
        self.commit("two", "2026-01-02T00:00:00")
        got = qa_bench_base.resolve(self.repo, {"GITHUB_EVENT_NAME": "push"})
        self.assertEqual((got["sha"], got["mode"]), (parent, "drift"))
        self.assertIn("no perf anchor", got["reason"])

    def test_initial_anchor_is_the_landed_calibrated_harness(self):
        self.commit("initial", "2026-01-01T00:00:00")
        self.git("switch", "-q", "-c", "feat/bench")
        (self.repo / "bench").mkdir()
        (self.repo / "bench/noise.json").write_text("{}\n")
        self.git("add", "bench/noise.json")
        self.commit("calibrated harness", "2026-01-02T00:00:00")
        self.git("switch", "-q", "master")
        self.git("merge", "--squash", "feat/bench")
        anchor = self.commit("land calibrated bench", "2026-01-03T00:00:00")
        self.commit("first increase", "2026-01-04T00:00:00")
        self.commit("second increase", "2026-01-05T00:00:00")
        got = qa_bench_base.resolve(self.repo, {"GITHUB_EVENT_NAME": "push"})
        self.assertEqual((got["sha"], got["mode"]), (anchor, "drift"))

    def test_stored_binaries_are_found_only_for_their_commit(self):
        build = self.repo / "build"
        build.mkdir()
        for name in ("chitra", "chitra_bench_fixture"):
            (build / name).write_text("x")
        dest = qa_bench_base.binaries_dir(self.repo / "out", "a" * 40)
        qa_bench_base.store_binaries(build, dest, "a" * 40)
        self.assertTrue(qa_bench_base.has_binaries(dest, "a" * 40))
        self.assertFalse(qa_bench_base.has_binaries(dest, "b" * 40))
        (dest / "chitra").unlink()
        self.assertFalse(qa_bench_base.has_binaries(dest, "a" * 40))



class PerfDebtTests(TempRepoTestCase):
    """scripts/qa_perf_debt.py: a master push that drifted past +10% from its anchor."""

    def setUp(self):
        super().setUp()
        self.anchor = self.commit("anchor", "2026-01-01T00:00:00")
        self.commit("feat: x\n\nPerf-Accepted: rss_steady_mb +14%, why", "2026-01-02T00:00:00")

    def evidence(self, mode: str, change: float) -> Path:
        import json
        sys.path.insert(0, str(ROOT / "bench"))
        import benchlib
        root = Path(tempfile.mkdtemp())
        self.addCleanup(lambda: __import__("shutil").rmtree(root))
        doc = {"parts": ["runtime"], "base": {"label": self.anchor, "fixture": {}}, "head": {"label": "HEAD", "fixture": {}},
               "samples": {"rss_steady_mb": {"base": [150.0], "head": [150.0 * (1 + change / 100)]}},
               "startup_modules": {}, "sanity_failures": []}
        part = root / "qa-bench-runtime-x" / "run"
        part.mkdir(parents=True)
        (part / "bench.json").write_text(json.dumps(doc))
        (part / "bench-compare.json").write_text(json.dumps(benchlib.compare(doc, mode=mode)))
        return root

    def run_dry(self, evidence: Path) -> str:
        return subprocess.check_output([sys.executable, str(SCRIPTS_DIR / "qa_perf_debt.py"), "--repo", "o/r",
                                        "--head", "HEAD", "--dry-run", str(evidence)], text=True,
                                       env={**os.environ, "GIT_DIR": str(self.repo / ".git")})

    def test_drift_past_ten_percent_drafts_the_issue(self):
        out = self.run_dry(self.evidence("drift", 14.0))
        self.assertIn("# Performance drift since", out)
        self.assertIn("| rss_steady_mb | 150 | 171 | +14.0% |", out)
        self.assertIn("## Accepted regressions since the anchor", out)
        self.assertIn("rss_steady_mb +14%, why", out)

    def run_api(self, existing_issues: list[dict]) -> list[tuple[str, str, dict | None]]:
        """Run main() against a mocked GitHub API; return the (method, url, payload) writes."""
        import importlib.util
        from unittest import mock
        spec = importlib.util.spec_from_file_location("qa_perf_debt", SCRIPTS_DIR / "qa_perf_debt.py")
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        calls = []

        def fake_api(method, url, token, payload=None):
            calls.append((method, url, payload))
            if method == "GET":
                return existing_issues
            return {"number": 7}

        argv = ["qa_perf_debt.py", "--repo", "o/r", "--head", "HEAD", str(self.evidence("drift", 14.0))]
        with mock.patch.object(mod, "api", fake_api), mock.patch.object(sys, "argv", argv), \
                mock.patch.dict(os.environ, {"GITHUB_TOKEN": "t", "GIT_DIR": str(self.repo / ".git")}):
            self.assertEqual(mod.main(), 0)
        return [c for c in calls if c[0] != "GET"]

    def alert(self, number: int, body: str, title: str | None = None) -> dict:
        # Triage may reword the title (as on #113); only the anchor stays in it.
        return {"number": number, "body": body,
                "title": title or f"perf(bench): investigate historical layout drift since {self.anchor[:12]}"}

    def test_update_keeps_human_triage_and_labels(self):
        human = "## Triage\n\n- Size: size:S\n- Owner note: do not close\n"
        for body in (human, human + "\nold CI text without markers\n"):
            [(method, url, payload)] = self.run_api([self.alert(113, body)])
            self.assertEqual((method, url), ("PATCH", "https://api.github.com/repos/o/r/issues/113"))
            self.assertEqual(list(payload), ["body"])  # never labels, type or title
            self.assertTrue(payload["body"].startswith(body.rstrip()))
            self.assertIn("| rss_steady_mb | 150 | 171 | +14.0% |", payload["body"])
        [(_, _, payload)] = self.run_api([self.alert(113, payload["body"] + "\n\nLater note.")])
        self.assertTrue(payload["body"].endswith("Later note."))
        self.assertEqual(payload["body"].count("rss_steady_mb | 150"), 1)
        # Another anchor's alert is not this one: a new issue is opened instead.
        [(method, _, _)] = self.run_api([self.alert(9, "x", "Performance drift since 000000000000")])
        self.assertEqual(method, "POST")

    def test_new_alert_has_type_size_and_intent(self):
        [(method, _, payload)] = self.run_api([])
        self.assertEqual(method, "POST")
        self.assertEqual(payload["type"], "Task")
        self.assertEqual(payload["labels"], ["perf-debt", "P2", "size:S"])

    def test_small_drift_or_pr_results_do_nothing(self):
        self.assertIn("no metric drifted", self.run_dry(self.evidence("drift", 4.0)))
        self.assertIn("no drift-mode bench results", self.run_dry(self.evidence("pr", 13.0)))
