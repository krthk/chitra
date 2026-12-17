"""Core-journeys check: one verdict per user journey in tests/journeys.json.

A journey fails when one of its Qt test functions failed, was skipped or no longer
exists (a renamed test must not silently drop out of the gate), when one of its QA
steps failed, or when one of its bench metrics failed its gate. Parts a profile
doesn't run (bench metrics in `pr`, Qt tests in `bench`) are reported as unchecked.
Standard library only.
"""
from __future__ import annotations

import json
import re
from pathlib import Path
import xml.etree.ElementTree as ET


def load(path: Path) -> list[dict]:
    return json.loads(path.read_text())["journeys"]


def qt_results(report_dir: Path) -> dict[str, str]:
    """{"suite::function": "pass" | "fail" | "skip"} from Qt's JUnit reports. Rows of a
    data-driven function fold into one verdict: any failure fails it, and it counts as
    skipped only if every row was skipped."""
    rows: dict[str, list[str]] = {}
    for report in sorted(report_dir.glob("*.xml")):
        suite = re.sub(r"__part\d+$", "", report.stem)
        try:
            cases = list(ET.parse(report).getroot().iter("testcase"))
        except ET.ParseError:
            # A suite that crashed mid-run leaves a truncated report.
            rows[f"{suite}::{UNREADABLE}"] = ["fail"]
            continue
        for case in cases:
            name = case.get("name", "").split("(", 1)[0]
            if case.find("failure") is not None or case.find("error") is not None:
                verdict = "fail"
            elif case.find("skipped") is not None:
                verdict = "skip"
            else:
                verdict = "pass"
            rows.setdefault(f"{suite}::{name}", []).append(verdict)
    return {key: "fail" if "fail" in v else ("skip" if all(x == "skip" for x in v) else "pass")
            for key, v in rows.items()}


UNREADABLE = "<unreadable report>"


def bench_results(compare_paths: list[Path]) -> dict:
    """bin/bench's comparisons (one per bench part that ran) ->
    {"verdicts": {metric: "ok" | "accepted" | "fail" | "skip" | ...},
     "parts": parts that ran, "metric_parts": {metric: part}}."""
    verdicts: dict[str, str] = {}
    parts: set[str] = set()
    metric_parts: dict[str, str] = {}
    for path in compare_paths:
        doc = json.loads(path.read_text())
        verdicts.update({row["metric"]: row["status"] for row in doc["rows"] if row["metric"] != "sanity"})
        parts.update(doc.get("parts") or [])
        metric_parts.update(doc.get("metric_parts") or {})
    return {"verdicts": verdicts, "parts": sorted(parts), "metric_parts": metric_parts}


def evaluate(journeys: list[dict], qt: dict | None, steps: dict | None, bench: dict | None) -> list[dict]:
    rows = []
    for journey in journeys:
        problems, unchecked = [], []
        if journey.get("qt"):
            if qt is None:
                unchecked.append("Qt tests")
            for test in journey.get("qt", []) if qt is not None else []:
                verdict = qt.get(test)
                if verdict is None and f"{test.split('::')[0]}::{UNREADABLE}" in qt:
                    problems.append(f"unreadable report for {test.split('::')[0]} (did it crash?)")
                elif verdict is None:
                    problems.append(f"missing test {test}")
                elif verdict != "pass":
                    problems.append(f"{'failed' if verdict == 'fail' else 'skipped'}: {test}")
        if journey.get("steps"):
            if steps is None:
                unchecked.append("QA steps")
            for step in journey.get("steps", []) if steps is not None else []:
                if step not in steps:
                    unchecked.append(step)
                elif steps[step] != "PASS":
                    problems.append(f"step {step}: {steps[step]}")
        if journey.get("bench"):
            if bench is None:
                unchecked.append("bench")
            for metric in journey.get("bench", []) if bench is not None else []:
                part = bench["metric_parts"].get(metric)
                if part is not None and part not in bench["parts"]:
                    unchecked.append(f"{metric} ({part} bench)")
                    continue
                verdict = bench["verdicts"].get(metric)
                if verdict is None or verdict == "skip":
                    problems.append(f"bench metric not measured: {metric}")
                elif verdict == "fail":
                    problems.append(f"bench failed: {metric}")
        rows.append({"id": journey["id"], "name": journey["name"],
                     "status": "FAIL" if problems else "PASS",
                     "detail": "; ".join(problems + ([f"not checked here: {', '.join(unchecked)}"] if unchecked else []))})
    return rows


def failed(rows: list[dict]) -> bool:
    return any(row["status"] == "FAIL" for row in rows)


def to_markdown(rows: list[dict]) -> str:
    lines = ["| Journey | Status | Detail |", "|---|---|---|"]
    lines += [f"| {r['name']} | {r['status']} | {r['detail'] or '—'} |" for r in rows]
    return "\n".join(lines)
