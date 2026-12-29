#!/usr/bin/env python3
"""Which QA jobs a pull request can affect. Standard library only.

  qa_scope.py PROFILE [--context FILE]     append unchanged=true|false and key=... to
                                           $GITHUB_OUTPUT, and say why on stdout

A job is redundant when nothing it reads differs from the base branch, or from an
earlier run of the same PR that passed. Both compare a fingerprint of the tracked files
the job can read, so anything not explicitly listed here as irrelevant runs the job.
test.yml uses this for pull requests only: every push to master runs in full.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "bench"), str(ROOT / "scripts")]
import benchlib  # noqa: E402
import qa_bench_base  # noqa: E402

PROFILES = ("pr", "sanitizer", "bench-runtime", "bench-static")


def is_doc(path: str) -> bool:
    """Files no build, test or install step reads. Before adding one, delete it from a
    clone and run ./bin/test there."""
    return (path.startswith(("docs/", ".agents/", ".github/ISSUE_TEMPLATE/"))
            or path in (".github/pull_request_template.md", ".github/copilot-instructions.md")
            # THIRD_PARTY_NOTICES.md is installed with the app and checked by installed-smoke.
            or ("/" not in path and path.endswith(".md") and path != "THIRD_PARTY_NOTICES.md"))


DEV_ONLY_SCRIPTS = frozenset({"bin/build", "bin/land", "bin/test"})
# Workflows that test.yml's QA profiles never read (release.yml is read by test_qa_publication.py in pr).
UNRELATED_WORKFLOWS = frozenset({
    ".github/workflows/ci-image.yml",
    ".github/workflows/nightly.yml",
    ".github/workflows/security.yml",
})


def affects(path: str, profile: str) -> bool:
    if is_doc(path) or path in UNRELATED_WORKFLOWS:
        return False
    if profile == "sanitizer":
        # Pure-Python test suites, dev helper scripts, and packaging never run under ASan/UBSan.
        # bench/tests/bench_tests.cpp is a C++ suite, and sync/src + share/index
        # feed instrumented C++ tests, so exclude only pure-Python test files here.
        return not (
            path in DEV_ONLY_SCRIPTS
            or path == ".github/workflows/release.yml"
            or path.startswith(("sync/tests/", "packaging/"))
            or (path.startswith("bench/tests/") and path.endswith(".py"))
            or re.fullmatch(r"tests/test_(?:qa[^/]*|land|install)\.py", path)
        )
    if profile.startswith("bench"):
        # The bench runs the app without the sidecar, and builds no test or dev wrapper.
        return not (
            path in DEV_ONLY_SCRIPTS
            or path == ".github/workflows/release.yml"
            or path.startswith(("sync/", "packaging/"))
            or re.fullmatch(r"tests/[^/]+\.(cpp|h|py)", path)
        )
    return True


def inputs(root: Path, rev: str, profile: str) -> dict[str, str]:
    """{path: "mode type blob"} of the tracked files that can change the profile's result."""
    out = subprocess.check_output(["git", "ls-tree", "-r", "-z", "--full-tree", rev], cwd=root, text=True)
    entries = (line.split("\t", 1) for line in out.split("\0") if line)
    return {path: meta for meta, path in entries if affects(path, profile)}


def fingerprint(files: dict[str, str], *extra: str) -> str:
    return hashlib.sha256(json.dumps([sorted(files.items()), *extra]).encode()).hexdigest()[:32]


def acceptance(context: dict) -> str:
    """What the bench verdict takes from the PR itself: editing it must run the bench again."""
    accepted = benchlib.parse_perf_accepted(context.get("body") or "", *(context.get("commit_messages") or []))
    return json.dumps([accepted, benchlib.APPROVAL_LABEL in (context.get("labels") or [])], sort_keys=True)


def scope(root: Path, profile: str, env: dict[str, str], context: dict) -> dict:
    """{"unchanged", "key", "changed", ...} for HEAD against its base."""
    base = qa_bench_base.resolve(root, env)["sha"]
    head_files, base_files = inputs(root, "HEAD", profile), inputs(root, base, profile)
    changed = sorted(p for p in head_files.keys() | base_files.keys() if head_files.get(p) != base_files.get(p))
    is_bench = profile.startswith("bench")
    base_fp = fingerprint(base_files) if is_bench else ""
    acc = acceptance(context) if is_bench else ""
    extra = [base_fp, acc] if is_bench else []
    # Only master is known to be tested in full. A stacked PR's base is not, and GitHub can
    # retarget the PR to master without running CI again.
    on_master = env.get("GITHUB_BASE_REF") in ("master", "main")
    out = {"unchanged": on_master and not changed, "changed": changed,
           "key": f"qa-green-{profile}-{fingerprint(head_files, *extra)}"}
    if is_bench:
        out["raw_key"] = f"qa-bench-raw-{profile}-{fingerprint(head_files, base_fp)}"
        out["acceptance_hash"] = hashlib.sha256(acc.encode()).hexdigest()[:16]
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("profile", choices=PROFILES)
    ap.add_argument("--context", type=Path, help="qa_bench_base.py context output (bench profiles)")
    ap.add_argument("--prefix", default="", help="prefix for keys written to $GITHUB_OUTPUT")
    args = ap.parse_args()
    if args.profile.startswith("bench") and not args.context:
        ap.error("bench profiles need --context")
    result = scope(ROOT, args.profile, dict(os.environ),
                   json.loads(args.context.read_text()) if args.context else {})
    changed = result["changed"]
    print(f"{len(changed)} changed files can affect {args.profile}: "
          + ", ".join(changed[:10]) + (", ..." if len(changed) > 10 else ""))
    if os.environ.get("GITHUB_OUTPUT"):
        p = args.prefix
        with open(os.environ["GITHUB_OUTPUT"], "a") as out:
            out.write(f"{p}unchanged={str(result['unchanged']).lower()}\n{p}key={result['key']}\n")
            if "raw_key" in result:
                out.write(f"{p}raw_key={result['raw_key']}\n{p}acceptance_hash={result['acceptance_hash']}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
