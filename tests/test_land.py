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
import shutil
import subprocess
import sys

state = Path(os.environ["LAND_TEST_STATE"])
config = json.loads((state / "config.json").read_text())
args = sys.argv[1:]
with (state / "calls.jsonl").open("a") as log:
    log.write(json.dumps(args) + "\n")

def emit(payload, fallback):
    if "--jq" in args and not os.environ.get("LAND_TEST_NO_JQ"):
        expr = args[args.index("--jq") + 1]
        jq = shutil.which("jq")
        if jq:
            res = subprocess.run([jq, "-r", expr], input=json.dumps(payload),
                                 capture_output=True, text=True, check=True)
            print(res.stdout, end="")
            return
    print(fallback)

if args[:2] == ["pr", "view"]:
    fields = args[args.index("--json") + 1]
    if fields == "headRefOid,baseRefName":
        emit(
            {"headRefOid": config["post_head"], "baseRefName": config["post_base"]},
            "\t".join([config["post_head"], config["post_base"]]),
        )
    else:
        touches = any(p.startswith("share/migrations/") for p in config["pr_files"])
        emit(
            {
                "state": "OPEN",
                "isDraft": False,
                "headRefOid": config["head"],
                "baseRefName": config["base"],
                "changedFiles": config["changed_files"],
                "files": [{"path": p} for p in config["pr_files"]],
                "title": "a title",
            },
            "\t".join([
                "OPEN", "false", config["head"], config["base"],
                str(config["changed_files"]), "true" if touches else "false", "a title",
            ]),
        )
elif args[:2] == ["pr", "checks"]:
    if "--json" in args:
        polls = state / "check_polls"
        seen = int(polls.read_text()) if polls.exists() else 0
        polls.write_text(str(seen + 1))
        seq = config["ci_check_polls"]
        items = seq[min(seen, len(seq) - 1)] if seq else []
        ci_items = [x for x in items if x.get("workflow") == "CI & Validation"]
        if any(x.get("bucket") in ("fail", "cancel") for x in ci_items):
            fb = "failed"
        elif any(x.get("bucket") == "pending" for x in ci_items):
            fb = "pending"
        else:
            fb = "done"
        emit(items, fb)
    elif config["checks_error"]:
        print(config["checks_error"], file=sys.stderr)
        sys.exit(1)
elif args[:2] == ["pr", "merge"]:
    if config["merge_error"]:
        print(config["merge_error"], file=sys.stderr)
        sys.exit(1)
    print("merged the usual way")
elif args[0] == "api" and any(a.startswith("repos/{owner}/{repo}/pulls/") and a.endswith("/files") for a in args):
    files = config["paginated_files"] if "--paginate" in args else config["pr_files"]
    hits = sum(1 for p in files if p.startswith("share/migrations/"))
    emit([{"filename": p} for p in files], str(hits))
elif args[0] == "api" and any(a.startswith("repos/{owner}/{repo}/compare/") for a in args):
    files = list(config["base_migrations"])
    extra = config["base_compare_extra_files"]
    payload_files = [{"filename": p} for p in files] + [{"filename": f"src/f{i}.cpp"} for i in range(extra)]
    migr = [p for p in files if p.startswith("share/migrations/")]
    emit({"files": payload_files}, "\t".join([str(len(payload_files)), ", ".join(migr)]))
elif args[0] == "api":
    polls = state / "polls"
    seen = int(polls.read_text()) if polls.exists() else 0
    polls.write_text(str(seen + 1))
    answer = config["async"][seen]
    put = "-X" in args
    emit(
        {"status": answer[0], "details": {"uuid": "the-uuid", "message": answer[1]}}
        if put else {"status": answer[0], "details": {"message": answer[1]}},
        "\t".join([answer[0], "the-uuid", answer[1]] if put else answer),
    )
else:
    sys.exit(f"unexpected gh call: {args}")
