"""Pure logic behind bin/bench: turning probe output into metrics, and
comparing a run against bench/baseline.json. Standard library only, so CI and
the tests need nothing beyond python3.

Gating policy (see POLICY below and README "Benchmarking"):

* ``hard``     fail when the metric regresses more than ``tolerance`` (plus an
               absolute ``slack``) against the baseline, on any machine. Used for
               numbers that don't depend on CPU speed: RSS and idle wakeups.
* ``timing``   wall-clock numbers. On the machine that recorded the baseline
               (same host id) they fail like ``hard``. On any other machine (CI
               runners, another laptop) they only warn, and only past
               ``off_host_tolerance``, because a different CPU says nothing
               about a regression.
* ``absolute`` fail above a fixed ``limit`` regardless of baseline (idle CPU %, and
               the median time one album switch or sort blocks the GUI thread).
               A timing limit must sit between the healthy value on a loaded
               2-vCPU CI runner and the bug it guards against, and must use a
               median: the max of a handful of calls on a shared runner is
               preemption noise (one sort call took 225-293 ms on CI while the
               median stayed at 11-42 ms).
* ``info``     reported, never gated.

Constitution budgets (docs/product.md, "Performance constitution") are shown next to each metric
and flagged when exceeded, but never fail the run on their own: a budget that
the baseline already misses is tracked as issue work, not as a CI failure.

Startup modules: a Qt module or Qt/QML plugin that the baseline didn't load
fails the run (an optional subsystem leaked into startup). New system libraries
only warn, since they depend on how the host's packages are built.
"""

from __future__ import annotations

import hashlib
import math
import os
import platform
import re
from typing import Any

BENCH_VERSION = 1

POLICY: dict[str, dict[str, Any]] = {
    "cold_start_first_grid_ms": {"mode": "timing", "tolerance": 0.10, "slack": 25.0, "budget": 400},
    "cold_start_first_frame_ms": {"mode": "info"},
    "fling_frame_interval_p50_ms": {"mode": "info"},
    "fling_frame_interval_p95_ms": {"mode": "info"},
    "fling_frame_interval_p99_ms": {"mode": "timing", "tolerance": 0.10, "slack": 2.0, "budget": 16.7},
    "fling_frame_cost_p99_ms": {"mode": "timing", "tolerance": 0.10, "slack": 1.0},
    "fling_dropped_frames": {"mode": "timing", "tolerance": 0.10, "slack": 3.0, "budget": 0},
    "viewer_open_ms": {"mode": "info"},
    "viewer_next_p50_ms": {"mode": "timing", "tolerance": 0.10, "slack": 3.0, "budget": 50},
    "viewer_next_p95_ms": {"mode": "timing", "tolerance": 0.10, "slack": 5.0, "budget": 50},
    "viewer_prev_p50_ms": {"mode": "info", "budget": 50},
    "layout_recompute_p50_ms": {"mode": "timing", "tolerance": 0.10, "slack": 2.0, "budget": 10},
    "layout_recompute_max_ms": {"mode": "info", "budget": 10},
    "resize_to_frame_p50_ms": {"mode": "timing", "tolerance": 0.10, "slack": 3.0},
    # Wheel-spin into rows not in memory -> every visible thumbnail drawn from the disk cache.
    "scroll_thumbs_ready_p50_ms": {"mode": "info"},
    "scroll_thumbs_ready_p95_ms": {"mode": "timing", "tolerance": 0.25, "slack": 10.0},
    # Album open / back to the library -> first frame with the visible thumbnails drawn.
    "album_open_p95_ms": {"mode": "timing", "tolerance": 0.25, "slack": 10.0},
    "album_back_to_library_p95_ms": {"mode": "timing", "tolerance": 0.25, "slack": 20.0},
    # Time the GUI thread is blocked inside one album switch or album sort change. The
    # regression this guards made every call take 4-5 s at 300k (420 ms on a 66k
    # library); healthy medians are a few ms locally and 11-42 ms on CI runners.
    "album_switch_call_p50_ms": {"mode": "absolute", "limit": 250.0},
    "album_sort_call_p50_ms": {"mode": "absolute", "limit": 250.0},
    "album_switch_call_max_ms": {"mode": "info"},
    "album_sort_call_max_ms": {"mode": "info"},
    "search_latency_ms": {"mode": "info", "budget": 50},
    "rss_after_startup_mb": {"mode": "info"},
    # The slack puts the limit at 180 MB on the 152 MB baseline: what the decoded-image
    # caches hold at the measuring point swings 2-3 MB with CI runner timing.
    "rss_steady_mb": {"mode": "hard", "tolerance": 0.10, "slack": 12.5},
    "rss_anon_mb": {"mode": "info"},
    "idle_unfocused_cpu_percent": {"mode": "absolute", "limit": 0.5},
    "idle_unfocused_wakeups": {"mode": "hard", "tolerance": 0.10, "slack": 10.0},
    "idle_hidden_cpu_percent": {"mode": "absolute", "limit": 0.5},
    "idle_hidden_wakeups": {"mode": "hard", "tolerance": 0.10, "slack": 10.0},
    "gui_watchdog_stalls": {"mode": "absolute", "limit": 0, "budget": 0},
}

