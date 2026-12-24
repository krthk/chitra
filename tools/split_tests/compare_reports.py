#!/usr/bin/env python3
"""Parity of two test runs: the same functions and data rows, each as often, with the same
results, per suite. Arguments are two directories of Qt's JUnit reports (build/test-reports,
or a copy of it) from before and after the split:

    python3 tools/split_tests/compare_reports.py BEFORE AFTER

initTestCase and cleanupTestCase run once per process, so their number changes; they are only
checked for failures. Standard library only.
"""
from __future__ import annotations

import re
import sys
import xml.etree.ElementTree as ET
from collections import Counter
from pathlib import Path

SUITES = ("chitra_tests", "chitra_ui_tests", "chitra_ui_tests_hidpi")
FIXTURE = ("initTestCase", "cleanupTestCase")


def read(directory: Path) -> tuple[dict[str, Counter], list[str]]:
    runs = {suite: Counter() for suite in SUITES}
    broken: list[str] = []
    for report in sorted(directory.glob("*.xml")):
        suite = re.sub(r"__\w+$", "", report.stem)
        if suite not in runs:
            continue  # the other suites are untouched
        for case in ET.parse(report).getroot().iter("testcase"):
            name = case.get("name", "")
            failed = case.find("failure") is not None or case.find("error") is not None
            verdict = "FAIL" if failed else "skip" if case.find("skipped") is not None else "pass"
            if name.split("(")[0] in FIXTURE:
                if failed:
                    broken.append(f"{report.name}: {name} failed")
            else:
                runs[suite][(name, verdict)] += 1
    return runs, broken


def main(argv: list[str]) -> int:
    before, broken_before = read(Path(argv[0]))
    after, broken_after = read(Path(argv[1]))
    same = not broken_before and not broken_after
    for line in broken_before + broken_after:
        print(line)
    for suite in SUITES:
        a, b = before[suite], after[suite]
        results = Counter(verdict for (_, verdict), n in b.items() for _ in range(n))
        functions = len({name.split("(")[0] for name, _ in b})
        print(f"{suite}: before {sum(a.values())}, after {sum(b.values())} rows "
              f"({functions} functions; {dict(results)})")
        if not a or not b:
            print("  no reports")
            same = False
        for label, difference in (("only before", a - b), ("only after", b - a)):
            for (name, verdict), count in sorted(difference.items()):
                print(f"  {label}: {name} {verdict} x{count}")
                same = False
        for (name, verdict), count in sorted(b.items()):
            if count > 1:
                print(f"  ran {count} times after: {name}")
                same = False
            if verdict == "FAIL":
                print(f"  failed after: {name}")
                same = False
    print("PARITY" if same else "DIFFERENT")
    return 0 if same else 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
