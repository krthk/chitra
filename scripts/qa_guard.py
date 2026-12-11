#!/usr/bin/env python3
"""Keep red code off master. A GitHub ruleset already forces every change through a
PR; this checks what the ruleset doesn't (green QA jobs, an up-to-date head).

  qa_guard.py land PR [gh merge args] (bin/land)

land waits for a PR's checks, then merges only if every QA job passed on the
current head and the head contains the latest base, so what CI tested is what
lands. Standard library only; GitHub access goes through `gh`.
"""
from __future__ import annotations

import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
QA_JOBS = ("QA (pr, Arch Linux)", "QA (sanitizer, Arch Linux)", "QA (bench-runtime, Arch Linux)",
           "QA (bench-static, Arch Linux)")


def gh_json(*args: str):
    return json.loads(subprocess.check_output(["gh", *args], cwd=ROOT, text=True))


def qa_jobs_green(check_runs: list[dict]) -> tuple[bool, str]:
    """All four QA jobs completed successfully (the newest run of each counts)."""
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
    if len(sys.argv) >= 2 and sys.argv[1] == "land":
        return land(sys.argv[2:])
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
