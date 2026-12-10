"""Tests for bench/benchlib.py: metric flattening, module normalisation and the
baseline comparison that gates CI."""

from __future__ import annotations

import copy
import json
import sys
import unittest
from pathlib import Path

BENCH_DIR = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BENCH_DIR))
import benchlib  # noqa: E402


def probe_startup(grid_ms: float, **extra) -> dict:
    doc = {"mode": "startup", "assets": 1000, "child_processes": [],
           "startup": {"first_frame_ms": grid_ms - 5, "first_grid_frame_ms": grid_ms, "visible_thumb_errors": 0}}
    doc.update(extra)
    return doc


def probe_full() -> dict:
    dist = lambda p50, p95, p99, mx: {"count": 10, "p50": p50, "p95": p95, "p99": p99, "max": mx, "mean": p50}  # noqa: E731
    return {
        "mode": "full", "assets": 1000, "child_processes": [],
        "startup": {"first_grid_frame_ms": 300.0, "visible_thumb_errors": 0},
        "fling": {"frame_interval_ms": dist(16.0, 16.5, 17.0, 18.0), "frame_cost_ms": dist(1.0, 2.0, 3.0, 4.0),
                  "frames_over_1_5x_60hz": 0},
        "viewer": {"open_ms": 20.0, "next_ms": dist(14.0, 18.0, 19.0, 20.0), "prev_ms": dist(4.0, 6.0, 7.0, 8.0),
                   "errors": 0},
        "layout": {"recompute_ms": dist(8.0, 9.0, 9.5, 9.9), "resize_to_frame_ms": dist(12.0, 13.0, 14.0, 15.0)},
        "scroll": {"thumbs_ready_ms": dist(20.0, 30.0, 31.0, 32.0), "timeouts": 0},
        "albums": {"albums": 27, "open_ms": dist(10.0, 20.0, 21.0, 22.0),
                   "back_to_library_ms": dist(15.0, 40.0, 41.0, 42.0), "switch_call_ms": dist(1.0, 2.0, 2.5, 3.0),
                   "sort_call_ms": dist(1.0, 2.0, 2.5, 3.0), "timeouts": 0},
        "memory_mb": {"after_startup": {"VmRSS": 200.0}, "steady": {"VmRSS": 300.0, "RssAnon": 250.0}},
        "idle": {"unfocused": {"cpu_percent": 0.001, "context_switches": 2.0},
                 "hidden": {"cpu_percent": 0.0, "context_switches": 1.0}},
    }


def bench_doc(host: str = "host-a", platform: str = "offscreen") -> dict:
    startup = [probe_startup(310.0), probe_startup(300.0), probe_startup(320.0)]
    return {
        "host": {"id": host},
        "environment": {"platform": platform},
        "metrics": benchlib.flatten(startup, probe_full()),
        "startup_modules": {"qt": ["libQt6Core.so", "libQt6Quick.so"], "system": ["libc.so"]},
        "sanity_failures": [],
    }


def status(result: dict, metric: str) -> str:
    return next(r["status"] for r in result["rows"] if r["metric"] == metric)


class ModuleTests(unittest.TestCase):
    def test_normalize_strips_versions_and_dirs(self):
        self.assertEqual(benchlib.normalize_module("/usr/lib/libQt6Core.so.6.12.1"), "libQt6Core.so")
        self.assertEqual(benchlib.normalize_module("/usr/lib/libc.so.6"), "libc.so")
        self.assertEqual(benchlib.normalize_module("/usr/lib/libicudata.so.78.3"), "libicudata.so")
        self.assertEqual(benchlib.normalize_module("/usr/lib/qt6/plugins/imageformats/libqjpeg.so"),
                         "plugins/imageformats/libqjpeg.so")
        self.assertEqual(benchlib.normalize_module("/usr/lib/qt6/qml/QtQuick/Layouts/libqquicklayoutsplugin.so"),
                         "qml/QtQuick/Layouts/libqquicklayoutsplugin.so")
        self.assertIsNone(benchlib.normalize_module("/etc/ld.so.cache"))
        self.assertIsNone(benchlib.normalize_module("/usr/share/fonts/noto.ttf"))

    def test_split_groups_qt_and_system(self):
        groups = benchlib.split_modules([
            "/usr/lib/libQt6Gui.so.6.12.1", "/usr/lib/qt6/plugins/platforms/libqoffscreen.so",
            "/usr/lib/libc.so.6", "/usr/lib/libc.so.6", "/etc/ld.so.cache",
        ])
        self.assertEqual(groups["qt"], ["libQt6Gui.so", "plugins/platforms/libqoffscreen.so"])
        self.assertEqual(groups["system"], ["libc.so"])


