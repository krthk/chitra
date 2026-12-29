"""Pure logic behind bin/bench: probe output -> metrics, and the base-vs-head
comparison that gates pull requests (issue #58). Standard library only, so CI and
the tests need nothing beyond python3.

A pull request is measured against its base (the merge-base) on the same machine,
in the same job: bin/bench runs the base and head builds in alternating order
(base, head, head, base, ...) and this module compares the medians. There is no
recorded baseline from any particular machine.

Each metric has a class, gated by how noisy it is (see CLASSES and POLICY). The
thresholds are max(policy floor, 4 x the noise measured by running a commit
against itself on CI, bench/noise.json):

* ``count``         QObjects created and SQL statements run per stage. Any increase
                    above the noise gates only when the head samples all exceed
                    the observed base range; overlapping increases are reported.
* ``instructions``  callgrind instruction counts of hot paths; ``size``: binary size.
* ``memory``        RSS.
* ``time``          wall-clock. Gates only when calibration can distinguish the
                    target slowdown at the calibrated repetition count. Otherwise
                    explicitly reported; consistency alone cannot establish sensitivity.
* ``absolute``      a fixed limit on the head alone (idle CPU and wakeups, watchdog, freed memory
                    malloc holds); every head run must report it.
* ``info``          reported, never gated.

A regression lands in one of two bands. In the warn band it fails unless the pull
request carries ``Perf-Accepted: <metric> +N%, <reason>`` with N at least the
measured change. Past the fail threshold it also needs the ``perf-approved`` label,
which only the owner applies. ``limit`` checks and sanity failures can't be accepted.

Constitution budgets (docs/product.md) are shown next to a metric and flagged when
exceeded, but never fail a run on their own.
"""

from __future__ import annotations

import hashlib
import math
import os
import platform
import re
import statistics
import struct
from typing import Any

BENCH_VERSION = 2

# Policy floors per class, in percent. The noise can only raise them.
CLASSES: dict[str, dict[str, float]] = {
    "count": {"warn": 0.0, "fail": 10.0},
    "instructions": {"warn": 0.5, "fail": 2.0},
    "size": {"warn": 0.5, "fail": 2.0},
    "memory": {"warn": 1.0, "fail": 5.0},
    "time": {"fail": 20.0},
}
NOISE_FACTOR = 4.0
TIMING_TARGET_PCT = 20.0
CALIBRATED_ROUNDS = 3
DRIFT_THRESHOLD_PCT = 10.0
APPROVAL_LABEL = "perf-approved"

