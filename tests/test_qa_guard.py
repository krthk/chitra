"""The push guard and bin/land must not let red or untested commits reach master."""
import io
import importlib.util
from pathlib import Path
import sys
import unittest
from unittest import mock

SCRIPTS_DIR = Path(__file__).resolve().parents[1] / "scripts"
sys.path.insert(0, str(SCRIPTS_DIR))
spec = importlib.util.spec_from_file_location("chitra_qa_guard", SCRIPTS_DIR / "qa_guard.py")
guard = importlib.util.module_from_spec(spec)
spec.loader.exec_module(guard)

GREEN = [{"id": i, "name": n, "status": "completed", "conclusion": "success"} for i, n in enumerate(guard.QA_JOBS)]
OLD, NEW = "a" * 40, "b" * 40


def verify(record=False, files=None, runs=None, remote=OLD):
    return guard.verify_master_push(NEW, remote, has_record=lambda sha: record,
                                    changed_files=lambda old, new: files, check_runs=lambda sha: runs)


class PushGuardTests(unittest.TestCase):
    def test_green_ci_or_local_pass_allows_master(self):
        self.assertTrue(verify(runs=GREEN)[0])
        self.assertTrue(verify(record=True)[0])

    def test_red_pending_or_missing_ci_refuses_master(self):
        red = [dict(r) for r in GREEN]
        red[2]["conclusion"] = "failure"
        ok, why = verify(runs=red, files=["src/backend.cpp"])
        self.assertFalse(ok)
        self.assertIn("bench", why)
        pending = [dict(r, status="in_progress", conclusion=None) for r in GREEN]
        self.assertFalse(verify(runs=pending)[0])
        ok, why = verify(runs=GREEN[:2])
        self.assertFalse(ok)
        self.assertIn("no result for QA (bench", why)
        self.assertFalse(verify(runs=None)[0], "unreachable GitHub must not count as green")

    def test_a_rerun_that_passed_supersedes_the_failed_attempt(self):
        runs = [*GREEN, {"id": -1, "name": guard.QA_JOBS[0], "status": "completed", "conclusion": "failure"}]
        self.assertTrue(guard.qa_jobs_green(runs)[0])

    def test_docs_only_pushes_skip_the_gate_but_code_does_not(self):
        self.assertTrue(verify(files=["docs/qa.md", "README.md", "CLAUDE.md"], runs=[])[0])
        self.assertFalse(verify(files=["docs/qa.md", "scripts/qa.py"], runs=[])[0])
        self.assertFalse(verify(files=[], runs=[])[0])
        self.assertFalse(verify(files=["README.md"], runs=[], remote="0" * 40)[0], "new branch: no diff base")

    def test_other_branches_are_never_blocked(self):
        line = f"refs/heads/feat/x {NEW} refs/heads/feat/x {OLD}"
        with mock.patch.object(guard.qa_ci, "has_pass_record") as record, \
                mock.patch.object(guard.qa_ci, "tree_of", return_value="t"), \
                mock.patch("sys.stderr", new_callable=io.StringIO) as err:
            self.assertEqual(guard.pre_push([line]), 0)
        record.assert_not_called()
        self.assertEqual(err.getvalue(), "", "a branch push needs no local `bin/qa ci` pass")
        self.assertEqual(guard.pre_push([f"refs/heads/master {'0' * 40} refs/heads/master {OLD}"]), 0)

    def test_master_push_without_evidence_is_refused(self):
        line = f"refs/heads/master {NEW} refs/heads/master {OLD}"
        with mock.patch.object(guard.qa_ci, "has_pass_record", return_value=False), \
                mock.patch.object(guard.qa_ci, "tree_of", return_value="t"), \
                mock.patch.object(guard, "_changed_files", return_value=["src/backend.cpp"]), \
                mock.patch.object(guard, "_check_runs", return_value=[]), \
                mock.patch.dict(guard.os.environ, {guard.OVERRIDE: ""}):
            self.assertEqual(guard.pre_push([line]), 1)


class LandTests(unittest.TestCase):
    PR = {"state": "OPEN", "isDraft": False, "baseRefName": "master"}

    def test_lands_only_green_open_up_to_date_prs(self):
        self.assertEqual(guard.land_problems(self.PR, GREEN, 0), [])
        red = [dict(r) for r in GREEN]
        red[1]["conclusion"] = "failure"
        self.assertTrue(any("sanitizer" in p for p in guard.land_problems(self.PR, red, 0)))
        self.assertTrue(any("behind master" in p for p in guard.land_problems(self.PR, GREEN, 2)))
        self.assertTrue(guard.land_problems({**self.PR, "isDraft": True}, GREEN, 0))
        self.assertTrue(guard.land_problems({**self.PR, "state": "MERGED"}, GREEN, 0))


if __name__ == "__main__":
    unittest.main()
