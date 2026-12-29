#!/usr/bin/env python3
"""The other side of the bench comparison (#58): which commit a run is compared
with, its binaries, and the pull request's Perf-Accepted context. Standard library only.

  qa_bench_base.py resolve                 print "<sha> <mode>" (CI writes it to GITHUB_OUTPUT)
  qa_bench_base.py build --base SHA ...    binaries of SHA, from the CI cache or built here
  qa_bench_base.py context --base SHA --out FILE
                                           PR body, labels and commit messages since SHA
  qa_bench_base.py store --build DIR --sha SHA --build-root R
                                           keep a build's binaries for later runs (CI caches
                                           them on pushes to master, for the PRs based there)

Which base:
  CHITRA_BENCH_BASE set     that commit (e.g. HEAD for an A/A calibration run)
  push to master on CI      the newest perf anchor (a `v*` or `perf-anchor/*` tag
                            in master's history), mode "drift"; without one, the first
                            first-parent commit introducing bench/noise.json
  pull request / local      merge-base of HEAD and origin/master (CI checks out the
                            PR merged into master, so that is master's tip), or
                            if that commit's migrations clash, the newest one before
                            it whose don't: no catalog opens in a build of the other

The base is built from `git archive` into <build-root>/bench-base/src, at the same
relative depth as the head build, so ccache's base_dir turns both builds' paths into
the same relative paths and unchanged files are cache hits.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import urllib.request

BINARIES = ("chitra", "chitra_bench_fixture", "chitra_bench_hotpaths")
ANCHOR_PATTERNS = ("v*", "perf-anchor/*")


def git(root: Path, *args: str) -> str:
    return subprocess.check_output(["git", *args], cwd=root, text=True).strip()


def _try_git(root: Path, *args: str) -> str | None:
    out = subprocess.run(["git", *args], cwd=root, text=True, capture_output=True)
    return out.stdout.strip() if out.returncode == 0 else None


def latest_anchor(root: Path, rev: str = "HEAD") -> str | None:
    """The newest perf anchor tag reachable from rev, by commit date."""
    tags = []
    for pattern in ANCHOR_PATTERNS:
        out = _try_git(root, "tag", "--merged", rev, "--list", pattern,
                       "--format=%(creatordate:unix) %(refname:short)")
        tags += [line.split(" ", 1) for line in (out or "").splitlines() if line]
    if not tags:
        return None
    return max(tags, key=lambda t: int(t[0]))[1]


def migrations_clash(root: Path, sha: str) -> bool:
    """Whether sha's catalog migrations have a gap, duplicate, or stale LATEST marker, as after two
    pull requests that took the same number (#792). chitra-sync refuses them (schema.load_migrations),
    so such a build can't make the bench's catalog, and the pull request that repairs it would have
    nothing to compare with."""
    names = (_try_git(root, "ls-tree", "--name-only", sha, "share/migrations/") or "").splitlines()
    sql = sorted(Path(n).name for n in names if re.fullmatch(r"\d{3}_\w+\.sql", Path(n).name))
    numbers = [int(n[:3]) for n in sql]
    if numbers and numbers != list(range(numbers[0], numbers[0] + len(numbers))):
        return True
    if "share/migrations/LATEST" in names:
        out = subprocess.run(["git", "show", f"{sha}:share/migrations/LATEST"], cwd=root, capture_output=True)
        if out.returncode != 0:
            return True
        try:
            latest = out.stdout.decode("utf-8").strip()
        except UnicodeDecodeError:
            return True
        if not sql or latest != sql[-1]:
            return True
    return False


def before_a_clash(root: Path, base: str, upstream: str) -> dict[str, str]:
    reason = f"merge-base with {upstream}"
    if migrations_clash(root, base):
        for sha in git(root, "rev-list", "--first-parent", "--max-count=50", base).splitlines():
            if not migrations_clash(root, sha):
                return {"sha": sha, "mode": "pr", "reason": f"{reason} is {base[:12]}, whose migrations clash; this is before it"}
    return {"sha": base, "mode": "pr", "reason": reason}


def resolve(root: Path, env: dict[str, str]) -> dict[str, str]:
    """{"sha", "mode", "reason"} for this run."""
    if env.get("CHITRA_BENCH_BASE"):
        sha = git(root, "rev-parse", f"{env['CHITRA_BENCH_BASE']}^{{commit}}")
        return {"sha": sha, "mode": env.get("CHITRA_BENCH_MODE", "pr"), "reason": "CHITRA_BENCH_BASE"}
    if env.get("GITHUB_EVENT_NAME") in ("push", "schedule", "workflow_dispatch"):
        anchor = latest_anchor(root)
        if anchor:
            return {"sha": git(root, "rev-parse", f"{anchor}^{{commit}}"), "mode": "drift",
                    "reason": f"perf anchor {anchor}"}
        # Bootstrap with the landed harness, not its pre-feature parent (which has
        # no structural metrics). First-parent history identifies the actual squash
        # or merge commit on master, even after the feature branch is deleted.
        introduced = git(root, "log", "--first-parent", "--diff-filter=A", "--format=%H",
                         "HEAD", "--", "bench/noise.json").splitlines()
        if introduced:
            return {"sha": introduced[-1], "mode": "drift", "reason": "initial calibrated harness on master"}
        return {"sha": git(root, "rev-parse", "HEAD^"), "mode": "drift",
                "reason": "no perf anchor tag yet: compared with the parent"}
    # A pull request into another branch (a stacked PR) compares with that branch.
    if env.get("GITHUB_BASE_REF"):
        upstream = f"origin/{env['GITHUB_BASE_REF']}"
        base = _try_git(root, "merge-base", "HEAD", upstream)
        if base:
            return before_a_clash(root, base, upstream)
    for upstream in ("origin/master", "master", "origin/main", "main"):
        base = _try_git(root, "merge-base", "HEAD", upstream)
        if base:
            return before_a_clash(root, base, upstream)
    raise SystemExit("bench: no master to compare with (fetch origin/master or set CHITRA_BENCH_BASE)")


def binaries_dir(build_root: Path, sha: str) -> Path:
    return build_root / "bench-base" / "bin" / sha


def has_binaries(path: Path, sha: str) -> bool:
    stamp = path / "commit.txt"
    return (stamp.is_file() and stamp.read_text().strip() == sha
            and all((path / b).is_file() for b in BINARIES[:2]))


def store_binaries(build: Path, dest: Path, sha: str) -> None:
    """Copy a build's bench binaries where the CI cache (or a later local run) finds them."""
    tmp = dest.with_name(dest.name + ".tmp")
    shutil.rmtree(tmp, ignore_errors=True)
    tmp.mkdir(parents=True)
    for name in BINARIES:
        if (build / name).is_file():
            shutil.copy2(build / name, tmp / name)
    (tmp / "commit.txt").write_text(sha + "\n")
    shutil.rmtree(dest, ignore_errors=True)
    tmp.rename(dest)


def prune(bin_root: Path, keep: Path, limit: int = 3) -> None:
    others = sorted((p for p in bin_root.iterdir() if p.is_dir() and p != keep),
                    key=lambda p: p.stat().st_mtime, reverse=True)
    for stale in others[limit - 1:]:
        shutil.rmtree(stale, ignore_errors=True)


def build(root: Path, sha: str, build_root: Path, head_build: Path, jobs: int, cmake_extra: list[str]) -> Path:
    dest = binaries_dir(build_root, sha)
    if has_binaries(dest, sha):
        print(f"base {sha[:12]}: reusing binaries in {dest}", flush=True)
        return dest
    src = build_root / "bench-base" / "src"
    shutil.rmtree(src, ignore_errors=True)
    src.mkdir(parents=True)
    archive = subprocess.Popen(["git", "archive", "--format=tar", sha], cwd=root, stdout=subprocess.PIPE)
    subprocess.run(["tar", "-x", "-C", str(src)], stdin=archive.stdout, check=True)
    if archive.wait():
        raise SystemExit(f"git archive {sha} failed")
    # Same depth below its source as the head build below the checkout (see module doc).
    head_build = head_build.resolve()
    base_build = src / (head_build.relative_to(root) if head_build.is_relative_to(root) else "build-bench")
    print(f"base {sha[:12]}: building in {base_build}", flush=True)
    generator = "Ninja" if shutil.which("ninja") else "Unix Makefiles"
    cache = base_build / "CMakeCache.txt"
    if cache.is_file() and f"CMAKE_GENERATOR:INTERNAL={generator}\n" not in cache.read_text():
        shutil.rmtree(base_build)
    subprocess.run(["cmake", "-S", str(src), "-B", str(base_build), "-G", generator,
                    "-DCMAKE_BUILD_TYPE=Release", *cmake_extra],
                   check=True)
    targets = ["chitra", "chitra_bench_fixture"]
    if "chitra_bench_hotpaths" in (src / "CMakeLists.txt").read_text():
        targets.append("chitra_bench_hotpaths")
    subprocess.run(["cmake", "--build", str(base_build), "--target", *targets, f"-j{jobs}"], check=True)
    store_binaries(base_build, dest, sha)
    prune(dest.parent, dest)
    return dest


def _github_pr(env: dict[str, str]) -> dict | None:
    """The pull request as it is now (not as the triggering event saw it), so
    re-running a job after editing the PR body picks up a new Perf-Accepted line."""
    event_path = env.get("GITHUB_EVENT_PATH")
    if not event_path or not Path(event_path).is_file():
        return None
    number = (json.loads(Path(event_path).read_text()).get("pull_request") or {}).get("number")
    if not number:
        return None
    request = urllib.request.Request(
        f"{env.get('GITHUB_API_URL', 'https://api.github.com')}/repos/{env['GITHUB_REPOSITORY']}/pulls/{number}",
        headers={"Accept": "application/vnd.github+json", "Authorization": f"Bearer {env['GITHUB_TOKEN']}"})
    with urllib.request.urlopen(request, timeout=30) as response:
        pr = json.load(response)
    return {"number": number, "body": pr.get("body") or "", "labels": [l["name"] for l in pr.get("labels", [])]}


def _local_pr(root: Path) -> dict | None:
    if not shutil.which("gh"):
        return None
    out = subprocess.run(["gh", "pr", "view", "--json", "number,body,labels"], cwd=root,
                         capture_output=True, text=True)
    if out.returncode:
        return None
    pr = json.loads(out.stdout)
    return {"number": pr["number"], "body": pr.get("body") or "", "labels": [l["name"] for l in pr.get("labels", [])]}


def context(root: Path, base: str, env: dict[str, str]) -> dict:
    """Perf-Accepted sources: the PR body and labels (GitHub API on CI, `gh` locally)
    and the messages of the commits since the base (trailers work without a PR)."""
    if env.get("GITHUB_ACTIONS") and env.get("GITHUB_TOKEN"):
        pr = _github_pr(env)
    else:
        pr = _local_pr(root)
    raw = git(root, "log", "--format=%B%x00", f"{base}..HEAD")
    messages = [m.strip() for m in raw.split("\0") if m.strip()]
    return {"base": base, "pr": (pr or {}).get("number"), "body": (pr or {}).get("body", ""),
            "labels": (pr or {}).get("labels", []), "commit_messages": messages}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("resolve")
    b = sub.add_parser("build")
    b.add_argument("--base", required=True)
    b.add_argument("--build-root", type=Path, required=True)
    b.add_argument("--head-build", type=Path, required=True)
    b.add_argument("--jobs", type=int, default=os.cpu_count() or 2)
    b.add_argument("cmake_extra", nargs="*", help="extra configure arguments (after --)")
    st = sub.add_parser("store")
    st.add_argument("--build", type=Path, required=True)
    st.add_argument("--sha", required=True)
    st.add_argument("--build-root", type=Path, required=True)
    c = sub.add_parser("context")
    c.add_argument("--base", required=True)
    c.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()
    root = Path(__file__).resolve().parents[1]
    if args.cmd == "resolve":
        r = resolve(root, dict(os.environ))
        print(f"{r['sha']} {r['mode']} {r['reason']}")
    elif args.cmd == "store":
        dest = binaries_dir(args.build_root.resolve(), args.sha)
        store_binaries(args.build.resolve(), dest, args.sha)
        print(dest)
    elif args.cmd == "build":
        build(root, args.base, args.build_root.resolve(), args.head_build, args.jobs, args.cmake_extra)
    else:
        args.out.write_text(json.dumps(context(root, args.base, dict(os.environ)), indent=2) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