'''


@unittest.skipUnless(BASH, "bash is required")
class LandTests(unittest.TestCase):
    def land(self, merge_error="", answers=(), args=("42",), base="master", post_base=None,
             post_head=None, pr_files=(), changed_files=None, paginated_files=(),
             base_migrations=(), base_compare_extra_files=0, ci_check_polls=(), checks_error=""):
        with tempfile.TemporaryDirectory() as tmp:
            state = Path(tmp)
            (state / "config.json").write_text(json.dumps({
                "head": HEAD,
                "post_head": HEAD if post_head is None else post_head,
                "base": base,
                "post_base": base if post_base is None else post_base,
                "merge_error": merge_error,
                "async": list(answers),
                "pr_files": list(pr_files),
                "changed_files": len(pr_files) if changed_files is None else changed_files,
                "paginated_files": list(paginated_files),
                "base_migrations": list(base_migrations),
                "base_compare_extra_files": base_compare_extra_files,
                "ci_check_polls": list(ci_check_polls),
                "checks_error": checks_error,
            }))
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

    def test_a_migration_pr_is_refused_when_base_changed_migrations(self):
        result, calls = self.land(
            pr_files=("share/migrations/027_mine.sql", "share/migrations/LATEST"),
            base_migrations=("share/migrations/027_other.sql", "share/migrations/LATEST"),
        )
        self.assertEqual(result.returncode, 1)
        self.assertIn("changed share/migrations/", result.stderr)
        self.assertIn("027_other.sql", result.stderr)
        self.assertFalse([c for c in calls if c[:2] == ["pr", "merge"]])
        compare = [c for c in calls if c[0] == "api"]
        self.assertEqual(len(compare), 1)
        self.assertEqual(compare[0][1], f"repos/{{owner}}/{{repo}}/compare/{HEAD}...master")

    def test_a_migration_pr_merges_when_base_did_not_change_migrations(self):
        result, calls = self.land(pr_files=("share/migrations/027_mine.sql",), base_migrations=())
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(["pr", "merge", "42", "--match-head-commit", HEAD, "--squash"], calls)

    def test_a_large_pr_paginates_files_to_detect_migrations_and_encodes_base(self):
        result, calls = self.land(
            base="feat/a#b",
            pr_files=("src/a.cpp",),
            changed_files=120,
            paginated_files=("src/a.cpp", "share/migrations/027_late.sql"),
            base_migrations=("share/migrations/027_other.sql",),
        )
        self.assertEqual(result.returncode, 1)
        self.assertIn("changed share/migrations/", result.stderr)
        files_calls = [c for c in calls if c[0] == "api" and "repos/{owner}/{repo}/pulls/42/files" in c]
        self.assertEqual(len(files_calls), 1)
        self.assertIn("--paginate", files_calls[0])
        compare_calls = [c for c in calls if c[0] == "api" and f"repos/{{owner}}/{{repo}}/compare/{HEAD}...feat/a%23b" in c]
        self.assertEqual(len(compare_calls), 1)

    def test_a_migration_pr_is_refused_when_compare_truncates_at_300_files(self):
        result, calls = self.land(
            pr_files=("share/migrations/027_mine.sql",),
            base_migrations=(),
            base_compare_extra_files=300,
        )
        self.assertEqual(result.returncode, 1)
        self.assertIn("300+ changed files", result.stderr)
        self.assertFalse([c for c in calls if c[:2] == ["pr", "merge"]])

    def test_base_retargeting_while_waiting_is_refused(self):
        result, calls = self.land(base="feat/base", post_base="master")
        self.assertEqual(result.returncode, 1)
        self.assertIn("base changed", result.stderr)
        self.assertFalse([c for c in calls if c[:2] == ["pr", "merge"]])

    def test_waits_for_pending_sharded_ci_checks_before_required_watch(self):
        pending = [{"workflow": "CI & Validation", "bucket": "pending"},
                   {"workflow": "CI & Validation", "bucket": "pass"}]
        done = [{"workflow": "CI & Validation", "bucket": "pass"},
                {"workflow": "Security", "bucket": "pending"}]
        result, calls = self.land(ci_check_polls=[pending, pending, done])
        self.assertEqual(result.returncode, 0, result.stderr)
        poll_calls = [c for c in calls if c[:2] == ["pr", "checks"] and "--json" in c]
        self.assertEqual(len(poll_calls), 3)
        self.assertIn(["pr", "checks", "42", "--required", "--watch", "--fail-fast", "--interval", "30"], calls)

    def test_refuses_immediately_when_a_ci_shard_fails_even_if_another_gate_passed(self):
        # Even if --required would otherwise report pass (e.g. bench-static passed before pr-gate registered),
        # a failed CI & Validation shard must abort bin/land immediately without merging.
        failing = [{"workflow": "CI & Validation", "bucket": "fail"},
                   {"workflow": "CI & Validation", "bucket": "pending"}]
        result, calls = self.land(ci_check_polls=[failing])
        self.assertEqual(result.returncode, 1)
        self.assertIn("failed or was cancelled", result.stderr)
        poll_calls = [c for c in calls if c[:2] == ["pr", "checks"] and "--json" in c]
        self.assertEqual(len(poll_calls), 1)
        self.assertFalse([c for c in calls if c[:2] == ["pr", "merge"]])


if __name__ == "__main__":
    unittest.main()
