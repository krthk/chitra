#!/usr/bin/env python3
"""Keep red code off master while the repository can't use branch protection.

  qa_guard.py pre-push REMOTE URL    (from .githooks/pre-push; ref lines on stdin)
  qa_guard.py land PR [gh merge args] (bin/land)

pre-push refuses to update master/main unless the pushed commit has green QA checks
on GitHub, or a passing `bin/qa ci` was recorded for its exact tree, or the push
changes documentation only. Pushes to other branches only get a reminder.

land waits for a PR's checks, then merges only if every QA job passed on the
current head and the head contains the latest base, so what CI tested is what
lands. Standard library only; GitHub access goes through `gh`.
"""
from __future__ import annotations

import json
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import qa_ci  # noqa: E402

PROTECTED = ("refs/heads/master", "refs/heads/main")
ZERO = re.compile(r"^0+$")
QA_JOBS = ("QA (pr, Arch Linux)", "QA (sanitizer, Arch Linux)", "QA (bench, Arch Linux)")
DOCS_ONLY = re.compile(r"^(docs/.*|.*\.md|LICENSE|\.agents/.*\.md)$")
OVERRIDE = "CHITRA_PUSH_UNVERIFIED"


def git(*args: str) -> str:
    return subprocess.check_output(["git", *args], cwd=ROOT, text=True).strip()


def gh_json(*args: str):
    return json.loads(subprocess.check_output(["gh", *args], cwd=ROOT, text=True))


def qa_jobs_green(check_runs: list[dict]) -> tuple[bool, str]:
    """All three QA jobs completed successfully (the newest run of each counts)."""
    latest: dict[str, dict] = {}
    for run in check_runs:
        name = run.get("name")
        if name in QA_JOBS and (name not in latest or run.get("id", 0) > latest[name].get("id", 0)):
            latest[name] = run
    missing = [name for name in QA_JOBS if name not in latest]
    if missing:
        return False, "no result for " + ", ".join(missing)
    bad = [f"{n}: {r.get('conclusion') or r.get('status')}" for n, r in latest.items()
           if r.get("status") != "completed" or r.get("conclusion") != "success"]
    return (not bad), "; ".join(bad)


def docs_only(files: list[str]) -> bool:
    return bool(files) and all(DOCS_ONLY.match(f) for f in files)


def verify_master_push(local_sha: str, remote_sha: str, *, has_record, changed_files, check_runs) -> tuple[bool, str]:
    if has_record(local_sha):
        return True, "local `bin/qa ci` pass recorded for this tree"
    if not ZERO.match(remote_sha):
        files = changed_files(remote_sha, local_sha)
        if files is not None and docs_only(files):
            return True, "documentation-only change"
    runs = check_runs(local_sha)
    if runs is None:
        return False, "could not ask GitHub for this commit's checks (is `gh` logged in?)"
    green, why = qa_jobs_green(runs)
    return (True, "QA checks green on GitHub") if green else (False, why)


def _changed_files(old: str, new: str):
    try:
        return git("diff", "--name-only", f"{old}..{new}").splitlines()
    except subprocess.CalledProcessError:
        return None  # the remote commit isn't here; can't tell


def _check_runs(sha: str):
    try:
        return gh_json("api", f"repos/{{owner}}/{{repo}}/commits/{sha}/check-runs?per_page=100")["check_runs"]
    except (OSError, subprocess.CalledProcessError, KeyError, json.JSONDecodeError):
        return None


def pre_push(lines: list[str]) -> int:
    refused = False
    for line in lines:
        parts = line.split()
        if len(parts) != 4:
            continue
        _local_ref, local_sha, remote_ref, remote_sha = parts
        if ZERO.match(local_sha):
            continue  # deleting a ref
        if remote_ref not in PROTECTED:
            if not qa_ci.has_pass_record(ROOT, qa_ci.tree_of(ROOT, local_sha)):
                print(f"pre-push: no local `bin/qa ci` pass for {local_sha[:10]}; CI will run it on the PR.",
                      file=sys.stderr)
            continue
        if os.environ.get(OVERRIDE) == "1":
            print(f"pre-push: {OVERRIDE}=1, pushing {local_sha[:10]} to {remote_ref} unverified", file=sys.stderr)
            continue
        ok, why = verify_master_push(
            local_sha, remote_sha,
            has_record=lambda sha: qa_ci.has_pass_record(ROOT, qa_ci.tree_of(ROOT, sha)),
            changed_files=_changed_files, check_runs=_check_runs)
        if ok:
            print(f"pre-push: {remote_ref} <- {local_sha[:10]}: {why}", file=sys.stderr)
        else:
            refused = True
            print(f"pre-push: refusing to push {local_sha[:10]} to {remote_ref}: {why}.\n"
                  "  Land through a PR with `bin/land <pr>`, or run `./bin/qa ci` on a clean tree first.\n"
                  f"  Owner override: {OVERRIDE}=1 git push ...", file=sys.stderr)
    return 1 if refused else 0


def land_problems(pr: dict, runs: list[dict], behind_by: int) -> list[str]:
    problems = []
    if pr.get("state") != "OPEN":
        problems.append(f"PR is {pr.get('state', 'not open').lower()}")
    if pr.get("isDraft"):
        problems.append("PR is a draft")
    green, why = qa_jobs_green(runs)
    if not green:
        problems.append(f"QA checks are not all green: {why}")
    if behind_by:
        problems.append(f"head is {behind_by} commit(s) behind {pr.get('baseRefName')}: update the branch so CI "
                        "tests what will land")
    return problems


def land(argv: list[str]) -> int:
    if not argv:
        print("usage: bin/land PR [gh pr merge args, default --squash]", file=sys.stderr)
        return 2
    number, merge_args = argv[0], argv[1:] or ["--squash"]
    fields = "number,state,isDraft,headRefOid,baseRefName,title"
    pr = gh_json("pr", "view", number, "--json", fields)
    head = pr["headRefOid"]
    print(f"land: waiting for checks on #{pr['number']} {pr['title']!r} ({head[:10]}) ...", flush=True)
    subprocess.run(["gh", "pr", "checks", number, "--watch", "--interval", "30"], cwd=ROOT)
    pr = gh_json("pr", "view", number, "--json", fields)
    if pr["headRefOid"] != head:
        print("land: the PR head moved while waiting; run bin/land again", file=sys.stderr)
        return 1
    runs = gh_json("api", f"repos/{{owner}}/{{repo}}/commits/{head}/check-runs?per_page=100")["check_runs"]
    compare = gh_json("api", f"repos/{{owner}}/{{repo}}/compare/{pr['baseRefName']}...{head}")
    problems = land_problems(pr, runs, int(compare.get("behind_by", 0)))
    if problems:
        print("land: refusing to merge #" + str(pr["number"]) + ":\n  " + "\n  ".join(problems), file=sys.stderr)
        return 1
    return subprocess.run(["gh", "pr", "merge", number, "--match-head-commit", head, *merge_args], cwd=ROOT).returncode


def main() -> int:
    if len(sys.argv) >= 2 and sys.argv[1] == "pre-push":
        return pre_push(sys.stdin.read().splitlines())
    if len(sys.argv) >= 2 and sys.argv[1] == "land":
        return land(sys.argv[2:])
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
