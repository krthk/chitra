"""bin/land must not let red or out-of-date PRs reach master."""
import importlib.util
from pathlib import Path
import sys
import unittest

SCRIPTS_DIR = Path(__file__).resolve().parents[1] / "scripts"
sys.path.insert(0, str(SCRIPTS_DIR))
spec = importlib.util.spec_from_file_location("chitra_qa_guard", SCRIPTS_DIR / "qa_guard.py")
guard = importlib.util.module_from_spec(spec)
spec.loader.exec_module(guard)

GREEN = [{"id": i, "name": n, "status": "completed", "conclusion": "success"} for i, n in enumerate(guard.QA_JOBS)]



class GreenChecksTests(unittest.TestCase):
    def test_red_pending_or_missing_jobs_are_not_green(self):
        self.assertTrue(guard.qa_jobs_green(GREEN)[0])
        red = [dict(r) for r in GREEN]
        red[2]["conclusion"] = "failure"
        ok, why = guard.qa_jobs_green(red)
        self.assertFalse(ok)
        self.assertIn("bench", why)
        pending = [dict(r, status="in_progress", conclusion=None) for r in GREEN]
        self.assertFalse(guard.qa_jobs_green(pending)[0])
        ok, why = guard.qa_jobs_green(GREEN[:2])
        self.assertFalse(ok)
        self.assertIn("no result for QA (bench", why)

    def test_a_rerun_that_passed_supersedes_the_failed_attempt(self):
        runs = [*GREEN, {"id": -1, "name": guard.QA_JOBS[0], "status": "completed", "conclusion": "failure"}]
        self.assertTrue(guard.qa_jobs_green(runs)[0])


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
