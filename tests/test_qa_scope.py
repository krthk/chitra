"""A QA job may be skipped only when nothing it reads changed."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import qa_scope  # noqa: E402

FILES = ["README.md", "THIRD_PARTY_NOTICES.md", "docs/qa.md", "src/main.cpp", "sync/src/server.py",
         "sync/tests/test_server.py", "tests/chitra_tests_catalog.cpp", "tests/test_qa.py",
         "share/migrations/001.sql", "bench/noise.json"]
ENV = {"GITHUB_BASE_REF": "master"}


class ScopeTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.git("init", "-q", "-b", "master")
        for name in FILES:
            self.write(name, "base")
        self.commit()
        self.git("checkout", "-q", "-b", "feature")

    def git(self, *args):
        subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid",
                        "-c", "commit.gpgsign=false", *args], cwd=self.root, check=True, capture_output=True)

    def write(self, name, text):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def commit(self):
        self.git("add", "-A")
        self.git("commit", "-q", "-m", "change")

    def scope(self, profile, env=ENV, context=None):
        return qa_scope.scope(self.root, profile, env, context or {})

    def skipped(self, env=ENV):
        return [p for p in qa_scope.PROFILES if self.scope(p, env)["unchanged"]]

    def test_docs_skip_every_job(self):
        self.write("docs/qa.md", "new")
        self.write("docs/added.md", "new")
        self.write(".github/copilot-instructions.md", "new")
        (self.root / "README.md").unlink()
        self.commit()
        self.assertEqual(self.skipped(), list(qa_scope.PROFILES))

    def test_sidecar_and_test_changes_skip_only_the_bench(self):
        for name in ("sync/src/server.py", "tests/chitra_tests_catalog.cpp", "tests/ui_test_support.h"):
            self.write(name, "new")
            self.commit()
            self.assertEqual(self.skipped(), ["bench-runtime", "bench-static"], name)

    def test_pure_python_test_changes_skip_sanitizer_and_bench(self):
        for name in ("sync/tests/test_server.py", "tests/test_qa.py", "tests/test_land.py",
                     "tests/test_install.py", "bin/build", "bin/land", "bin/test",
                     ".github/workflows/release.yml"):
            self.write(name, "new")
            self.commit()
            self.assertEqual(self.skipped(), ["sanitizer", "bench-runtime", "bench-static"], name)
            self.git("reset", "-q", "--hard", "master")
        for name in (".github/workflows/ci-image.yml", ".github/workflows/nightly.yml",
                     ".github/workflows/security.yml"):
            self.write(name, "new")
            self.commit()
            self.assertEqual(self.skipped(), list(qa_scope.PROFILES), name)
            self.git("reset", "-q", "--hard", "master")
        # bench/tests/ has both Python unit tests and C++ chitra_bench_tests: only .py skips sanitizer.
        self.write("bench/tests/test_benchlib.py", "new")
        self.commit()
        self.assertEqual(self.skipped(), ["sanitizer"])
        self.git("reset", "-q", "--hard", "master")
        self.write("bench/tests/bench_tests.cpp", "new")
        self.commit()
        self.assertEqual(self.skipped(), [])

    def test_anything_else_runs_every_job(self):
        for name in ("src/main.cpp", "share/migrations/001.sql", "bench/noise.json",
                     "THIRD_PARTY_NOTICES.md", "src/notes.md", "ci/arch-snapshot", ".github/workflows/test.yml",
                     "scripts/qa.py", "a-new-top-level-file"):
            self.write(name, "new")
            self.write("docs/qa.md", "new")  # docs alongside code change nothing
            self.commit()
            self.assertEqual(self.skipped(), [], name)
            self.git("reset", "-q", "--hard", "master")

    def test_deleting_or_changing_the_mode_of_an_input_runs_the_jobs(self):
        (self.root / "src/main.cpp").chmod(0o755)
        self.commit()
        self.assertEqual(self.skipped(), [])
        self.git("rm", "-q", "src/main.cpp")
        self.git("commit", "-q", "-m", "delete")
        self.assertEqual(self.skipped(), [])

    def test_a_stacked_pr_is_not_compared_with_its_untested_base(self):
        self.write("src/main.cpp", "untested")
        self.commit()
        self.git("update-ref", "refs/remotes/origin/feature", "HEAD")
        self.write("docs/qa.md", "new")
        self.commit()
        self.assertEqual(self.scope("pr", {"GITHUB_BASE_REF": "feature"})["changed"], [])
        self.assertEqual(self.skipped({"GITHUB_BASE_REF": "feature"}), [])

    def test_a_green_result_is_reused_only_for_the_same_inputs(self):
        self.write("src/main.cpp", "new")
        self.commit()
        first = {p: self.scope(p)["key"] for p in qa_scope.PROFILES}
        self.assertEqual(len(set(first.values())), 4)
        self.write("docs/qa.md", "new")
        self.commit()
        self.assertEqual({p: self.scope(p)["key"] for p in qa_scope.PROFILES}, first)
        self.write("sync/src/server.py", "new")
        self.commit()
        self.assertEqual([p for p in qa_scope.PROFILES if self.scope(p)["key"] == first[p]],
                         ["bench-runtime", "bench-static"])
        self.write("src/main.cpp", "newer")
        self.commit()
        self.assertFalse([p for p in qa_scope.PROFILES if self.scope(p)["key"] == first[p]])

    def test_a_bench_result_depends_on_its_base_and_on_perf_accepted(self):
        self.write("src/main.cpp", "new")
        self.commit()
        line = "Perf-Accepted: rss_steady_mb +3%, covers stay decoded"
        keys = {self.scope("bench-runtime", context=c)["key"]
                for c in ({}, {"body": line}, {"commit_messages": [line.replace("3%", "4%")]},
                          {"labels": ["perf-approved"]})}
        self.assertEqual(len(keys), 4)
        self.assertEqual(self.scope("bench-runtime", context={"body": "reworded", "labels": ["qa"]})["key"],
                         self.scope("bench-runtime")["key"])
        before = {p: self.scope(p)["key"] for p in ("pr", "bench-runtime")}
        self.git("checkout", "-q", "master")
        self.write("src/main.cpp", "new")  # the same change lands by another route
        self.commit()
        self.git("checkout", "-q", "feature")
        self.git("rebase", "-q", "master")
        self.assertEqual(self.scope("pr")["key"], before["pr"])
        self.assertNotEqual(self.scope("bench-runtime")["key"], before["bench-runtime"])

    def test_bench_raw_key_ignores_perf_accepted_so_body_edits_can_recompare(self):
        self.write("src/main.cpp", "new")
        self.commit()
        a = self.scope("bench-runtime", context={})
        b = self.scope("bench-runtime", context={"body": "Perf-Accepted: rss_steady_mb +2%, cache"})
        self.assertEqual(a["raw_key"], b["raw_key"])
        self.assertNotEqual(a["key"], b["key"])
        self.assertNotEqual(a["acceptance_hash"], b["acceptance_hash"])
        # Changing bench inputs (noise.json or src/) must invalidate raw_key too.
        self.write("bench/noise.json", "updated")
        self.commit()
        c = self.scope("bench-runtime", context={})
        self.assertNotEqual(a["raw_key"], c["raw_key"])


if __name__ == "__main__":
    unittest.main()