OFF_HOST_TOLERANCE = 0.50

# Modules Qt itself loads in some runs and not others, so they can't be gated.
# Controls/impl: its types are already registered by the always-linked
# libQt6QuickControls2Impl; whether the QML type loader also dlopens the plugin
# varied in about half of identical local runs (Qt 6.12.1).
UNSTABLE_MODULES = frozenset({
    "qml/QtQuick/Controls/impl/libqtquickcontrols2implplugin.so",
})

_SO_VERSION = re.compile(r"\.so(\.[0-9.]+)?$")


def normalize_module(path: str) -> str | None:
    """Stable name for a mapped shared object: no directories outside Qt's
    plugin/QML trees, no version suffix. Returns None for non-libraries."""
    base = path.rsplit("/", 1)[-1]
    if not _SO_VERSION.search(base):
        return None
    m = re.search(r"/qt6/((?:plugins|qml)/.+)$", path)
    name = m.group(1) if m else base
    return _SO_VERSION.sub(".so", name)


def split_modules(paths: list[str]) -> dict[str, list[str]]:
    """Group mapped libraries into Qt (modules, plugins, QML plugins) and system."""
    qt: set[str] = set()
    system: set[str] = set()
    for p in paths:
        name = normalize_module(p)
        if name is None:
            continue
        if name.startswith(("libQt6", "plugins/", "qml/")):
            qt.add(name)
        else:
            system.add(name)
    return {"qt": sorted(qt), "system": sorted(system)}


def median(values: list[float]) -> float | None:
    vals = sorted(v for v in values if v is not None)
    if not vals:
        return None
    mid = len(vals) // 2
    return vals[mid] if len(vals) % 2 else (vals[mid - 1] + vals[mid]) / 2


def _get(doc: dict[str, Any], *path: str) -> Any:
    for key in path:
        if not isinstance(doc, dict) or key not in doc:
            return None
        doc = doc[key]
    return doc


def _round(v: Any) -> Any:
    return round(v, 3) if isinstance(v, float) else v


def flatten(startup_docs: list[dict[str, Any]], full_doc: dict[str, Any] | None) -> dict[str, Any]:
    """Probe JSON (several startup runs, optionally one full run) -> flat metrics."""
    grid = [_get(d, "startup", "first_grid_frame_ms") for d in startup_docs]
    first = [_get(d, "startup", "first_frame_ms") for d in startup_docs]
    m: dict[str, Any] = {
        "cold_start_first_grid_ms": median([v for v in grid if isinstance(v, (int, float)) and v >= 0]),
        "cold_start_first_frame_ms": median([v for v in first if isinstance(v, (int, float)) and v >= 0]),
    }
    if full_doc is not None:
        f = full_doc
        m.update({
            "fling_frame_interval_p50_ms": _get(f, "fling", "frame_interval_ms", "p50"),
            "fling_frame_interval_p95_ms": _get(f, "fling", "frame_interval_ms", "p95"),
            "fling_frame_interval_p99_ms": _get(f, "fling", "frame_interval_ms", "p99"),
            "fling_frame_cost_p99_ms": _get(f, "fling", "frame_cost_ms", "p99"),
            "fling_dropped_frames": _get(f, "fling", "frames_over_1_5x_60hz"),
            "viewer_open_ms": _get(f, "viewer", "open_ms"),
            "viewer_next_p50_ms": _get(f, "viewer", "next_ms", "p50"),
            "viewer_next_p95_ms": _get(f, "viewer", "next_ms", "p95"),
            "viewer_prev_p50_ms": _get(f, "viewer", "prev_ms", "p50"),
            "layout_recompute_p50_ms": _get(f, "layout", "recompute_ms", "p50"),
            "layout_recompute_max_ms": _get(f, "layout", "recompute_ms", "max"),
            "resize_to_frame_p50_ms": _get(f, "layout", "resize_to_frame_ms", "p50"),
            "scroll_thumbs_ready_p50_ms": _get(f, "scroll", "thumbs_ready_ms", "p50"),
            "scroll_thumbs_ready_p95_ms": _get(f, "scroll", "thumbs_ready_ms", "p95"),
            "album_open_p95_ms": _get(f, "albums", "open_ms", "p95"),
            "album_back_to_library_p95_ms": _get(f, "albums", "back_to_library_ms", "p95"),
            "album_switch_call_p50_ms": _get(f, "albums", "switch_call_ms", "p50"),
            "album_sort_call_p50_ms": _get(f, "albums", "sort_call_ms", "p50"),
            "album_switch_call_max_ms": _get(f, "albums", "switch_call_ms", "max"),
            "album_sort_call_max_ms": _get(f, "albums", "sort_call_ms", "max"),
            # Search doesn't exist yet (F1.7); the slot is here so the budget shows up.
            "search_latency_ms": None,
            "rss_after_startup_mb": _get(f, "memory_mb", "after_startup", "VmRSS"),
            "rss_steady_mb": _get(f, "memory_mb", "steady", "VmRSS"),
            "rss_anon_mb": _get(f, "memory_mb", "steady", "RssAnon"),
            "idle_unfocused_cpu_percent": _get(f, "idle", "unfocused", "cpu_percent"),
            "idle_unfocused_wakeups": _get(f, "idle", "unfocused", "context_switches"),
            "idle_hidden_cpu_percent": _get(f, "idle", "hidden", "cpu_percent"),
            "idle_hidden_wakeups": _get(f, "idle", "hidden", "context_switches"),
            "gui_watchdog_stalls": (_get(f, "watchdog", "stall_count")
                                    if _get(f, "watchdog", "enabled") else None),
        })
    return {k: _round(v) for k, v in m.items()}


