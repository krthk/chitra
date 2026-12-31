"""Check the gate itself cannot turn failures, blank renders, or stale evidence into PASS."""
import importlib.util
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import textwrap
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
            if profile == "sanitizer":
                cxx_flags = [arg for arg in cmd if isinstance(arg, str) and arg.startswith("-DCMAKE_CXX_FLAGS=")]
                self.assertEqual(len(cxx_flags), 1)
                self.assertIn("-O1", cxx_flags[0])
                self.assertIn("-fsanitize=address,undefined", cxx_flags[0])
                debug_flags = [arg for arg in cmd if isinstance(arg, str) and arg.startswith("-DCMAKE_CXX_FLAGS_DEBUG=")]
                self.assertEqual(debug_flags, ["-DCMAKE_CXX_FLAGS_DEBUG=-g1"])

    def test_a_gate_is_red_unless_every_job_it_needs_passed(self):
        # The step both required checks run, as it stands in the workflow.
        workflow = (ROOT / ".github/workflows/test.yml").read_text()
        step = workflow.split("      - &verify_the_outcome\n", 1)[1].split("\n\n      - &", 1)[0]
        script = textwrap.dedent(step.split("        run: |\n", 1)[1])

        def gate(event, run, **results):
            needs = {job.replace("_", "-"): {"result": result, "outputs": {}} for job, result in results.items()}
            done = subprocess.run([sys.executable, "-c", script], capture_output=True, text=True, env={
                "QA_PROFILE": "sanitizer", "NEEDS": json.dumps(needs), "GITHUB_EVENT_NAME": event, "RUN": run,
                "WHY": "Skipped.", "PR_ONLY_JOB": "hunt", "GITHUB_STEP_SUMMARY": str(self.root / "summary.md")})
            return done.returncode, done.stderr.strip()

        good = {"plan": "success", "build": "success", "a_shard": "success", "hunt": "success"}
        self.assertEqual(gate("pull_request", "true", **good), (0, ""))
        self.assertEqual(gate("push", "", **{**good, "hunt": "skipped"}), (0, ""))
        self.assertEqual(gate("pull_request", "false", plan="success", build="skipped", a_shard="skipped", hunt="skipped"),
                         (0, ""))
        self.assertIn("Passed: build, a-shard, hunt.", (self.root / "summary.md").read_text())
        for job in good:
            for result in ("failure", "cancelled", "skipped"):
                self.assertEqual(gate("pull_request", "true", **{**good, job: result}),
                                 (1, f"{job.replace('_', '-')}: {result}"))
        self.assertEqual(gate("push", "", **{**good, "a_shard": "skipped", "hunt": "skipped"}), (1, "a-shard: skipped"))
        self.assertEqual(gate("push", "", **{**good, "hunt": "failure"}), (1, "hunt: failure"))
        self.assertEqual(gate("pull_request", "", **good)[0], 1)

    def test_ci_container_requires_the_face_naming_tests(self):
        # They need numpy, which CI's image has (python-numpy): there a missing one fails instead of skipping (#679).
        self.assertIn("-DCHITRA_REQUIRE_NAMING_TESTS=ON", qa.cmake_configure_command(self.root, self.root / "b", "pr", pinned=True))
        self.assertNotIn("-DCHITRA_REQUIRE_NAMING_TESTS=ON", qa.cmake_configure_command(self.root, self.root / "b", "pr"))
        self.assertIn("python-numpy", (ROOT / "ci/packages.txt").read_text().split())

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
        self.assertEqual(first, f"localhost/chitra-ci:{qa.ci_image_digest(ci)}")
        self.assertEqual(first, qa.container_image_tag(ci))
        (ci / "arch-snapshot").write_text("2026/12/15\n")
        self.assertNotEqual(first, qa.container_image_tag(ci))

    def test_parse_shard_validates_bounds(self):
        self.assertEqual(qa.parse_shard("1/2"), (1, 2))
        self.assertEqual(qa.parse_shard("3/3"), (3, 3))
        for bad in ("0/2", "3/2", "1/0", "1", "a/b"):
            with self.assertRaises(ValueError, msg=bad):
                qa.parse_shard(bad)

    def test_skip_build_argument_validation(self):
        qa_script = Path(__file__).resolve().parents[1] / "scripts/qa.py"
        both = subprocess.run([sys.executable, str(qa_script), "pr", "--build-only", "--skip-build"],
                              capture_output=True, text=True)
        self.assertEqual(both.returncode, 2)
        self.assertIn("cannot be combined", both.stderr)

        wrong_profile = subprocess.run([sys.executable, str(qa_script), "bench-runtime", "--skip-build"],
                                       capture_output=True, text=True)
        self.assertEqual(wrong_profile.returncode, 2)
        self.assertIn("only applies to pr, release, and sanitizer", wrong_profile.stderr)

    # The package runs these tests from the source archive, and the runner reads the commit first.
    @unittest.skipUnless((Path(__file__).resolve().parents[1] / ".git").exists(), "needs a git checkout")
    def test_skip_build_needs_a_build(self):
        qa_script = Path(__file__).resolve().parents[1] / "scripts/qa.py"
        missing = subprocess.run(
            [sys.executable, str(qa_script), "pr", "--skip-build",
             "--build-root", str(self.root / "empty-build"), "--output", str(self.root / "out")],
            capture_output=True, text=True,
        )
        self.assertEqual(missing.returncode, 2)
        self.assertIn("requires an existing configured build", missing.stderr)

    def test_verify_build_identity_rejects_missing_or_stale_builds(self):
        build = self.root / "qa-pr"
        build.mkdir()
        expected = qa.build_identity("pr", "abc123", "digest-1", "/repo/sync/.venv/bin/python")
        self.assertIn("existing configured build", qa.verify_build_identity(build, expected))

        (build / "CTestTestfile.cmake").write_text("# ctest\n", encoding="utf-8")
        self.assertIn(qa.BUILD_IDENTITY_FILE, qa.verify_build_identity(build, expected))

        identity_path = build / qa.BUILD_IDENTITY_FILE
        identity_path.write_text("{not-json", encoding="utf-8")
        self.assertIn("could not read", qa.verify_build_identity(build, expected))

        identity_path.write_text(json.dumps(qa.build_identity("pr", "older", "digest-1", "/repo/sync/.venv/bin/python")), encoding="utf-8")
        self.assertIn("stale build", qa.verify_build_identity(build, expected))

        identity_path.write_text(json.dumps(qa.build_identity("pr", "abc123", "digest-2", "/repo/sync/.venv/bin/python")), encoding="utf-8")
        self.assertIn("stale build", qa.verify_build_identity(build, expected))

        identity_path.write_text(json.dumps(qa.build_identity("sanitizer", "abc123", "digest-1", "/repo/sync/.venv/bin/python")), encoding="utf-8")
        self.assertIn("stale build", qa.verify_build_identity(build, expected))

        identity_path.write_text(json.dumps(qa.build_identity("pr", "abc123", "digest-1", "/other/.venv/bin/python")), encoding="utf-8")
        self.assertIn("stale build", qa.verify_build_identity(build, expected))

        identity_path.write_text(json.dumps(expected), encoding="utf-8")
        self.assertIsNone(qa.verify_build_identity(build, expected))

    def test_shard_expected_reports_check_only_that_shards_suites_and_hidpi(self):
        req = frozenset({"chitra_tests__catalog.xml", "chitra_ui_tests__grid_1.xml", "chitra_migration_tests.xml"})
        shard_reports, expect_hidpi = qa.expected_shard_reports(
            {"chitra_tests_catalog", "chitra_ui_tests_hidpi", "chitra_sync_tests_1"}, req
        )
        self.assertEqual(shard_reports, frozenset({"chitra_tests__catalog.xml"}))
        self.assertTrue(expect_hidpi)

        other_reports, other_hidpi = qa.expected_shard_reports(
            {"chitra_ui_tests_grid_1", "chitra_migration_tests"}, req
        )
        self.assertEqual(other_reports, frozenset({"chitra_ui_tests__grid_1.xml", "chitra_migration_tests.xml"}))
        self.assertFalse(other_hidpi)

        # In a pinned environment, a shard passes when its own reports + hidpi (if scheduled) exist,
        # and fails if one of its scheduled reports or its hidpi report is missing.
        reports_dir = self.root / "reports"
        reports_dir.mkdir()
        (reports_dir / "chitra_tests__catalog.xml").write_text("<testsuite><testcase name='ok'/></testsuite>")
        art1 = self.root / "art1"
        art1.mkdir()
        rep1 = {"profile": "pr", "environment": {"pinned": True}, "steps": [{"name": "tests", "status": "PASS"}]}
        qa.check_unexpected_skips(rep1, art1, reports_dir, shard_reports, expect_hidpi)
        self.assertEqual(rep1["steps"][-1]["status"], "FAIL")
        self.assertIn("chitra_ui_tests_hidpi", (art1 / "skips.log").read_text())

        (reports_dir / "chitra_ui_tests_hidpi__GridUiTests.xml").write_text("<testsuite><testcase name='ok'/></testsuite>")
        art2 = self.root / "art2"
        art2.mkdir()
        rep2 = {"profile": "pr", "environment": {"pinned": True}, "steps": [{"name": "tests", "status": "PASS"}]}
        qa.check_unexpected_skips(rep2, art2, reports_dir, shard_reports, expect_hidpi)
        self.assertEqual(rep2["steps"][-1]["status"], "PASS")

        # Missing-registration safeguard: a required suite absent from all_tests still fails the shard.
        missing_reg_reports, missing_hidpi = qa.shard_report_expectations(
            {"chitra_tests_catalog"},
            {"chitra_tests_catalog", "chitra_ui_tests_grid_1"},
            "pr",
            req,
        )
        self.assertIn("chitra_migration_tests.xml", missing_reg_reports)
        self.assertTrue(missing_hidpi)

    def test_container_runs_as_the_caller_and_sees_a_worktree_git_dir(self):
        root, common = Path("/w/chitra-wt"), Path("/w/chitra/.git")
        cmd = qa.container_run_command("/usr/bin/podman", "img", root, common, ["true"], 1000, 1000)
        self.assertIn("--userns=keep-id", cmd)
        self.assertIn(f"{root}:{root}", cmd)
        self.assertIn(f"{root / 'build/container/fontconfig'}:/var/cache/fontconfig", cmd)
        self.assertIn(f"{common}:{common}:ro", cmd)
        self.assertEqual(cmd[-2:], ["img", "true"])
        docker = qa.container_run_command("/usr/bin/docker", "img", root, root / ".git", ["true"], 1000, 1001)
        self.assertIn("1000:1001", docker)
        self.assertIn(f"{root / 'build/container/fontconfig'}:/var/cache/fontconfig", docker)
        self.assertFalse(any(a.endswith(":ro") for a in docker), "a plain checkout's .git is already mounted")

    def test_container_refreshes_fontconfig_cache_and_reinstalls_sidecar(self):
        # uv keeps an installed wheel whose version didn't change, so after a rebase that
        # adds a migration the reused container venv kept stale sidecar code (#74). A real
        # uv run isn't used here: tests run with a throwaway HOME, so CI's uv cache is out
        # of reach offline.
        self.assertIn("--reinstall-package chitra-sync", qa.CONTAINER_SIDECAR_SYNC)
        self.assertIn("--no-editable", qa.CONTAINER_SIDECAR_SYNC)
        # Podman's --userns=keep-id layer copy updates /usr/share/fonts/noto's mtime past the
        # image's /var/cache/fontconfig checksum (#556); fc-cache -s refreshes the bind-mounted
        # cache before any Qt test starts, so fontconfig never writes into XDG_CACHE_HOME.
        inner = qa.container_inner_command(["pr", "--jobs", "4"])
        self.assertEqual(inner[:2], ["bash", "-c"])
        script = inner[2]
        self.assertLess(script.index(qa.CONTAINER_FONTCONFIG_SYNC), script.index("scripts/qa.py"))
        self.assertIn("fc-cache -s", script)
        self.assertIn(qa.CONTAINER_SIDECAR_SYNC, script)

    def test_failure_digest_names_the_failing_assertion_and_keeps_the_tail(self):
        log = "\n".join([f"noise {i}" for i in range(500)] + [
            "FAIL!  : CatalogTests::photoRowModel() 'timings.last() < 50' returned FALSE.",
            *[f"more noise {i}" for i in range(100)], "Errors while running CTest"])
        digest = qa.failure_digest(log)
        self.assertIn("FAIL!  : CatalogTests::photoRowModel()", digest)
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
        self.assertEqual(qa.step_timeout("tests", qa.suite_timeout("sanitizer")), 1440)
        self.assertEqual(qa.step_timeout("build", 180), 600)
        self.assertGreaterEqual(qa.step_timeout("build", qa.suite_timeout("sanitizer")), 900)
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

    def test_unexpected_skips_fail_in_pinned_environment_and_on_unreadable_xml(self):
        reports = self.root / "reports"
        reports.mkdir()
        self.assertLessEqual({"chitra_tests__catalog.xml", "chitra_ui_tests__gestures.xml",
                              # a class in parts writes one report per part
                              "chitra_ui_tests__grid_1.xml", "chitra_ui_tests__grid_2.xml",
                              "chitra_single_instance_tests_1.xml", "chitra_single_instance_tests_2.xml"},
                             qa.REQUIRED_QT_REPORTS)
        self.assertNotIn("chitra_ui_tests__grid.xml", qa.REQUIRED_QT_REPORTS)
        for name in (*qa.REQUIRED_QT_REPORTS, "chitra_ui_tests_hidpi__GridUiTests.xml"):
            (reports / name).write_text('<testsuite><testcase name="okTest"/></testsuite>')
        (reports / "chitra_ui_tests__grid_1.xml").write_text(
            '<testsuite><testcase name="largeLibraryScrubberScale"><skipped message="minimal"/></testcase>'
            '<testcase name="okTest"/></testsuite>'
        )
        artifacts = self.root / "out-ok"
        artifacts.mkdir()
        report = {"profile": "pr", "environment": {"pinned": True},
                  "steps": [{"name": "tests", "status": "PASS", "log": "tests.log"}]}
        qa.check_unexpected_skips(report, artifacts, reports)
        self.assertEqual(report["steps"][-1]["status"], "PASS")

        # A partial skip in a data-driven test (one row passes, one row skips) must still fail.
        (reports / "chitra_tests__catalog.xml").write_text(
            '<testsuite><testcase name="localeTest(en)"/>'
            '<testcase name="localeTest(ar)"><skipped message="missing locale"/></testcase></testsuite>'
        )
        artifacts_partial = self.root / "out-partial"
        artifacts_partial.mkdir()
        report_partial = {"profile": "pr", "environment": {"pinned": True},
                          "steps": [{"name": "tests", "status": "PASS", "log": "tests.log"}]}
        qa.check_unexpected_skips(report_partial, artifacts_partial, reports)
        self.assertEqual(report_partial["steps"][-1]["status"], "FAIL")
        self.assertIn("unexpected QSKIP in chitra_tests__catalog::localeTest(ar)",
                      (artifacts_partial / "skips.log").read_text())

        # A missing required suite report (e.g. a part of chitra_single_instance_tests) fails in pinned CI.
        (reports / "chitra_tests__catalog.xml").write_text('<testsuite><testcase name="okTest"/></testsuite>')
        (reports / "chitra_single_instance_tests_2.xml").unlink()
        artifacts_missing = self.root / "out-missing"
        artifacts_missing.mkdir()
        report_missing = {"profile": "pr", "environment": {"pinned": True},
                          "steps": [{"name": "tests", "status": "PASS", "log": "tests.log"}]}
        qa.check_unexpected_skips(report_missing, artifacts_missing, reports)
        self.assertEqual(report_missing["steps"][-1]["status"], "FAIL")
        self.assertIn("missing JUnit report chitra_single_instance_tests_2.xml",
                      (artifacts_missing / "skips.log").read_text())

        # Unreadable XML (crashed suite) fails even on an unpinned host.
        (reports / "chitra_tests__catalog.xml").write_text("<testsuite><testcase name=")
        artifacts_crash = self.root / "out-crash"
        artifacts_crash.mkdir()
        report_crash = {"profile": "pr", "environment": {"pinned": False},
                        "steps": [{"name": "tests", "status": "PASS", "log": "tests.log"}]}
        qa.check_unexpected_skips(report_crash, artifacts_crash, reports)
        self.assertEqual(report_crash["steps"][-1]["status"], "FAIL")
        self.assertIn("unreadable JUnit report chitra_tests__catalog.xml", (artifacts_crash / "skips.log").read_text())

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


class SuiteBudgetTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def record(self, suites, profile="pr"):
        """The tests step after reading a JUnit file in the shape ctest writes."""
        junit = self.root / "ctest.xml"
        cases = "".join(
            f'\t<testcase name="{name}" classname="{name}" time="{seconds}" status="run">\n'
            "\t\t<properties/>\n\t\t<system-out>PASS</system-out>\n\t</testcase>\n"
            for name, seconds in suites)
        junit.write_text('<?xml version="1.0" encoding="UTF-8"?>\n'
                         f'<testsuite name="(empty)" tests="{len(suites)}" failures="0" time="526">\n'
                         f"{cases}</testsuite>\n")
        step = {"name": "tests", "status": "PASS", "log": "tests.log"}
        qa.record_suite_times(step, junit, qa.suite_timeout(profile))
        return step

    def test_the_five_slowest_suites_are_recorded_slowest_first(self):
        step = self.record([(f"suite{n}", n * 9.0) for n in (3, 1, 6, 2, 5, 4)])
        self.assertEqual([s["name"] for s in step["slowest_suites"]],
                         ["suite6", "suite5", "suite4", "suite3", "suite2"])
        self.assertEqual(step["slowest_suites"][0],
                         {"name": "suite6", "seconds": 54.0, "percent_of_timeout": 30})

    def test_only_a_suite_over_60_percent_of_its_timeout_is_warned_about(self):
        for profile, threshold in (("pr", 108), ("sanitizer", 216)):
            step = self.record([("under", threshold - 0.5), ("over", threshold + 0.5)], profile)
            [warning] = step["warnings"]
            self.assertTrue(warning.startswith("over took "), warning)
            self.assertIn("CHITRA_TEST_CLASS_IN_PARTS", warning)
            self.assertEqual(step["status"], "PASS")

    def test_every_suite_over_the_budget_is_warned_about_not_only_the_slowest_five(self):
        self.assertEqual(len(self.record([(f"suite{n}", 170) for n in range(7)])["warnings"]), 7)

    def test_warnings_reach_the_scorecard_without_failing_the_run(self):
        report = {"profile": "pr", "commit": "abc", "dirty": False, "steps": [self.record([("slow", 150)])]}
        qa.write_report(self.root, report)
        self.assertTrue(report["passed"])
        self.assertIn("Warning: slow took 150 s of its 180 s timeout", (self.root / "scorecard.md").read_text())

    def test_missing_or_unreadable_junit_file_yields_nothing(self):
        broken = self.root / "broken.xml"
        broken.write_text("<testsuite><testcase")
        for junit in (self.root / "missing.xml", broken):
            step = {"name": "tests", "status": "FAIL", "log": "tests.log"}
            qa.record_suite_times(step, junit, 180)
            self.assertEqual(step, {"name": "tests", "status": "FAIL", "log": "tests.log"})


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

    def test_working_tree_state_detects_edits_to_already_dirty_and_untracked_files(self):
        tracked = self.repo / "src.txt"
        tracked.write_text("v1\n")
        self.git("add", "src.txt")
        self.commit("initial", "2026-01-01T00:00:00")
        tracked.write_text("dirty-1\n")
        untracked = self.repo / "scratch.txt"
        untracked.write_text("u1\n")
        status1, digest1 = qa.working_tree_state(self.repo)
        tracked.write_text("dirty-2\n")
        status2, digest2 = qa.working_tree_state(self.repo)
        self.assertEqual(status1, status2)
        self.assertNotEqual(digest1, digest2)
        untracked.write_text("u2\n")
        status3, digest3 = qa.working_tree_state(self.repo)
        self.assertEqual(status2, status3)
        self.assertNotEqual(digest2, digest3)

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

    def migration(self, *names):
        folder = self.repo / "share/migrations"
        folder.mkdir(parents=True, exist_ok=True)
        for name in names:
            (folder / name).write_text("SELECT 1;\n")
        self.git("add", "share")

    def test_a_base_whose_migrations_clash_gives_way_to_the_newest_before_it(self):
        self.migration("007_baseline.sql")
        self.commit("start", "2026-01-01T00:00:00")
        self.migration("008_towns.sql")
        good = self.commit("one PR's 008", "2026-01-02T00:00:00")
        self.migration("008_albums.sql")
        self.commit("the other PR's 008", "2026-01-03T00:00:00")
        self.commit("landed on top of it", "2026-01-04T00:00:00")
        self.git("switch", "-q", "-c", "fix/number")
        self.git("mv", "share/migrations/008_albums.sql", "share/migrations/009_albums.sql")
        self.commit("fix: number it 009", "2026-01-05T00:00:00")
        got = qa_bench_base.resolve(self.repo, {})
        self.assertEqual((got["sha"], got["mode"]), (good, "pr"))
        self.assertIn("migrations clash", got["reason"])
        # Its repair landed: master's tip is the base again.
        self.git("branch", "-f", "master", "HEAD")
        self.git("switch", "-q", "-c", "feat/next")
        self.commit("next", "2026-01-06T00:00:00")
        self.assertEqual(qa_bench_base.resolve(self.repo, {})["sha"], self.git("rev-parse", "master"))

    def test_a_gap_is_a_clash_and_no_usable_commit_keeps_the_base(self):
        self.migration("007_baseline.sql", "009_later.sql")
        base = self.commit("a gap from the start", "2026-01-01T00:00:00")
        self.assertTrue(qa_bench_base.migrations_clash(self.repo, base))
        self.assertEqual(qa_bench_base.resolve(self.repo, {})["sha"], base)

    def test_stale_or_non_utf8_latest_marker_is_a_clash(self):
        self.migration("007_baseline.sql", "008_towns.sql")
        latest = self.repo / "share/migrations/LATEST"
        latest.write_text("008_towns.sql\n", encoding="utf-8")
        self.git("add", "share/migrations/LATEST")
        good = self.commit("matching LATEST", "2026-01-01T00:00:00")
        self.assertFalse(qa_bench_base.migrations_clash(self.repo, good))

        latest.write_text("007_baseline.sql\n", encoding="utf-8")
        self.git("add", "share/migrations/LATEST")
        stale = self.commit("stale LATEST", "2026-01-02T00:00:00")
        self.assertTrue(qa_bench_base.migrations_clash(self.repo, stale))
        self.assertEqual(qa_bench_base.resolve(self.repo, {})["sha"], good)

        latest.write_bytes(b"\xff\xfe")
        self.git("add", "share/migrations/LATEST")
        bad_utf8 = self.commit("non-utf8 LATEST", "2026-01-03T00:00:00")
        self.assertTrue(qa_bench_base.migrations_clash(self.repo, bad_utf8))
        self.assertEqual(qa_bench_base.resolve(self.repo, {})["sha"], good)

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


if __name__ == "__main__":
    unittest.main()