# part: which CI job measures it. runtime = alternating base/head app runs;
# static = callgrind, binary size, and the head-only idle run.
POLICY: dict[str, dict[str, Any]] = {
    "cold_start_first_grid_ms": {"class": "time", "part": "runtime", "budget": 400},
    "cold_start_first_frame_ms": {"class": "info", "part": "runtime"},
    "fling_frame_interval_p50_ms": {"class": "info", "part": "runtime"},
    "fling_frame_interval_p95_ms": {"class": "info", "part": "runtime"},
    "fling_frame_interval_p99_ms": {"class": "time", "part": "runtime", "budget": 16.7},
    "fling_frame_cost_p99_ms": {"class": "time", "part": "runtime"},
    "fling_dropped_frames": {"class": "info", "part": "runtime", "budget": 0},
    "viewer_open_ms": {"class": "info", "part": "runtime"},
    "viewer_next_p50_ms": {"class": "time", "part": "runtime", "budget": 50},
    "viewer_next_p95_ms": {"class": "time", "part": "runtime", "budget": 50},
    "viewer_prev_p50_ms": {"class": "info", "part": "runtime", "budget": 50},
    "layout_recompute_p50_ms": {"class": "time", "part": "runtime", "budget": 10},
    "layout_recompute_max_ms": {"class": "info", "part": "runtime", "budget": 10},
    "resize_to_frame_p50_ms": {"class": "time", "part": "runtime"},
    # Wheel-spin into rows not in memory -> every visible thumbnail drawn from the disk cache.
    "scroll_thumbs_ready_p50_ms": {"class": "info", "part": "runtime"},
    "scroll_thumbs_ready_p95_ms": {"class": "time", "part": "runtime"},
    # Album open / back to the library -> first frame with the visible thumbnails drawn.
    "album_open_p95_ms": {"class": "time", "part": "runtime"},
    "album_back_to_library_p95_ms": {"class": "time", "part": "runtime"},
    # Time the GUI thread is blocked inside one album switch or sort change. The bug this
    # guards made every call take 4-5 s at 300k; healthy medians are a few ms locally and
    # 11-42 ms on a loaded 2-vCPU runner, so the limit sits far above both. Medians only:
    # one call out of ten took 225-293 ms on CI from preemption alone.
    "album_switch_call_p50_ms": {"class": "time", "part": "runtime", "limit": 250.0},
    "album_sort_call_p50_ms": {"class": "time", "part": "runtime", "limit": 250.0},
    "album_switch_call_max_ms": {"class": "info", "part": "runtime"},
    "album_sort_call_max_ms": {"class": "info", "part": "runtime"},
    "search_latency_ms": {"class": "info", "part": "runtime", "budget": 50},
    "rss_after_startup_mb": {"class": "memory", "part": "runtime"},
    "rss_steady_mb": {"class": "memory", "part": "runtime", "budget": 168},
    "rss_anon_mb": {"class": "info", "part": "runtime"},
    # Memory malloc has freed but still holds at steady state (resident or not, so it also
    # catches what malloc_trim already returned). Healthy runs hold 6-9 MB; when a reload
    # landed in another thread's arena the old catalog snapshot stayed held, 26-46 MB (#138).
    "malloc_free_held_mb": {"class": "absolute", "part": "runtime", "limit": 24.0},
    # Work counters per probe stage (src/benchprobe.cpp): QObjects created on the GUI
    # thread and SQL statements run on any thread. Startup, album open and album sort
    # only inform: on CI their counts swing up to 8x between runs of one build, with
    # when background loads land (A/A calibration, #58).
    "startup_qobjects": {"class": "info", "part": "runtime"},
    "startup_sql_statements": {"class": "info", "part": "runtime"},
    "settle_qobjects": {"class": "info", "part": "runtime"},
    "settle_sql_statements": {"class": "info", "part": "runtime"},
    "browse_qobjects": {"class": "count", "part": "runtime"},
    "browse_sql_statements": {"class": "count", "part": "runtime"},
    "album_open_qobjects": {"class": "info", "part": "runtime"},
    "album_open_sql_statements": {"class": "info", "part": "runtime"},
    "album_sort_qobjects": {"class": "info", "part": "runtime"},
    "album_sort_sql_statements": {"class": "info", "part": "runtime"},
    "viewer_qobjects": {"class": "count", "part": "runtime"},
    "viewer_sql_statements": {"class": "count", "part": "runtime"},
    "layout_qobjects": {"class": "count", "part": "runtime"},
    "layout_sql_statements": {"class": "count", "part": "runtime"},
    # Static part: deterministic numbers, one run each.
    "layout_recompute_instructions": {"class": "instructions", "part": "static"},
    "album_sort_instructions": {"class": "instructions", "part": "static"},
    "viewer_decode_instructions": {"class": "instructions", "part": "static"},
    "binary_size_bytes": {"class": "size", "part": "static"},
    # Head only, after the full scenario. A healthy app wakes about once per 30 s window.
    "idle_unfocused_cpu_percent": {"class": "absolute", "part": "static", "limit": 0.5},
    "idle_unfocused_wakeups": {"class": "absolute", "part": "static", "limit": 10.0},
    "idle_hidden_cpu_percent": {"class": "absolute", "part": "static", "limit": 0.5},
    "idle_hidden_wakeups": {"class": "absolute", "part": "static", "limit": 10.0},
    "gui_watchdog_stalls": {"class": "absolute", "part": "static", "limit": 0, "budget": 0},
}
# Not in POLICY: gated as sets, base vs head.
MODULE_METRICS = {"startup_modules.qt": "runtime", "startup_modules.system": "runtime"}
COUNT_STAGES = ("startup", "settle", "browse", "album_open", "album_sort", "viewer", "layout")
HOT_PATHS = ("layout_recompute", "album_sort", "viewer_decode")


def metric_part(metric: str) -> str | None:
    if metric in POLICY:
        return POLICY[metric]["part"]
    return MODULE_METRICS.get(metric)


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


def median(values: list[float | None]) -> float | None:
    vals = sorted(v for v in values if v is not None)
    if not vals:
        return None
    mid = len(vals) // 2
    return vals[mid] if len(vals) % 2 else (vals[mid - 1] + vals[mid]) / 2


