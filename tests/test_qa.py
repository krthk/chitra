"""Check the gate itself cannot turn failures or stale evidence into PASS."""
import importlib.util
import os
from pathlib import Path
import sys
import subprocess
import tempfile
import unittest

spec = importlib.util.spec_from_file_location("chitra_qa", Path(__file__).resolve().parents[1] / "scripts/qa.py")
qa = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = qa
spec.loader.exec_module(qa)


class QaGateTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def step(self, code, timeout=5):
        return qa.execute_step("example", [sys.executable, "-c", code], self.root,
                               os.environ.copy(), self.root, timeout)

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
        result = subprocess.run([sys.executable, str(Path(qa.__file__).with_name("qa_lint.py")), str(tool)],
                                capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)


if __name__ == "__main__":
    unittest.main()
