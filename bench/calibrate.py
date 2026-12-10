#!/usr/bin/env python3
"""Per-metric noise from A/A bench runs (one commit compared with itself on CI, #58).

  bench/calibrate.py EVIDENCE_DIR [--out bench/noise.json] [--rounds N]

EVIDENCE_DIR holds the calibration jobs' artifacts; every bench.json under it is
re-compared (with no noise, so nothing is hidden) and the changes are summarised.
--rounds N recomputes each comparison from the first N alternating rounds only,
to see what fewer rounds would have given from the same runs. Prints a Markdown
table; --out writes the noise file the gate reads. Standard library only.
"""
from __future__ import annotations

import argparse
import copy
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import benchlib  # noqa: E402

ROUND_METRICS_FROM_FULL = set(benchlib.full_metrics({}))


def truncate(doc: dict, rounds: int) -> dict:
    """Keep the first `rounds` base/head pairs of the full-scenario samples."""
    doc = copy.deepcopy(doc)
    for metric, sides in doc.get("samples", {}).items():
        if metric in ROUND_METRICS_FROM_FULL:
            for side in ("base", "head"):
                sides[side] = sides[side][:rounds]
    return doc


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("evidence", type=Path)
    ap.add_argument("--out", type=Path)
    ap.add_argument("--rounds", type=int)
    args = ap.parse_args()
    compares, seconds = [], []
    for path in sorted(args.evidence.rglob("bench.json")):
        doc = json.loads(path.read_text())
        if "base" not in doc:
            continue
        if args.rounds:
            doc = truncate(doc, args.rounds)
        compares.append(benchlib.compare(doc, {}, {}, "pr"))
        seconds.append(doc["environment"].get("seconds"))
    noise = benchlib.calibrate(compares)
    noise["source"] = "A/A runs on CI (bench/calibrate.py)"
    if args.out:
        args.out.write_text(json.dumps(noise, indent=2) + "\n")
    print(f"{noise['runs']} A/A comparisons; {noise['failed_runs']} would fail at the policy floors alone; "
          f"bench seconds {sorted(s for s in seconds if s)}\n")
    print(benchlib.format_noise(noise))
    return 0


if __name__ == "__main__":
    sys.exit(main())