def _get(doc: Any, *path: str) -> Any:
    for key in path:
        if not isinstance(doc, dict) or key not in doc:
            return None
        doc = doc[key]
    return doc


def _round(v: Any) -> Any:
    return round(v, 3) if isinstance(v, float) else v


def startup_metrics(doc: dict[str, Any]) -> dict[str, Any]:
    """One startup run -> its cold-start metrics (None when the run failed)."""
    grid = _get(doc, "startup", "first_grid_frame_ms")
    first = _get(doc, "startup", "first_frame_ms")
    ok = lambda v: v if isinstance(v, (int, float)) and v >= 0 else None  # noqa: E731
    return {"cold_start_first_grid_ms": _round(ok(grid)), "cold_start_first_frame_ms": _round(ok(first))}


def full_metrics(f: dict[str, Any]) -> dict[str, Any]:
    """One full-scenario run -> flat metrics."""
    m: dict[str, Any] = {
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
        "rss_after_startup_mb": _get(f, "memory_mb", "after_startup", "VmRSS"),
        "rss_steady_mb": _get(f, "memory_mb", "steady", "VmRSS"),
        "rss_anon_mb": _get(f, "memory_mb", "steady", "RssAnon"),
        "malloc_free_held_mb": _get(f, "memory_mb", "steady_breakdown", "malloc", "free_held_mb"),
    }
    for stage in COUNT_STAGES:
        m[f"{stage}_qobjects"] = _get(f, "counts", stage, "qobjects")
        m[f"{stage}_sql_statements"] = _get(f, "counts", stage, "sql_statements")
    return {k: _round(v) for k, v in m.items()}


def details_metrics(d: dict[str, Any]) -> dict[str, Any]:
    """The head-only details run -> flat metrics (all reported, none gated)."""
    return {"search_latency_ms": _round(_get(d, "search", "date_ms", "p50"))}


def details_report(d: dict[str, Any], top: int = 25) -> dict[str, Any]:
    """The details run without what the full scenario already reports. Objects are the ones
    alive at the end of each stage; `added` is the growth since the stage before."""
    objects: dict[str, Any] = {}
    before: dict[str, int] = {}
    stages = d.get("live_objects") or {}
    for stage in COUNT_STAGES:
        if stage not in stages:
            continue
        now = {k: int(v) for k, v in (_get(stages, stage, "by_class") or {}).items()}
        added = {k: now.get(k, 0) - before.get(k, 0) for k in {*now, *before}}
        objects[stage] = {
            "total": int(_get(stages, stage, "total") or 0),
            "largest": dict(sorted(now.items(), key=lambda kv: (-kv[1], kv[0]))[:top]),
            "added": dict(sorted(((k, v) for k, v in added.items() if v), key=lambda kv: (-abs(kv[1]), kv[0]))[:top]),
        }
        before = now
    return {"live_objects": objects, **{k: d[k] for k in ("search", "thumb_arrival", "dense_zoom", "display_cache_4k") if k in d}}


def qml_cache_report(cold: list[dict[str, Any]], warm: list[dict[str, Any]], files: int) -> dict[str, Any]:
    """Starts without and with Qt's compiled QML on disk, taken in turns."""
    out: dict[str, Any] = {"files": files}
    for state, docs in (("cold", cold), ("warm", warm)):
        out[state] = {"first_grid_frame_ms": [startup_metrics(d)["cold_start_first_grid_ms"] for d in docs],
                      "qml_loaded_ms": [_round(_get(d, "startup", "qml_loaded_ms")) for d in docs]}
    pair = [median(out[s]["first_grid_frame_ms"]) for s in ("cold", "warm")]
    out["cold_costs_ms"] = _round(pair[0] - pair[1]) if None not in pair else None
    return out


def idle_metrics(f: dict[str, Any]) -> dict[str, Any]:
    """The head-only full run with idle windows -> idle and watchdog metrics."""
    m = {
        "idle_unfocused_cpu_percent": _get(f, "idle", "unfocused", "cpu_percent"),
        "idle_unfocused_wakeups": _get(f, "idle", "unfocused", "context_switches"),
        "idle_hidden_cpu_percent": _get(f, "idle", "hidden", "cpu_percent"),
        "idle_hidden_wakeups": _get(f, "idle", "hidden", "context_switches"),
        "gui_watchdog_stalls": _get(f, "watchdog", "stall_count") if _get(f, "watchdog", "enabled") else None,
    }
    return {k: _round(v) for k, v in m.items()}


