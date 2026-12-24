"""bin/land against a fake `gh` on the PATH: which pull requests it merges, and how."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
BASH = shutil.which("bash")
HEAD = "0123456789abcdef0123456789abcdef01234567"
STACK = ("GraphQL: This pull request is part of a stack and must be merged using the "
         "asynchronous merge REST API. (mergePullRequest)")

# Answers as `gh` does once it has applied --jq, and records each call.
FAKE_GH = r'''
import json
import os
from pathlib import Path
import sys

state = Path(os.environ["LAND_TEST_STATE"])
config = json.loads((state / "config.json").read_text())
args = sys.argv[1:]
with (state / "calls.jsonl").open("a") as log:
    log.write(json.dumps(args) + "\n")

if args[:2] == ["pr", "view"]:
    print(config["head"] if "headRefOid" == args[args.index("--json") + 1]
          else "\t".join(["OPEN", "false", config["head"], "a title"]))
elif args[:2] == ["pr", "checks"]:
    pass
elif args[:2] == ["pr", "merge"]:
    if config["merge_error"]:
        print(config["merge_error"], file=sys.stderr)
        sys.exit(1)
    print("merged the usual way")
elif args[0] == "api":
    polls = state / "polls"
    seen = int(polls.read_text()) if polls.exists() else 0
    polls.write_text(str(seen + 1))
    answer = config["async"][seen]
    put = "-X" in args
    print("\t".join([answer[0], "the-uuid", answer[1]] if put else answer))
else:
    sys.exit(f"unexpected gh call: {args}")
'''


@unittest.skipUnless(BASH, "bash is required")
class LandTests(unittest.TestCase):
    def land(self, merge_error="", answers=(), args=("42",)):
        with tempfile.TemporaryDirectory() as tmp:
            state = Path(tmp)
            (state / "config.json").write_text(json.dumps(
                {"head": HEAD, "merge_error": merge_error, "async": list(answers)}))
            (state / "fake_gh.py").write_text(FAKE_GH)
            gh = state / "bin" / "gh"
            gh.parent.mkdir()
            gh.write_text(f'#!{BASH}\nexec "{sys.executable}" "{state / "fake_gh.py"}" "$@"\n')
            gh.chmod(0o755)
            env = dict(os.environ, PATH=f"{gh.parent}{os.pathsep}{os.environ['PATH']}",
                       LAND_TEST_STATE=str(state), CHITRA_LAND_POLL_SECONDS="0")
            result = subprocess.run([BASH, str(ROOT / "bin" / "land"), *args], env=env,
                                    capture_output=True, text=True, timeout=60)
            calls = [json.loads(line) for line in (state / "calls.jsonl").read_text().splitlines()]
        return result, calls

    def test_an_ordinary_pull_request_merges_the_usual_way(self):
        result, calls = self.land()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(["pr", "merge", "42", "--match-head-commit", HEAD, "--squash"], calls)
        self.assertFalse([c for c in calls if c[0] == "api"])

    def test_a_stacked_pull_request_merges_through_the_asynchronous_api(self):
        result, calls = self.land(STACK, [["pending", "Merge request enqueued."],
                                         ["pending", "Merge request enqueued."],
                                         ["merged", "Pull request was merged."]])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Pull request was merged.", result.stdout)
        api = [c for c in calls if c[0] == "api"]
        self.assertEqual(len(api), 3)
        put = api[0]
        self.assertEqual(put[1:4], ["-X", "PUT", "repos/{owner}/{repo}/pulls/42/merge-async"])
        # Pinned to the head whose checks passed, squashed, and never past the rules.
        self.assertIn(f"sha={HEAD}", put)
        self.assertIn("merge_method=squash", put)
        self.assertIn("merge_action=direct_merge", put)
        self.assertFalse([a for a in put if "bypass" in a])
        self.assertEqual(api[1][1], "repos/{owner}/{repo}/pulls/42/merge-async/the-uuid")

    def test_a_stacked_pull_request_that_was_merged_meanwhile_is_done(self):
        result, calls = self.land(STACK, [["merged", "Pull request was merged."]])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len([c for c in calls if c[0] == "api"]), 1)

    def test_a_failed_asynchronous_merge_fails_with_githubs_reason(self):
        result, _ = self.land(STACK, [["pending", "Merge request enqueued."],
                                      ["failed", "Required status check is failing."]])
        self.assertEqual(result.returncode, 1)
        self.assertIn("Required status check is failing.", result.stderr)

    def test_any_other_merge_failure_is_reported_and_nothing_else_is_tried(self):
        result, calls = self.land("GraphQL: Pull Request is not mergeable (mergePullRequest)")
        self.assertEqual(result.returncode, 1)
        self.assertIn("not mergeable", result.stderr)
        self.assertFalse([c for c in calls if c[0] == "api"])

    def test_a_stacked_pull_request_is_only_squashed(self):
        result, calls = self.land(STACK, args=("42", "--rebase"))
        self.assertEqual(result.returncode, 1)
        self.assertIn("only with --squash", result.stderr)
        self.assertFalse([c for c in calls if c[0] == "api"])


if __name__ == "__main__":
    unittest.main()