def sanity_failures(startup_docs: list[dict[str, Any]], full_doc: dict[str, Any] | None,
                    expected_assets: int | None, require_watchdog: bool = False) -> list[str]:
    """Problems that make a run invalid no matter what the baseline says."""
    problems: list[str] = []
    docs = list(startup_docs) + ([full_doc] if full_doc else [])
    for d in docs:
        mode = d.get("mode", "?")
        if d.get("error"):
            problems.append(f"{mode} run failed: {d['error']}")
        if d.get("child_processes"):
            problems.append(f"{mode} run started child processes (sidecar?): {d['child_processes']}")
        if expected_assets is not None and d.get("assets") != expected_assets:
            problems.append(f"{mode} run showed {d.get('assets')} assets, fixture has {expected_assets}")
        if _get(d, "startup", "visible_thumb_errors"):
            problems.append(f"{mode} run: {_get(d, 'startup', 'visible_thumb_errors')} visible thumbnails failed to load")
    if full_doc is not None and _get(full_doc, "viewer", "errors"):
        problems.append(f"viewer: {_get(full_doc, 'viewer', 'errors')} steps failed to show the display image")
    if full_doc is not None:
        if _get(full_doc, "scroll", "timeouts"):
            problems.append(f"scroll: {_get(full_doc, 'scroll', 'timeouts')} samples never drew every visible thumbnail")
        if "albums" in full_doc and not _get(full_doc, "albums", "albums"):
            problems.append("albums: the library has no albums, so album open and sort were not measured")
        if _get(full_doc, "albums", "timeouts"):
            problems.append(f"albums: {_get(full_doc, 'albums', 'timeouts')} album switches never drew their thumbnails")
    if full_doc is not None:
        wd = full_doc.get("watchdog") or {}
        if require_watchdog and not wd.get("enabled"):
            problems.append("full run: GUI-thread watchdog is not enabled (requires a Debug build)")
        if wd.get("enabled") and (wd.get("stall_count") or 0) > 0:
            stalls = wd.get("stalls") or []
            stages = sorted({str(s.get("stage", "?")) for s in stalls}) or ["unknown"]
            max_ms = max((float(s.get("elapsed_ms") or 0.0) for s in stalls), default=0.0)
            problems.append(
                f"full run: GUI-thread watchdog detected {wd['stall_count']} stall(s) > "
                f"{wd.get('threshold_ms', 16)} ms (max {max_ms:.1f} ms in {', '.join(stages)})"
            )
    return problems