def callgrind_totals(dump_texts: list[str]) -> dict[str, int]:
    """Callgrind dump files (one per CALLGRIND_DUMP_STATS_AT) -> {hot path: Ir}.
    Each dump names its trigger ("desc: Trigger: Client Request: <name>") and
    carries a "summary:" (or "totals:") line whose first number is Ir."""
    out: dict[str, int] = {}
    for text in dump_texts:
        name = None
        total = None
        for line in text.splitlines():
            if line.startswith("desc: Trigger: Client Request:"):
                name = line.split(":", 3)[-1].strip()
            elif line.startswith(("summary:", "totals:")) and total is None:
                fields = line.split(":", 1)[1].split()
                if fields and fields[0].isdigit():
                    total = int(fields[0])
        if name and total is not None:
            out[name] = total
    return out


def elf_loaded_size(data: bytes) -> int | None:
    """Bytes the loader maps from an ELF file: the sum of its SHF_ALLOC sections.
    Symbol tables and debug info don't count, so this is what users pay for."""
    if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        return None  # 64-bit little-endian only (all CI runners)
    shoff, = struct.unpack_from("<Q", data, 0x28)
    shentsize, shnum = struct.unpack_from("<HH", data, 0x3A)
    total = 0
    for i in range(shnum):
        off = shoff + i * shentsize
        if off + 64 > len(data):
            return None
        sh_type, = struct.unpack_from("<I", data, off + 4)
        sh_flags, = struct.unpack_from("<Q", data, off + 8)
        sh_size, = struct.unpack_from("<Q", data, off + 32)
        if sh_flags & 0x2 and sh_type != 8:  # SHF_ALLOC, not SHT_NOBITS (.bss)
            total += sh_size
    return total


def sanity_failures(docs: list[dict[str, Any]], expected_assets: int | None,
                    require_watchdog: bool = False) -> list[str]:
    """Problems that make a run invalid no matter what the other build measured."""
    problems: list[str] = []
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
        if mode != "full":
            continue
        if _get(d, "viewer", "errors"):
            problems.append(f"viewer: {_get(d, 'viewer', 'errors')} steps failed to show the display image")
        if _get(d, "scroll", "timeouts"):
            problems.append(f"scroll: {_get(d, 'scroll', 'timeouts')} samples never drew every visible thumbnail")
        if "albums" in d and not _get(d, "albums", "albums"):
            problems.append("albums: the library has no albums, so album open and sort were not measured")
        if _get(d, "albums", "timeouts"):
            problems.append(f"albums: {_get(d, 'albums', 'timeouts')} album switches never drew their thumbnails")
        wd = d.get("watchdog") or {}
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


def alternating_order(pairs: int) -> list[str]:
    """base/head order for alternating runs: B H, H B, B H, ... so a machine that
    speeds up or slows down during the job doesn't favour either build."""
    order: list[str] = []
    for i in range(pairs):
        order += ["base", "head"] if i % 2 == 0 else ["head", "base"]
    return order


# ---- Perf-Accepted ---------------------------------------------------------------

_ACCEPT_LINE = re.compile(r"^[ \t>*-]*Perf-Accepted:[ \t]*(?P<rest>.*?)[ \t]*$", re.M)
_ACCEPT_BODY = re.compile(r"^(?P<metric>[A-Za-z0-9_.]+)\s+\+(?P<pct>\d+(?:\.\d+)?)\s*%\s*,\s*(?P<reason>\S.*)$")


def parse_perf_accepted(*texts: str) -> dict[str, Any]:
    """`Perf-Accepted: <metric> +N%, <reason>` lines from a PR body and commit
    messages -> {"entries": {metric: {"pct", "reasons"}}, "errors": [...]}.
    The largest N stated for a metric counts; malformed lines are reported, so a
    typo can't silently accept (or fail to accept) a regression."""
    entries: dict[str, dict[str, Any]] = {}
    errors: list[str] = []
    for text in texts:
        for m in _ACCEPT_LINE.finditer(text or ""):
            body = _ACCEPT_BODY.match(m.group("rest"))
            if not body:
                errors.append(f"malformed Perf-Accepted line (want `<metric> +N%, <reason>`): {m.group(0).strip()}")
                continue
            metric = body.group("metric")
            if metric not in POLICY and metric not in MODULE_METRICS:
                errors.append(f"Perf-Accepted names an unknown metric: {metric}")
                continue
            entry = entries.setdefault(metric, {"pct": 0.0, "reasons": []})
            entry["pct"] = max(entry["pct"], float(body.group("pct")))
            if body.group("reason") not in entry["reasons"]:
                entry["reasons"].append(body.group("reason"))
    return {"entries": entries, "errors": errors}