class FlattenTests(unittest.TestCase):
    def test_median_of_startup_runs_and_full_metrics(self):
        m = benchlib.flatten([probe_startup(310.0), probe_startup(300.0), probe_startup(990.0)], probe_full())
        self.assertEqual(m["cold_start_first_grid_ms"], 310.0)
        self.assertEqual(m["fling_frame_interval_p99_ms"], 17.0)
        self.assertEqual(m["viewer_next_p50_ms"], 14.0)
        self.assertEqual(m["layout_recompute_p50_ms"], 8.0)
        self.assertEqual(m["rss_steady_mb"], 300.0)
        self.assertEqual(m["idle_unfocused_wakeups"], 2.0)
        self.assertIsNone(m["search_latency_ms"])

    def test_startup_only(self):
        m = benchlib.flatten([probe_startup(100.0), probe_startup(120.0)], None)
        self.assertEqual(m["cold_start_first_grid_ms"], 110.0)
        self.assertNotIn("rss_steady_mb", m)

    def test_failed_startup_runs_are_ignored(self):
        bad = probe_startup(-1.0)
        self.assertEqual(benchlib.flatten([bad, probe_startup(200.0)], None)["cold_start_first_grid_ms"], 200.0)

    def test_every_flattened_metric_has_a_policy(self):
        m = benchlib.flatten([probe_startup(1.0)], probe_full())
        self.assertEqual(set(m), set(benchlib.POLICY))


class SanityTests(unittest.TestCase):
    def test_clean_run(self):
        self.assertEqual(benchlib.sanity_failures([probe_startup(1.0)], probe_full(), 1000), [])

    def test_sidecar_child_process_fails(self):
        problems = benchlib.sanity_failures([probe_startup(1.0, child_processes=["chitra-sync"])], None, 1000)
        self.assertTrue(any("child processes" in p for p in problems))

    def test_scroll_and_album_timeouts_and_missing_albums(self):
        full = probe_full()
        full["scroll"]["timeouts"] = 1
        full["albums"]["timeouts"] = 2
        problems = benchlib.sanity_failures([probe_startup(1.0)], full, 1000)
        self.assertTrue(any(p.startswith("scroll: 1") for p in problems), problems)
        self.assertTrue(any(p.startswith("albums: 2") for p in problems), problems)
        full = probe_full()
        full["albums"]["albums"] = 0
        problems = benchlib.sanity_failures([probe_startup(1.0)], full, 1000)
        self.assertTrue(any("no albums" in p for p in problems), problems)

    def test_wrong_asset_count_and_errors(self):
        full = probe_full()
        full["viewer"]["errors"] = 2
        full["error"] = "timed out"
        problems = benchlib.sanity_failures([probe_startup(1.0)], full, 999)
        self.assertTrue(any("timed out" in p for p in problems))
        self.assertTrue(any("viewer" in p for p in problems))
        self.assertTrue(any("fixture has 999" in p for p in problems))


