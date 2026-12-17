#!/usr/bin/env python3
"""Cumulative performance drift on master (#58): after a push to master, the bench
jobs compare it with the perf anchor (the newest `v*` or `perf-anchor/*` tag) in
"drift" mode. When any metric drifted past +10%, open or update one `perf-debt`
issue per anchor, listing the drifted metrics and every Perf-Accepted reason
recorded on master since the anchor (squash merges carry the PR body).

  qa_perf_debt.py --repo OWNER/NAME --head SHA EVIDENCE_DIR [--dry-run]

EVIDENCE_DIR holds the bench jobs' artifacts (bench.json + bench-compare.json,
found recursively). An update rewrites only the delimited CI-owned block of the
issue body and never its title, Type or labels; a body without the block gets it appended.
--dry-run prints the issue instead of calling the API.
Standard library only.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import urllib.parse
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "bench"))
import benchlib  # noqa: E402

LABEL = "perf-debt"


def load_evidence(evidence: Path) -> tuple[str | None, list[dict]]:
    """(anchor sha, drifted rows) from every bench part found under evidence."""
    anchor, rows = None, []
    for compare in sorted(evidence.rglob("bench-compare.json")):
        doc = json.loads(compare.read_text())
        bench = compare.with_name("bench.json")
        if doc.get("mode") != "drift" or not bench.is_file():
            continue
        anchor = anchor or benchlib._get(json.loads(bench.read_text()), "base", "label")
        rows += benchlib.drift_rows(doc)
    return anchor, rows


def commits_since(anchor: str, head: str) -> list[dict[str, str]]:
    raw = subprocess.check_output(["git", "log", "--format=%H%x1f%B%x00", f"{anchor}..{head}"], cwd=ROOT, text=True)
    out = []
    for record in raw.split("\0"):
        if "\x1f" in record:
            sha, message = record.strip("\n").split("\x1f", 1)
            out.append({"sha": sha, "message": message.strip()})
    return out


def api(method: str, url: str, token: str, payload: dict | None = None):
    request = urllib.request.Request(url, method=method, data=json.dumps(payload).encode() if payload else None,
                                     headers={"Accept": "application/vnd.github+json",
                                              "Authorization": f"Bearer {token}"})
    with urllib.request.urlopen(request, timeout=30) as response:
        return json.load(response)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("evidence", type=Path)
    ap.add_argument("--repo", required=True)
    ap.add_argument("--head", required=True)
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()

    anchor, rows = load_evidence(args.evidence)
    if anchor is None:
        print("perf-debt: no drift-mode bench results in the evidence; nothing to do")
        return 0
    anchor = subprocess.check_output(["git", "rev-parse", f"{anchor}^{{commit}}"], cwd=ROOT, text=True).strip()
    if not rows:
        print(f"perf-debt: no metric drifted past +{benchlib.DRIFT_THRESHOLD_PCT:g}% since {anchor[:12]}")
        return 0
    issue = benchlib.perf_debt_issue(anchor, args.head, rows, commits_since(anchor, args.head))
    if args.dry_run:
        print(f"# {issue['title']}\n\n{issue['body']}")
        return 0

    token = os.environ["GITHUB_TOKEN"]
    base = f"{os.environ.get('GITHUB_API_URL', 'https://api.github.com')}/repos/{args.repo}"
    # Match on the anchor, not the exact title: triage may have reworded the title.
    query = urllib.parse.urlencode({"labels": LABEL, "state": "open", "per_page": 100})
    existing = next((i for i in api("GET", f"{base}/issues?{query}", token) if anchor[:12] in i["title"]), None)
    if existing:
        # Only the body, and only the CI-owned block of it: triage text, Type and labels are the humans'.
        body = benchlib.merge_perf_debt_body(existing.get("body") or "", issue["body"])
        api("PATCH", f"{base}/issues/{existing['number']}", token, {"body": body})
        print(f"perf-debt: updated #{existing['number']}")
    else:
        created = api("POST", f"{base}/issues", token, {**issue, "type": "Task", "labels": [LABEL, "P2", "size:S"]})
        print(f"perf-debt: opened #{created['number']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
