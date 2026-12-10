"""`bin/qa ci`: every profile the CI workflow runs on a PR, on this machine, in the
pinned CI image, with one combined verdict.

Phases, chosen so that nothing competes with the bench:
  1. `pr` and `sanitizer` (each builds and tests), and the bench builds (this commit
     and its base), all at once;
  2. the bench parts one after the other, on an otherwise idle machine. CI runs each
     part as its own job; both compare this commit with its base on one machine.

A passing run on a clean tree is recorded under build/qa/ci-passes/ by tree hash;
.githooks/pre-push accepts a push to master whose tree has one. Standard library only.
"""
from __future__ import annotations

from datetime import datetime, timezone
import json
import os
from pathlib import Path
import subprocess
import sys
import time

import qa_journeys

CI_PROFILES = ("pr", "sanitizer", "bench-runtime", "bench-static")
BENCH_PROFILES = ("bench-runtime", "bench-static")


def pass_record_dir(root: Path) -> Path:
    return root / "build/qa/ci-passes"


def tree_of(root: Path, rev: str = "HEAD") -> str:
    return subprocess.check_output(["git", "rev-parse", f"{rev}^{{tree}}"], cwd=root, text=True).strip()


def has_pass_record(root: Path, tree: str) -> bool:
    return (pass_record_dir(root) / f"{tree}.json").is_file()


def split_jobs(cpus: int, ways: int) -> int:
    return max(1, cpus // ways)


def _start(root: Path, profile: str, out: Path, jobs: int, passthrough: list[str], extra: list[str]) -> tuple:
    cmd = [sys.executable, str(root / "scripts/qa.py"), profile, "--output", str(out),
           "--jobs", str(jobs), *passthrough, *extra]
    log = (out.parent / f"{out.name}.runner.log").open("w")
    return subprocess.Popen(cmd, cwd=root, stdout=log, stderr=subprocess.STDOUT), log


def _wait(proc_and_log: tuple) -> int:
    proc, log = proc_and_log
    code = proc.wait()
    log.close()
    return code


def _results(out: Path) -> dict:
    path = out / "results.json"
    return json.loads(path.read_text()) if path.is_file() else {"passed": False, "steps": []}


def run(root: Path, args, passthrough: list[str]) -> int:
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S.%fZ")
    top = (args.output or root / "build/qa" / f"{stamp}-ci").resolve()
    top.mkdir(parents=True, exist_ok=False)
    git = lambda *a: subprocess.check_output(["git", *a], cwd=root, text=True).strip()
    dirty = bool(git("status", "--porcelain"))
    commit, tree = git("rev-parse", "HEAD"), tree_of(root)
    cpus = os.cpu_count() or 2
    started = time.monotonic()

    # Phase 1: two full profiles plus the bench build, sharing the machine.
    jobs = split_jobs(cpus, 3)
    phase1 = {p: _start(root, p, top / p, jobs, passthrough, []) for p in ("pr", "sanitizer")}
    bench_build = _start(root, "bench-runtime", top / "bench-build", jobs, passthrough, ["--build-only"])
    codes = {p: _wait(h) for p, h in phase1.items()}
    codes["bench-build"] = _wait(bench_build)
    print(f"phase 1 (pr, sanitizer, bench build): {time.monotonic() - started:.0f}s", flush=True)

    # Phase 2: the bench parts on a quiet machine; their build steps find everything up to date.
    for profile in BENCH_PROFILES:
        phase2_start = time.monotonic()
        codes[profile] = _wait(_start(root, profile, top / profile, cpus, passthrough, []))
        print(f"phase 2 ({profile}): {time.monotonic() - phase2_start:.0f}s", flush=True)

    results = {p: _results(top / p) for p in CI_PROFILES}
    bench_build_ok = codes["bench-build"] == 0
    passed = bench_build_ok and all(r["passed"] for r in results.values())

    # Journeys across profiles: Qt verdicts and QA steps from `pr`, bench verdicts from `bench`.
    pr_report_dir = top / "pr/test-reports"
    qt = qa_journeys.qt_results(pr_report_dir) if any(pr_report_dir.glob("*.xml")) else None
    compares = [top / p / "bench-compare.json" for p in BENCH_PROFILES if (top / p / "bench-compare.json").is_file()]
    bench = qa_journeys.bench_results(compares) if compares else None
    steps = {s["name"]: s["status"] for s in results["pr"]["steps"]}
    journeys = qa_journeys.evaluate(qa_journeys.load(root / "tests/journeys.json"), qt, steps, bench)
    passed = passed and not qa_journeys.failed(journeys)

    elapsed = time.monotonic() - started
    env_line = next((line for line in ((top / "pr/scorecard.md").read_text().splitlines()
                                       if (top / "pr/scorecard.md").is_file() else [])
                     if line.startswith("Environment:")), "Environment: unknown")
    lines = [
        "# Chitra CI gate (same profiles as the PR workflow)", "",
        f"Result: **{'PASS' if passed else 'FAIL'}**",
        f"Commit: `{commit}`; tree: `{tree}`; dirty: {dirty}; wall time: {elapsed:.0f}s", env_line, "",
        "| Profile | Status | Scorecard |", "|---|---|---|",
    ]
    for profile in CI_PROFILES:
        status = "PASS" if results[profile]["passed"] else "FAIL"
        lines.append(f"| {profile} | {status} | [scorecard]({profile}/scorecard.md) |")
    if not bench_build_ok:
        lines.append("| bench build | FAIL | [scorecard](bench-build/scorecard.md) |")
    lines += ["", "## Core journeys", "", qa_journeys.to_markdown(journeys), ""]
    if dirty:
        lines += ["Dirty tree: this verifies the working tree, not the commit, so no pass is recorded.", ""]
    (top / "scorecard.md").write_text("\n".join(lines))

    if passed and not dirty:
        records = pass_record_dir(root)
        records.mkdir(parents=True, exist_ok=True)
        (records / f"{tree}.json").write_text(json.dumps(
            {"commit": commit, "tree": tree, "scorecard": str(top / "scorecard.md"), "finished_utc":
             datetime.now(timezone.utc).isoformat(timespec="seconds")}, indent=2) + "\n")

    for name in (*CI_PROFILES, "bench-build"):
        runner_log = top / f"{name}.runner.log"
        failed_here = codes.get(name, 0) != 0
        if failed_here and runner_log.is_file():
            # The child already printed its failing steps' digest; keep it bounded.
            print(f"==== {name} ====")
            print("\n".join(runner_log.read_text(errors="replace").splitlines()[-120:]))
    for profile in CI_PROFILES:
        print(f"{'PASS' if results[profile]['passed'] else 'FAIL'}: {profile}")
    for row in journeys:
        if row["status"] == "FAIL":
            print(f"FAIL: journey {row['name']}: {row['detail']}")
    print(f"{'PASS' if passed else 'FAIL'}: ci ({elapsed:.0f}s)")
    print(f"Evidence: {top / 'scorecard.md'}")
    return 0 if passed else 1