class CompareTests(unittest.TestCase):
    def test_identical_runs_pass(self):
        result = benchlib.compare(bench_doc(), bench_doc())
        self.assertFalse(result["failed"], benchlib.format_comparison(result))

    def test_rss_regression_fails_on_any_host(self):
        cur = bench_doc(host="ci-runner")
        cur["metrics"]["rss_steady_mb"] = 300.0 * 1.10 + 13.0  # past 10% + 12.5 MB slack
        result = benchlib.compare(cur, bench_doc())
        self.assertTrue(result["failed"])
        self.assertEqual(status(result, "rss_steady_mb"), "fail")

    def test_rss_within_tolerance_passes(self):
        cur = bench_doc()
        cur["metrics"]["rss_steady_mb"] = 300.0 * 1.10 + 12.0
        self.assertFalse(benchlib.compare(cur, bench_doc())["failed"])

    def test_timing_regression_fails_on_baseline_host(self):
        cur = bench_doc()
        cur["metrics"]["layout_recompute_p50_ms"] = 8.0 * 1.1 + 2.5  # past 10% + 2 ms slack
        result = benchlib.compare(cur, bench_doc())
        self.assertEqual(status(result, "layout_recompute_p50_ms"), "fail")
        self.assertTrue(result["failed"])

    def test_timing_slack_absorbs_tiny_numbers(self):
        cur = bench_doc()
        cur["metrics"]["layout_recompute_p50_ms"] = 9.5  # +19%, but within 2 ms of slack
        self.assertEqual(status(benchlib.compare(cur, bench_doc()), "layout_recompute_p50_ms"), "ok")

    def test_timing_regression_only_warns_on_other_host(self):
        cur = bench_doc(host="ci-runner")
        cur["metrics"]["layout_recompute_p50_ms"] = 8.0 * 1.3
        result = benchlib.compare(cur, bench_doc())
        self.assertEqual(status(result, "layout_recompute_p50_ms"), "ok")
        cur["metrics"]["layout_recompute_p50_ms"] = 8.0 * 2.5
        result = benchlib.compare(cur, bench_doc())
        self.assertEqual(status(result, "layout_recompute_p50_ms"), "warn")
        self.assertFalse(result["failed"])
        self.assertTrue(any("advisory" in n for n in result["notes"]))

    def test_gui_blocking_album_calls_fail_on_any_host(self):
        # A slow album query blocked the GUI for 420 ms per switch and sort: a CI host
        # only warns on timing, so the median call has a fixed limit instead.
        base = bench_doc("host-a")
        cur = bench_doc("host-b")
        cur["metrics"]["album_sort_call_p50_ms"] = 420.0
        cur["metrics"]["album_switch_call_p50_ms"] = 386.0
        result = benchlib.compare(cur, base)
        self.assertTrue(result["failed"])
        self.assertEqual(status(result, "album_sort_call_p50_ms"), "fail")
        self.assertEqual(status(result, "album_switch_call_p50_ms"), "fail")

    def test_one_preempted_album_call_on_a_loaded_runner_does_not_fail(self):
        # Seen on CI (#56): median 42 ms, one call 225 ms on a 2-vCPU runner.
        cur = bench_doc("ci-runner")
        cur["metrics"]["album_sort_call_p50_ms"] = 42.0
        cur["metrics"]["album_sort_call_max_ms"] = 225.0
        result = benchlib.compare(cur, bench_doc())
        self.assertFalse(result["failed"])
        self.assertEqual(status(result, "album_sort_call_p50_ms"), "ok")
        self.assertEqual(status(result, "album_sort_call_max_ms"), "ok")

    def test_idle_cpu_is_absolute(self):
        cur = bench_doc(host="ci-runner")
        cur["metrics"]["idle_hidden_cpu_percent"] = 1.5
        result = benchlib.compare(cur, bench_doc())
        self.assertEqual(status(result, "idle_hidden_cpu_percent"), "fail")

    def test_idle_wakeups_gate_with_slack(self):
        cur = bench_doc(host="ci-runner")
        cur["metrics"]["idle_unfocused_wakeups"] = 11.0  # baseline 2 -> allowed 12.2
        self.assertEqual(status(benchlib.compare(cur, bench_doc()), "idle_unfocused_wakeups"), "ok")
        cur["metrics"]["idle_unfocused_wakeups"] = 40.0  # a 1 Hz timer would show up like this
        self.assertEqual(status(benchlib.compare(cur, bench_doc()), "idle_unfocused_wakeups"), "fail")

    def test_improvements_pass(self):
        cur = bench_doc()
        for name, value in cur["metrics"].items():
            if isinstance(value, (int, float)):
                cur["metrics"][name] = value / 2
        self.assertFalse(benchlib.compare(cur, bench_doc())["failed"])

    def test_over_budget_is_flagged_but_not_failed(self):
        base = bench_doc()
        base["metrics"]["layout_recompute_p50_ms"] = 80.0
        cur = copy.deepcopy(base)
        result = benchlib.compare(cur, base)
        row = next(r for r in result["rows"] if r["metric"] == "layout_recompute_p50_ms")
        self.assertEqual(row["status"], "ok")
        self.assertIn("OVER BUDGET", row["detail"])
        self.assertFalse(result["failed"])

    def test_new_qt_module_fails_new_system_lib_warns(self):
        cur = bench_doc()
        cur["startup_modules"] = {"qt": ["libQt6Core.so", "libQt6Quick.so", "libQt6Multimedia.so"],
                                  "system": ["libc.so", "libavcodec.so"]}
        result = benchlib.compare(cur, bench_doc())
        self.assertEqual(status(result, "startup_modules.qt"), "fail")
        self.assertEqual(status(result, "startup_modules.system"), "warn")
        self.assertIn("libQt6Multimedia.so", next(r["detail"] for r in result["rows"]
                                                  if r["metric"] == "startup_modules.qt"))
        self.assertTrue(result["failed"])

    def test_dropped_module_passes(self):
        cur = bench_doc()
        cur["startup_modules"]["qt"] = ["libQt6Core.so"]
        result = benchlib.compare(cur, bench_doc())
        self.assertEqual(status(result, "startup_modules.qt"), "ok")
        self.assertFalse(result["failed"])

    def test_unstable_modules_are_ignored(self):
        cur = bench_doc()
        cur["startup_modules"]["qt"].append("qml/QtQuick/Controls/impl/libqtquickcontrols2implplugin.so")
        result = benchlib.compare(cur, bench_doc())
        self.assertEqual(status(result, "startup_modules.qt"), "ok")
        self.assertFalse(result["failed"])

    def test_modules_skipped_across_platforms(self):
        cur = bench_doc(platform="wayland")
        cur["startup_modules"]["qt"].append("plugins/platforms/libqwayland.so")
        result = benchlib.compare(cur, bench_doc())
        self.assertFalse(any(r["metric"].startswith("startup_modules") for r in result["rows"]))
        self.assertTrue(any("not compared" in n for n in result["notes"]))

    def test_sanity_failures_fail_the_comparison(self):
        cur = bench_doc()
        cur["sanity_failures"] = ["full run started child processes (sidecar?): ['chitra-sync']"]
        self.assertTrue(benchlib.compare(cur, bench_doc())["failed"])

    def test_unmeasured_metric_is_skipped(self):
        cur = bench_doc()
        del cur["metrics"]["rss_steady_mb"]
        result = benchlib.compare(cur, bench_doc())
        self.assertEqual(status(result, "rss_steady_mb"), "skip")
        self.assertFalse(result["failed"])

    def test_loaded_machine_is_noted(self):
        cur = bench_doc()
        cur["host"]["cpus"] = 4
        cur["environment"]["loadavg_start"] = [6.0, 5.0, 4.0]
        result = benchlib.compare(cur, bench_doc())
        self.assertTrue(any("loaded" in n for n in result["notes"]))
        cur["environment"]["loadavg_start"] = [0.5, 0.5, 0.5]
        self.assertFalse(any("loaded" in n for n in benchlib.compare(cur, bench_doc())["notes"]))

    def test_report_mentions_result(self):
        text = benchlib.format_comparison(benchlib.compare(bench_doc(), bench_doc()))
        self.assertIn("RESULT: PASS", text)
        self.assertIn("rss_steady_mb", text)

    def test_watchdog_stalls_fail_sanity_and_compare(self):
        full = {
            "mode": "full",
            "assets": 100,
            "watchdog": {
                "enabled": True,
                "threshold_ms": 16,
                "stall_count": 2,
                "stalls": [
                    {"stage": "fling", "elapsed_ms": 42.5, "backtrace": ["chitra::slow()"]},
                    {"stage": "viewer", "elapsed_ms": 21.0, "backtrace": ["chitra::decode()"]},
                ],
            },
        }
        problems = benchlib.sanity_failures([], full, 100)
        self.assertTrue(any("GUI-thread watchdog detected 2 stall(s)" in p for p in problems), problems)
        self.assertTrue(any("42.5 ms" in p and "fling" in p for p in problems), problems)

        cur = bench_doc()
        cur["metrics"]["gui_watchdog_stalls"] = 2
        res = benchlib.compare(cur, bench_doc())
        self.assertEqual(status(res, "gui_watchdog_stalls"), "fail")
        self.assertTrue(res["failed"])

    def test_watchdog_zero_stalls_and_require_flag(self):
        full_ok = {"mode": "full", "assets": 100,
                   "watchdog": {"enabled": True, "threshold_ms": 16, "stall_count": 0, "stalls": []}}
        self.assertEqual(benchlib.sanity_failures([], full_ok, 100, require_watchdog=True), [])

        full_off = {"mode": "full", "assets": 100,
                    "watchdog": {"enabled": False, "threshold_ms": 16, "stall_count": 0, "stalls": []}}
        self.assertEqual(benchlib.sanity_failures([], full_off, 100, require_watchdog=False), [])
        req_problems = benchlib.sanity_failures([], full_off, 100, require_watchdog=True)
        self.assertTrue(any("not enabled" in p for p in req_problems), req_problems)


class BaselineFileTests(unittest.TestCase):
    def test_checked_in_baseline_is_complete(self):
        baseline = json.loads((BENCH_DIR / "baseline.json").read_text())
        self.assertEqual(baseline["bench_version"], benchlib.BENCH_VERSION)
        self.assertEqual(set(baseline["metrics"]), set(benchlib.POLICY))
        self.assertEqual(baseline["environment"]["platform"], "offscreen")
        self.assertTrue(baseline["startup_modules"]["qt"])
        self.assertEqual(baseline["sanity_failures"], [])
        self.assertEqual(baseline["fixture"]["assets"], 300000)
        # A baseline compared with itself must pass, or CI could never be green.
        self.assertFalse(benchlib.compare(baseline, baseline)["failed"])


if __name__ == "__main__":
    unittest.main()