# ---- Comparison ------------------------------------------------------------------

def thresholds(metric: str, noise: dict[str, Any]) -> dict[str, float]:
    """warn/fail thresholds in percent: max(policy floor, 4 x measured noise)."""
    cls = POLICY[metric]["class"]
    floors = CLASSES.get(cls, {})
    sigma = float(_get(noise, "metrics", metric, "sigma_pct") or 0.0)
    out = {}
    for band, floor in floors.items():
        out[band] = max(floor, NOISE_FACTOR * sigma)
    if "warn" in out and "fail" in out:
        out["warn"] = min(out["warn"], out["fail"])
    return out


def timing_gate(metric: str, noise: dict[str, Any], rounds: int) -> bool:
    """Do repeated CI A/A measurements support detecting the target slowdown?

    Fewer pairs than calibrated or a noise envelope above the desired regression
    size supplies a report, not a weaker gate with an arbitrarily larger threshold.
    """
    measured = _get(noise, "metrics", metric) or {}
    return (measured.get("runs", 0) >= 10 and rounds >= CALIBRATED_ROUNDS
            and NOISE_FACTOR * measured.get("sigma_pct", math.inf) <= TIMING_TARGET_PCT)


def pct_change(base: float, head: float) -> float:
    if base == 0:
        return 0.0 if head == 0 else math.copysign(math.inf, head)
    return (head - base) / abs(base) * 100.0


def _consistency(base: list, head: list) -> tuple[int, int]:
    """(rounds where head was slower, rounds compared), pairing samples by round."""
    pairs = [(b, h) for b, h in zip(base, head) if b is not None and h is not None]
    return sum(h > b for b, h in pairs), len(pairs)


def _fmt_pct(p: float) -> str:
    return f"{p:+.1f}%" if math.isfinite(p) else ("+inf%" if p > 0 else "-inf%")