def host_info() -> dict[str, Any]:
    cpu = platform.processor() or ""
    try:
        with open("/proc/cpuinfo", encoding="utf-8") as f:
            for line in f:
                if line.startswith("model name"):
                    cpu = line.split(":", 1)[1].strip()
                    break
    except OSError:
        pass
    cpus = len(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity") else (os.cpu_count() or 0)
    ident = hashlib.sha256(f"{cpu}|{cpus}".encode()).hexdigest()[:12]
    return {"id": ident, "cpu": cpu, "cpus": cpus, "kernel": platform.release()}


def compare(current: dict[str, Any], baseline: dict[str, Any]) -> dict[str, Any]:
    """Compare two bench documents. Returns {"failed": bool, "rows": [...], "notes": [...]}."""
    same_host = _get(current, "host", "id") is not None and _get(current, "host", "id") == _get(baseline, "host", "id")
    rows: list[dict[str, Any]] = []
    notes: list[str] = []
    if not same_host:
        notes.append("different host than the baseline: timing metrics are advisory "
                     f"(warn past +{int(OFF_HOST_TOLERANCE * 100)}%), memory/idle/modules still gate")

    load = _get(current, "environment", "loadavg_start")
    cpus = _get(current, "host", "cpus")
    if load and cpus and max(load[0], (_get(current, "environment", "loadavg_end") or [0])[0]) > cpus / 2:
        notes.append(f"machine was loaded (load average {load[0]} on {cpus} CPUs): timing results are noisy")

    cur_m = current.get("metrics", {})
    base_m = baseline.get("metrics", {})
    for name, pol in POLICY.items():
        if name not in cur_m and name not in base_m:
            continue
        cur = cur_m.get(name)
        base = base_m.get(name)
        row = {"metric": name, "baseline": base, "current": cur, "mode": pol["mode"],
               "budget": pol.get("budget"), "status": "ok", "detail": ""}
        mode = pol["mode"]
        if cur is None:
            row["status"] = "skip"
            row["detail"] = "not measured"
        elif mode == "absolute":
            if cur > pol["limit"]:
                row["status"] = "fail"
                row["detail"] = f"above limit {pol['limit']}"
        elif mode in ("hard", "timing") and base is not None:
            strict = mode == "hard" or same_host
            tol = pol["tolerance"] if strict else OFF_HOST_TOLERANCE
            allowed = base * (1 + tol) + pol.get("slack", 0.0)
            change = (cur - base) / base * 100 if base else (math.inf if cur > 0 else 0.0)
            row["detail"] = f"{change:+.1f}%" if math.isfinite(change) else ""
            if cur > allowed:
                row["status"] = "fail" if strict else "warn"
                row["detail"] += f" (allowed <= {allowed:.3g})"
        elif mode in ("hard", "timing"):
            row["status"] = "new"
            row["detail"] = "no baseline value"
        budget = pol.get("budget")
        if cur is not None and budget is not None and cur > budget:
            row["detail"] = (row["detail"] + " " if row["detail"] else "") + f"OVER BUDGET ({budget})"
        rows.append(row)

    # Module sets are only comparable on the same platform plugin.
    cur_env = _get(current, "environment", "platform")
    base_env = _get(baseline, "environment", "platform")
    cur_mods = current.get("startup_modules") or {}
    base_mods = baseline.get("startup_modules") or {}
    if cur_mods and base_mods and cur_env == base_env:
        for group, status in (("qt", "fail"), ("system", "warn")):
            cur_set = set(cur_mods.get(group, [])) - UNSTABLE_MODULES
            base_set = set(base_mods.get(group, [])) - UNSTABLE_MODULES
            added = sorted(cur_set - base_set)
            removed = sorted(base_set - cur_set)
            rows.append({
                "metric": f"startup_modules.{group}", "baseline": len(base_set),
                "current": len(cur_set), "mode": "hard" if group == "qt" else "info",
                "budget": None, "status": status if added else "ok",
                "detail": "; ".join(filter(None, [
                    f"new: {', '.join(added)}" if added else "",
                    f"gone: {', '.join(removed)}" if removed else "",
                ])),
            })
    elif cur_mods and base_mods:
        notes.append(f"startup modules not compared: platform {cur_env} vs baseline {base_env}")

    for problem in current.get("sanity_failures", []):
        rows.append({"metric": "sanity", "baseline": None, "current": None, "mode": "hard",
                     "budget": None, "status": "fail", "detail": problem})

    return {"failed": any(r["status"] == "fail" for r in rows), "rows": rows, "notes": notes}


def _fmt(v: Any) -> str:
    if v is None:
        return "-"
    if isinstance(v, float):
        return f"{v:.3g}" if abs(v) < 100 else f"{v:.0f}"
    return str(v)


def format_comparison(result: dict[str, Any]) -> str:
    lines = [f"{'metric':32} {'baseline':>9} {'current':>9}  {'status':6} detail"]
    for r in result["rows"]:
        lines.append(f"{r['metric']:32} {_fmt(r['baseline']):>9} {_fmt(r['current']):>9}  "
                     f"{r['status'].upper():6} {r['detail']}".rstrip())
    lines.extend(f"note: {n}" for n in result["notes"])
    lines.append("RESULT: " + ("FAIL" if result["failed"] else "PASS"))
    return "\n".join(lines)