def compare(doc: dict[str, Any], noise: dict[str, Any] | None = None,
            context: dict[str, Any] | None = None, mode: str = "pr",
            require_all: bool = False) -> dict[str, Any]:
    """Gate a bench document (base and head samples from one machine).

    mode "pr": regressions fail unless accepted (see module docstring).
    mode "drift": a push to master compared with its anchor; only limits and sanity
    fail, and rows past DRIFT_THRESHOLD_PCT are listed for the perf-debt issue.
    Returns {"failed", "rows", "notes", "parts", "metric_parts", "accepted"}.
    """
    noise = noise or {}
    context = context or {}
    accepted = parse_perf_accepted(context.get("body") or "", *(context.get("commit_messages") or []))
    approved = APPROVAL_LABEL in (context.get("labels") or [])
    parts = list(doc.get("parts") or [])
    samples = doc.get("samples") or {}
    rows: list[dict[str, Any]] = []
    notes: list[str] = list(accepted["errors"])

    load = _get(doc, "environment", "loadavg_start")
    cpus = _get(doc, "host", "cpus")
    if load and cpus and max(load[0], (_get(doc, "environment", "loadavg_end") or [0])[0]) > cpus:
        notes.append(f"machine was loaded (load average {load[0]} on {cpus} CPUs): timings are noisy, "
                     "but both builds ran under the same load")
    if _get(doc, "base", "fixture", "content_hash") != _get(doc, "head", "fixture", "content_hash"):
        notes.append("the fixture differs between base and head (generator or schema changed): "
                     "differences include the change of workload")

    def accept(row: dict[str, Any], band: str, raw_change: float | None = None) -> None:
        entry = accepted["entries"].get(row["metric"])
        # A module set has no percentage: any Perf-Accepted line for it covers the new modules.
        # Derive displayed_pct directly from raw change (matching _fmt_pct's `+.1f%`) to avoid
        # double-rounding mismatches like 1.5456% -> 1.55 -> 1.6% when the report prints +1.5%.
        basis = row["change_pct"] if raw_change is None else raw_change
        displayed_pct = float(f"{basis:.1f}") if (basis is not None and math.isfinite(basis)) else basis
        covered = entry is not None and (row["metric"] in MODULE_METRICS
                                         or (displayed_pct is not None and math.isfinite(displayed_pct)
                                             and displayed_pct <= entry["pct"]))
        if mode == "drift":
            row["status"] = "drift" if row["change_pct"] > DRIFT_THRESHOLD_PCT else "ok"
            return
        if band == "warn" and covered:
            row["status"] = "accepted"
            row["detail"] += f"; Perf-Accepted +{entry['pct']:g}%: {'; '.join(entry['reasons'])}"
        elif band == "fail" and covered and approved:
            row["status"] = "accepted"
            row["detail"] += (f"; Perf-Accepted +{entry['pct']:g}% and {APPROVAL_LABEL}: "
                              f"{'; '.join(entry['reasons'])}")
        else:
            row["status"] = "fail"
            if entry is not None and not covered:
                row["detail"] += f"; Perf-Accepted states only +{entry['pct']:g}%"
            elif band == "warn":
                needed = f"+{displayed_pct:g}%" if (displayed_pct is not None and math.isfinite(displayed_pct)) else "+N%"
                row["detail"] += f"; needs `Perf-Accepted: {row['metric']} {needed}, <reason>` in the PR body"
            else:
                row["detail"] += (f"; past the fail threshold: needs Perf-Accepted and the owner's "
                                  f"`{APPROVAL_LABEL}` label")

    for name, pol in POLICY.items():
        if pol["part"] not in parts:
            continue
        s = samples.get(name) or {}
        base_vals, head_vals = list(s.get("base") or []), list(s.get("head") or [])
        base, head = median(base_vals), median(head_vals)
        cls = pol["class"]
        row: dict[str, Any] = {"metric": name, "class": cls, "base": base, "head": head, "change_pct": None,
                               "budget": pol.get("budget"), "status": "ok", "band": None, "detail": ""}
        rows.append(row)
        if head is None:
            required = (name in samples or require_all) and cls not in ("info",) and name != "gui_watchdog_stalls"
            row["status"] = "fail" if required else "skip"
            row["detail"] = "not measured on head"
            continue
        over_limit = "limit" in pol and head > pol["limit"]
        if over_limit:
            row["status"] = "fail"
            row["detail"] = f"above limit {pol['limit']:g}"
        elif cls == "absolute" and None in head_vals:
            # A limit judged on the rounds that happened to report it could pass a broken run.
            row["status"] = "fail"
            row["detail"] = f"measured in {len(head_vals) - head_vals.count(None)} of {len(head_vals)} head runs"
        if cls in ("absolute", "info") or base is None:
            if base is None and cls not in ("absolute", "info"):
                row["status"] = "new" if row["status"] != "fail" else "fail"
                row["detail"] = row["detail"] or "not measured on base"
            _flag_budget(row)
            continue
        change = pct_change(base, head)
        row["change_pct"] = round(change, 2) if math.isfinite(change) else change
        row["detail"] = (row["detail"] + "; " if row["detail"] else "") + _fmt_pct(change)
        limits = thresholds(name, noise)
        # Async stage boundaries can count different amounts of healthy work. A
        # head value already observed on the base does not establish growth, even
        # if three medians happen to land on opposite sides of that variation.
        count_supported = cls != "count" or min(v for v in head_vals if v is not None) > max(
            v for v in base_vals if v is not None)
        if cls == "count" and not count_supported and change > limits["warn"]:
            row["status"] = "report"
            row["detail"] += "; overlapping work-count ranges, reported only"
        elif cls == "time":
            slower, compared = _consistency(base_vals, head_vals)
            row["detail"] += f" (slower in {slower}/{compared} rounds)"
            if not timing_gate(name, noise, compared):
                row["status"] = "report"
                row["detail"] += f"; calibration does not support detecting +{TIMING_TARGET_PCT:g}% here"
            elif change > limits["fail"] and slower == compared:
                row["band"] = "fail"
                accept(row, "fail", change)
            elif change > limits["fail"]:
                row["status"] = "report"
                row["detail"] += "; not consistent, reported only"
        elif change > limits["fail"]:
            row["band"] = "fail"
            accept(row, "fail", change)
        elif change > limits["warn"]:
            row["band"] = "warn"
            accept(row, "warn", change)
        if row["band"]:
            row["detail"] += f" [warn > {limits.get('warn', limits['fail']):.2g}%, fail > {limits['fail']:.2g}%]"
        # Drift is independent of the PR acceptance bands: several individually
        # acceptable steps can cross +10% before a single step crosses +20%.
        if mode == "drift" and change > DRIFT_THRESHOLD_PCT and (
                cls != "time" or timing_gate(name, noise, compared)) and count_supported:
            row["status"] = "drift"
        if over_limit:
            row["status"] = "fail"  # a limit guards a known bug: no Perf-Accepted overrides it
        _flag_budget(row)

    # Module sets: a Qt module or QML plugin the base didn't load at startup is an
    # optional subsystem leaking into startup (past the fail threshold); new system
    # libraries only inform, since they follow how the host's packages are built.
    mods = doc.get("startup_modules") or {}
    base_qt = (mods.get("base") or {}).get("qt") or []
    head_qt = (mods.get("head") or {}).get("qt") or []
    if "runtime" in parts and base_qt and head_qt:
        for group in ("qt", "system"):
            base_set = set(mods["base"].get(group, [])) - UNSTABLE_MODULES
            head_set = set(mods["head"].get(group, [])) - UNSTABLE_MODULES
            added, removed = sorted(head_set - base_set), sorted(base_set - head_set)
            row = {"metric": f"startup_modules.{group}", "class": "count" if group == "qt" else "info",
                   "base": len(base_set), "head": len(head_set), "change_pct": None, "budget": None,
                   "status": "ok", "band": None,
                   "detail": "; ".join(filter(None, [f"new: {', '.join(added)}" if added else "",
                                                     f"gone: {', '.join(removed)}" if removed else ""]))}
            if group == "qt" and added:
                row["change_pct"] = math.inf
                row["band"] = "fail"
                accept(row, "fail")
            rows.append(row)
    elif "runtime" in parts:
        rows.append({"metric": "startup_modules.qt", "class": "count", "base": None, "head": None,
                     "change_pct": None, "budget": None, "status": "fail" if require_all else "skip", "band": None,
                     "detail": "not measured"})

    for problem in doc.get("sanity_failures", []):
        rows.append({"metric": "sanity", "class": "sanity", "base": None, "head": None, "change_pct": None,
                     "budget": None, "status": "fail", "band": None, "detail": problem})

    unused = sorted(set(accepted["entries"]) - {r["metric"] for r in rows if r["band"]})
    if unused and mode == "pr":
        notes.append(f"Perf-Accepted for metrics that didn't regress here: {', '.join(unused)}")
    return {"failed": any(r["status"] == "fail" for r in rows), "rows": rows, "notes": notes, "mode": mode,
            "parts": parts, "metric_parts": {**{k: v["part"] for k, v in POLICY.items()}, **MODULE_METRICS},
            "accepted": accepted["entries"], "approved": approved}


def _flag_budget(row: dict[str, Any]) -> None:
    budget = row.get("budget")
    if row["head"] is not None and budget is not None and row["head"] > budget:
        row["detail"] = (row["detail"] + " " if row["detail"] else "") + f"OVER BUDGET ({budget})"


def _fmt(v: Any) -> str:
    if v is None:
        return "-"
    if isinstance(v, float):
        return f"{v:.3g}" if abs(v) < 100 else f"{v:.0f}"
    return str(v)


def format_comparison(result: dict[str, Any], base_label: str = "base", head_label: str = "head") -> str:
    lines = [f"{'metric':32} {base_label[:10]:>10} {head_label[:10]:>10}  {'status':8} detail"]
    for r in result["rows"]:
        lines.append(f"{r['metric']:32} {_fmt(r['base']):>10} {_fmt(r['head']):>10}  "
                     f"{r['status'].upper():8} {r['detail']}".rstrip())
    lines.extend(f"note: {n}" for n in result["notes"])
    lines.append("RESULT: " + ("FAIL" if result["failed"] else "PASS"))
    return "\n".join(lines)


# ---- Calibration (A/A) -----------------------------------------------------------

def calibrate(compares: list[dict[str, Any]]) -> dict[str, Any]:
    """A/A comparisons of one commit against itself -> per-metric noise.

    sigma_pct is the standard deviation of the measured change across runs (what
    the gate multiplies by NOISE_FACTOR); max_abs_pct is the largest single change.
    Time metrics also count how often a run looked consistently slower."""
    changes: dict[str, list[float]] = {}
    consistent: dict[str, int] = {}
    failed_runs = 0
    for result in compares:
        failed_runs += bool(result.get("failed"))
        for row in result.get("rows", []):
            if row.get("change_pct") is None or not math.isfinite(row["change_pct"]):
                continue
            changes.setdefault(row["metric"], []).append(float(row["change_pct"]))
            if row.get("class") == "time" and "slower in" in row.get("detail", ""):
                m = re.search(r"slower in (\d+)/(\d+) rounds", row["detail"])
                if m and m.group(1) == m.group(2) and int(m.group(2)) >= 2:
                    consistent[row["metric"]] = consistent.get(row["metric"], 0) + 1
    metrics = {}
    for name, vals in sorted(changes.items()):
        metrics[name] = {
            "runs": len(vals),
            "sigma_pct": round(statistics.pstdev(vals), 3) if len(vals) > 1 else 0.0,
            "max_abs_pct": round(max(abs(v) for v in vals), 3),
        }
        if POLICY.get(name, {}).get("class") == "time":
            metrics[name]["consistently_slower_runs"] = consistent.get(name, 0)
    return {"runs": len(compares), "failed_runs": failed_runs, "metrics": metrics}


def format_noise(noise: dict[str, Any]) -> str:
    """Markdown table of the measured noise and the thresholds it gives."""
    lines = ["| Metric | Class | Runs | σ (%) | max abs change (%) | warn > (%) | fail > (%) |",
             "|---|---|---|---|---|---|---|"]
    for name, n in noise.get("metrics", {}).items():
        if name not in POLICY:
            continue
        t = thresholds(name, noise)
        cell = lambda band: f"{t[band]:.2f}" if band in t else "—"  # noqa: E731
        lines.append(f"| {name} | {POLICY[name]['class']} | {n['runs']} | {n['sigma_pct']:.2f} | "
                     f"{n['max_abs_pct']:.2f} | {cell('warn')} | {cell('fail')} |")
    return "\n".join(lines)


# ---- Drift (pushes to master) ----------------------------------------------------

def drift_rows(result: dict[str, Any]) -> list[dict[str, Any]]:
    return [r for r in result.get("rows", []) if r.get("status") == "drift"]


PERF_DEBT_START = "<!-- perf-debt:start (CI-owned: rewritten on every master push; edit outside this block) -->"
PERF_DEBT_END = "<!-- perf-debt:end -->"


def merge_perf_debt_body(existing: str, section: str) -> str:
    """Put the CI-owned metrics section into an issue body without touching human text.
    A body with the markers has only that block replaced; one without (a hand-triaged
    or older issue) keeps its whole text and gets the block appended."""
    start, end = existing.find(PERF_DEBT_START), existing.find(PERF_DEBT_END)
    if start != -1 and end > start:
        return existing[:start] + section + existing[end + len(PERF_DEBT_END):]
    return f"{existing.rstrip()}\n\n{section}" if existing.strip() else section


def perf_debt_issue(anchor: str, head: str, rows: list[dict[str, Any]],
                    commits: list[dict[str, str]]) -> dict[str, str]:
    """Title and body of the perf-debt issue: what drifted past +10% since the anchor,
    and every Perf-Accepted reason recorded on master since then."""
    lines = [f"Performance drifted more than +{DRIFT_THRESHOLD_PCT:g}% since the anchor `{anchor[:12]}` "
             f"(measured on `{head[:12]}`, both builds on the same CI runner).", "",
             "| Metric | Anchor | Now | Change |", "|---|---|---|---|"]
    for r in rows:
        lines.append(f"| {r['metric']} | {_fmt(r['base'])} | {_fmt(r['head'])} | {_fmt_pct(r['change_pct'])} |")
    lines += ["", "## Accepted regressions since the anchor", ""]
    found = False
    for c in commits:
        parsed = parse_perf_accepted(c.get("message", ""))
        for metric, entry in parsed["entries"].items():
            found = True
            subject = (c.get("message") or "").splitlines()[0] if c.get("message") else ""
            lines.append(f"- `{c['sha'][:12]}` {subject}: {metric} +{entry['pct']:g}%, {'; '.join(entry['reasons'])}")
    if not found:
        lines.append("None recorded: the drift came in without a Perf-Accepted line (or from the toolchain).")
    lines += ["", "Clean up, then record a new anchor by pushing a `perf-anchor/<date>` tag on master. "
              "This issue is updated by CI on every push to master while the drift lasts."]
    return {"title": f"Performance drift since {anchor[:12]}",
            "body": f"{PERF_DEBT_START}\n" + "\n".join(lines) + f"\n{PERF_DEBT_END}"}
