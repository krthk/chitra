"""Tests for bench/benchlib.py: probe output -> metrics, and every rule of the
base-vs-head gate that CI runs on pull requests (#58)."""

from __future__ import annotations

import math
import sys
import unittest
from pathlib import Path

BENCH_DIR = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(BENCH_DIR))
import benchlib  # noqa: E402

TIMING_NOISE = {"metrics": {m: {"runs": 16, "sigma_pct": 1.0}
                            for m, p in benchlib.POLICY.items() if p["class"] == "time"}}

MODULES = {"qt": ["libQt6Core.so", "libQt6Quick.so"], "system": ["libc.so"]}


def doc(samples: dict | None = None, parts=("runtime", "static"), base_modules=None, head_modules=None,
        sanity=None) -> dict:
    """A bench document: {metric: (base samples, head samples)}."""
    return {
        "parts": list(parts),
        "samples": {m: {"base": list(b), "head": list(h)} for m, (b, h) in (samples or {}).items()},
        "startup_modules": {"base": base_modules or MODULES, "head": head_modules or MODULES},
        "sanity_failures": sanity or [],
        "base": {"fixture": {"content_hash": "f"}},
        "head": {"fixture": {"content_hash": "f"}},
    }


def row(result: dict, metric: str) -> dict:
    return next(r for r in result["rows"] if r["metric"] == metric)


def status(result: dict, metric: str) -> str:
    return row(result, metric)["status"]


def accepted(*lines: str, labels=()) -> dict:
    return {"body": "\n".join(lines), "labels": list(labels), "commit_messages": []}


class ModuleTests(unittest.TestCase):
    def test_normalize_strips_versions_and_dirs(self):
        self.assertEqual(benchlib.normalize_module("/usr/lib/libQt6Core.so.6.12.1"), "libQt6Core.so")
        self.assertEqual(benchlib.normalize_module("/usr/lib/qt6/plugins/platforms/libqoffscreen.so"),
                         "plugins/platforms/libqoffscreen.so")
        self.assertEqual(benchlib.normalize_module("/usr/lib/qt6/qml/QtQuick/libqtquick2plugin.so"),
                         "qml/QtQuick/libqtquick2plugin.so")
        self.assertIsNone(benchlib.normalize_module("/usr/share/fonts/x.ttf"))

    def test_split_groups_qt_and_system(self):
        groups = benchlib.split_modules(["/usr/lib/libQt6Gui.so.6", "/usr/lib/libc.so.6",
                                         "/usr/lib/qt6/plugins/imageformats/libqjpeg.so", "/usr/lib/libc.so.6"])
        self.assertEqual(groups, {"qt": ["libQt6Gui.so", "plugins/imageformats/libqjpeg.so"], "system": ["libc.so"]})


class FlattenTests(unittest.TestCase):
    FULL = {
        "mode": "full", "assets": 1000, "child_processes": [],
        "fling": {"frame_interval_ms": {"p50": 16.0, "p95": 16.5, "p99": 17.0}, "frame_cost_ms": {"p99": 3.0},
                  "frames_over_1_5x_60hz": 0},
        "viewer": {"open_ms": 20.0, "next_ms": {"p50": 14.0, "p95": 18.0}, "prev_ms": {"p50": 4.0}, "errors": 0},
        "layout": {"recompute_ms": {"p50": 8.0, "max": 9.9}, "resize_to_frame_ms": {"p50": 12.0}},
        "scroll": {"thumbs_ready_ms": {"p50": 20.0, "p95": 30.0}, "timeouts": 0},
        "albums": {"albums": 27, "open_ms": {"p95": 20.0}, "back_to_library_ms": {"p95": 40.0},
                   "switch_call_ms": {"p50": 1.0, "max": 3.0}, "sort_call_ms": {"p50": 1.0, "max": 3.0}, "timeouts": 0},
        "memory_mb": {"after_startup": {"VmRSS": 200.0}, "steady": {"VmRSS": 300.0, "RssAnon": 250.0},
                      "steady_breakdown": {"malloc": {"free_held_mb": 7.5}}},
        "counts": {"startup": {"qobjects": 4592, "sql_statements": 184}, "viewer": {"qobjects": 1962, "sql_statements": 183}},
        "idle": {"unfocused": {"cpu_percent": 0.001, "context_switches": 2.0},
                 "hidden": {"cpu_percent": 0.0, "context_switches": 1.0}},
        "watchdog": {"enabled": False},
    }

    def test_full_run_metrics(self):
        m = benchlib.full_metrics(self.FULL)
        self.assertEqual(m["rss_steady_mb"], 300.0)
        self.assertEqual(m["viewer_next_p50_ms"], 14.0)
        self.assertEqual(m["startup_qobjects"], 4592)
        self.assertEqual(m["viewer_sql_statements"], 183)
        self.assertIsNone(m["layout_qobjects"])  # an older base without the counters
        self.assertEqual(m["malloc_free_held_mb"], 7.5)

    def test_startup_and_idle_metrics(self):
        self.assertEqual(benchlib.startup_metrics({"startup": {"first_grid_frame_ms": 300.0, "first_frame_ms": 290.0}}),
                         {"cold_start_first_grid_ms": 300.0, "cold_start_first_frame_ms": 290.0})
        self.assertIsNone(benchlib.startup_metrics({"startup": {"first_grid_frame_ms": -1}})["cold_start_first_grid_ms"])
        idle = benchlib.idle_metrics(self.FULL)
        self.assertEqual(idle["idle_unfocused_wakeups"], 2.0)
        self.assertIsNone(idle["gui_watchdog_stalls"])  # Release build: watchdog compiled out

    def test_details_report_objects_by_class_and_stage(self):
        doc = {"mode": "details", "search": {"date_ms": {"p50": 41.23456}},
               "dense_zoom": {"buckets": {"cols_densest": {"call_ms": {"p50": 17.5}}}},
               "display_cache_4k": {"photos": []},
               "live_objects": {"browse": {"total": 9, "by_class": {"QQuickItem": 6, "Tile": 2, "QTimer": 1}},
                                "startup": {"total": 5, "by_class": {"QQuickItem": 4, "QTimer": 1}}}}
        report = benchlib.details_report(doc, top=2)
        self.assertEqual(list(report["live_objects"]), ["startup", "browse"])  # in the order they ran
        self.assertEqual(report["live_objects"]["browse"],
                         {"total": 9, "largest": {"QQuickItem": 6, "Tile": 2}, "added": {"QQuickItem": 2, "Tile": 2}})
        self.assertEqual(report["dense_zoom"], {"buckets": {"cols_densest": {"call_ms": {"p50": 17.5}}}})
        self.assertEqual(report["display_cache_4k"], {"photos": []})
        self.assertNotIn("thumb_arrival", report)  # the run ended before it
        self.assertEqual(benchlib.details_metrics(doc), {"search_latency_ms": 41.235})
        self.assertEqual(benchlib.details_report({}), {"live_objects": {}})

    def test_qml_cache_report_compares_medians(self):
        start = lambda ms: {"startup": {"first_grid_frame_ms": ms, "qml_loaded_ms": ms / 2}}  # noqa: E731
        report = benchlib.qml_cache_report([start(500.0), start(520.0), start(900.0)],
                                           [start(300.0), start(310.0), start(290.0)], 12)
        self.assertEqual(report["cold_costs_ms"], 220.0)
        self.assertEqual(report["files"], 12)
        self.assertIsNone(benchlib.qml_cache_report([start(-1)], [start(300.0)], 0)["cold_costs_ms"])

    def test_every_metric_has_a_policy_part_and_class(self):
        produced = set(benchlib.full_metrics(self.FULL)) | set(benchlib.startup_metrics({})) \
            | set(benchlib.idle_metrics(self.FULL)) | set(benchlib.details_metrics({})) | {f"{p}_instructions" for p in benchlib.HOT_PATHS} \
            | {"binary_size_bytes"}
        self.assertEqual(produced, set(benchlib.POLICY))
        for name, pol in benchlib.POLICY.items():
            self.assertIn(pol["part"], ("runtime", "static"), name)
            self.assertIn(pol["class"], (*benchlib.CLASSES, "absolute", "info"), name)
            if pol["class"] == "absolute":
                self.assertIn("limit", pol, name)


class ParsingTests(unittest.TestCase):
    def test_callgrind_dumps(self):
        dumps = ["version: 1\ndesc: Trigger: Client Request: layout_recompute\nevents: Ir\nsummary: 123456\n",
                 "desc: Trigger: Client Request: album_sort\nevents: Ir\ntotals: 789\n",
                 "desc: Trigger: Program termination\nsummary: 5\n"]
        self.assertEqual(benchlib.callgrind_totals(dumps), {"layout_recompute": 123456, "album_sort": 789})

    def test_elf_loaded_size(self):
        exe = Path(sys.executable).resolve().read_bytes()
        size = benchlib.elf_loaded_size(exe)
        self.assertIsNotNone(size)
        self.assertGreater(size, 0)
        self.assertLessEqual(size, len(exe))
        self.assertIsNone(benchlib.elf_loaded_size(b"#!/bin/sh\necho not elf\n" * 4))

    def test_alternating_order_balances_both_builds(self):
        self.assertEqual(benchlib.alternating_order(3), ["base", "head", "head", "base", "base", "head"])
        self.assertEqual(benchlib.alternating_order(0), [])


class PerfAcceptedTests(unittest.TestCase):
    def test_parses_body_and_commit_trailers(self):
        parsed = benchlib.parse_perf_accepted(
            "Some text\nPerf-Accepted: rss_steady_mb +4%, keeps decoded album covers\n",
            "fix(x): y\n\nPerf-Accepted: startup_qobjects +0.5%, new zoom control")
        self.assertEqual(parsed["errors"], [])
        self.assertEqual(parsed["entries"]["rss_steady_mb"], {"pct": 4.0, "reasons": ["keeps decoded album covers"]})
        self.assertEqual(parsed["entries"]["startup_qobjects"]["pct"], 0.5)

    def test_list_items_quotes_and_largest_percentage(self):
        parsed = benchlib.parse_perf_accepted(
            "- Perf-Accepted: rss_steady_mb +2%, first reason\n> Perf-Accepted: rss_steady_mb +3.5% , second reason")
        self.assertEqual(parsed["entries"]["rss_steady_mb"]["pct"], 3.5)
        self.assertEqual(parsed["entries"]["rss_steady_mb"]["reasons"], ["first reason", "second reason"])

    def test_malformed_and_unknown_lines_are_reported_not_accepted(self):
        parsed = benchlib.parse_perf_accepted(
            "Perf-Accepted: rss_steady_mb 4%, no plus sign\n"
            "Perf-Accepted: rss_steady_mb +4%\n"            # no reason
            "Perf-Accepted: rss_steady_mb +4, no percent\n"
            "Perf-Accepted: rss_total_mb +4%, unknown metric\n")
        self.assertEqual(parsed["entries"], {})
        self.assertEqual(len(parsed["errors"]), 4)
        self.assertTrue(any("unknown metric: rss_total_mb" in e for e in parsed["errors"]))

    def test_mentions_in_prose_are_not_entries(self):
        self.assertEqual(benchlib.parse_perf_accepted("Add a Perf-Accepted: line when needed")["entries"], {})


class GateTests(unittest.TestCase):
    def test_counts_within_observed_baseline_range_are_reported(self):
        noise = {"metrics": {"viewer_qobjects": {"sigma_pct": 0.149}}}
        res = benchlib.compare(doc({"viewer_qobjects": ([1912, 1912, 1926], [1926] * 3)}), noise)
        self.assertEqual(status(res, "viewer_qobjects"), "report")
        self.assertIn("overlap", row(res, "viewer_qobjects")["detail"])
        self.assertFalse(res["failed"])

    def test_stable_count_growth_above_baseline_still_fails(self):
        noise = {"metrics": {"viewer_qobjects": {"sigma_pct": 0.149}}}
        res = benchlib.compare(doc({"viewer_qobjects": ([1912] * 3, [1926] * 3)}), noise)
        self.assertEqual(status(res, "viewer_qobjects"), "fail")
        self.assertEqual(row(res, "viewer_qobjects")["band"], "warn")
        one = benchlib.compare(doc({"viewer_sql_statements": ([100] * 3, [101] * 3)}))
        self.assertEqual(status(one, "viewer_sql_statements"), "fail")

    def test_noisy_timing_is_reported_even_when_every_round_is_slower(self):
        noise = {"metrics": {"album_open_p95_ms": {"runs": 16, "sigma_pct": 19.715}}}
        res = benchlib.compare(doc({"album_open_p95_ms": ([100.0] * 3, [200.0] * 3)}), noise)
        self.assertEqual(status(res, "album_open_p95_ms"), "report")
        self.assertIn("20%", row(res, "album_open_p95_ms")["detail"])
        self.assertFalse(res["failed"])

    def test_uncalibrated_timing_cannot_block_a_merge(self):
        res = benchlib.compare(doc({"viewer_next_p50_ms": ([16.0] * 3, [30.0] * 3)}))
        self.assertEqual(status(res, "viewer_next_p50_ms"), "report")

    def test_identical_builds_pass(self):
        res = benchlib.compare(doc({"rss_steady_mb": ([150.0] * 3, [150.0] * 3),
                                    "startup_qobjects": ([4592] * 3, [4592] * 3),
                                    "fling_frame_interval_p99_ms": ([17.0] * 3, [17.0] * 3),
                                    "album_sort_instructions": ([10**9], [10**9])}))
        self.assertFalse(res["failed"], benchlib.format_comparison(res))

    def test_only_the_parts_that_ran_are_compared(self):
        res = benchlib.compare(doc({"rss_steady_mb": ([150.0], [150.0])}, parts=["runtime"]))
        metrics = {r["metric"] for r in res["rows"]}
        self.assertIn("rss_steady_mb", metrics)
        self.assertIn("startup_modules.qt", metrics)
        self.assertNotIn("binary_size_bytes", metrics)
        self.assertNotIn("idle_hidden_cpu_percent", metrics)
        self.assertEqual(res["metric_parts"]["binary_size_bytes"], "static")

    # -- count: any increase above the noise needs a written reason
    def test_count_increase_fails_without_perf_accepted(self):
        res = benchlib.compare(doc({"viewer_sql_statements": ([183] * 3, [190] * 3)}))
        self.assertEqual(status(res, "viewer_sql_statements"), "fail")
        self.assertEqual(row(res, "viewer_sql_statements")["band"], "warn")
        self.assertIn("needs `Perf-Accepted: viewer_sql_statements", row(res, "viewer_sql_statements")["detail"])

    def test_count_increase_passes_with_perf_accepted(self):
        ctx = accepted("Perf-Accepted: viewer_sql_statements +4%, reads the album list for the info panel")
        res = benchlib.compare(doc({"viewer_sql_statements": ([183] * 3, [190] * 3)}), context=ctx)
        self.assertEqual(status(res, "viewer_sql_statements"), "accepted")
        self.assertFalse(res["failed"])
        self.assertIn("info panel", row(res, "viewer_sql_statements")["detail"])

    def test_perf_accepted_must_cover_the_measured_change(self):
        ctx = accepted("Perf-Accepted: viewer_sql_statements +2%, too small")
        res = benchlib.compare(doc({"viewer_sql_statements": ([183] * 3, [190] * 3)}), context=ctx)  # +3.8%
        self.assertEqual(status(res, "viewer_sql_statements"), "fail")
        self.assertIn("states only +2%", row(res, "viewer_sql_statements")["detail"])

    def test_perf_accepted_matches_displayed_one_decimal_percentage(self):
        # 524 -> 532 is +1.5267% (displayed +1.5%) and 647 -> 657 is +1.5456% (also displayed +1.5%,
        # which double-rounding through round(x, 2) -> 1.55 -> 1.6 would falsely reject).
        ctx = accepted("Perf-Accepted: viewer_qobjects +1.5%, rounded corners")
        for base, head in ((524, 532), (647, 657)):
            unaccepted = benchlib.compare(doc({"viewer_qobjects": ([base] * 3, [head] * 3)}))
            self.assertIn("needs `Perf-Accepted: viewer_qobjects +1.5%, <reason>`",
                          row(unaccepted, "viewer_qobjects")["detail"])
            ok = benchlib.compare(doc({"viewer_qobjects": ([base] * 3, [head] * 3)}), context=ctx)
            self.assertFalse(ok["failed"])
            self.assertEqual(status(ok, "viewer_qobjects"), "accepted")
        over = benchlib.compare(doc({"viewer_qobjects": ([524] * 3, [533] * 3)}), context=ctx)
        self.assertTrue(over["failed"])
        self.assertEqual(status(over, "viewer_qobjects"), "fail")
        # Raw increase +1.4567% (10000 -> 10145.67, displayed +1.5%) must still be covered by +1.46%.
        raw_ctx = accepted("Perf-Accepted: rss_steady_mb +1.46%, exact bound")
        raw_ok = benchlib.compare(doc({"rss_steady_mb": ([10000.0] * 3, [10145.67] * 3)}), context=raw_ctx)
        self.assertFalse(raw_ok["failed"])
        self.assertEqual(status(raw_ok, "rss_steady_mb"), "accepted")

    def test_bench_recompare_cli_reevaluates_cached_samples_without_running(self):
        import json, subprocess, tempfile
        runtime_samples = {
            m: ([0.0] * 3, [0.0] * 3) if pol["class"] == "absolute" else ([100.0] * 3, [100.0] * 3)
            for m, pol in benchlib.POLICY.items()
            if pol["part"] == "runtime" and m != "gui_watchdog_stalls"
        }
        runtime_samples["viewer_qobjects"] = ([524] * 3, [532] * 3)
        sample_doc = doc(runtime_samples, parts=["runtime"])
        sample_doc["bench_version"] = benchlib.BENCH_VERSION
        sample_doc["base"] = {"label": "aaaa1111"}
        sample_doc["head"] = {"label": "bbbb2222"}
        sample_doc["notes"] = ["measured earlier"]
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            raw = t / "raw.json"
            raw.write_text(json.dumps(sample_doc))
            ctx_none = t / "ctx-none.json"
            ctx_none.write_text(json.dumps({"body": "", "labels": [], "commit_messages": []}))
            ctx_ok = t / "ctx-ok.json"
            ctx_ok.write_text(json.dumps({
                "body": "Perf-Accepted: viewer_qobjects +1.5%, rounded corners",
                "labels": [],
                "commit_messages": [],
            }))
            bench_bin = Path(__file__).resolve().parents[2] / "bin" / "bench"
            r_fail = subprocess.run([sys.executable, str(bench_bin), "--recompare", str(raw),
                                     "--part", "runtime", "--context", str(ctx_none),
                                     "--noise", str(t / "missing-noise.json")],
                                    capture_output=True, text=True)
            self.assertEqual(r_fail.returncode, 1, r_fail.stderr)
            out_json = t / "out.json"
            r_ok = subprocess.run([sys.executable, str(bench_bin), "--recompare", str(raw),
                                   "--part", "runtime", "--context", str(ctx_ok),
                                   "--noise", str(t / "missing-noise.json"), "--out", str(out_json)],
                                  capture_output=True, text=True)
            self.assertEqual(r_ok.returncode, 0, r_ok.stderr)
            cmp = json.loads((t / "out-compare.json").read_text())
            self.assertFalse(cmp["failed"])
            self.assertEqual(status(cmp, "viewer_qobjects"), "accepted")
            self.assertEqual(cmp["notes"].count("measured earlier"), 1)
            # In-place --out == --recompare and invalid inputs (bad version, missing part, null base).
            r_inplace = subprocess.run([sys.executable, str(bench_bin), "--recompare", str(raw),
                                        "--part", "runtime", "--context", str(ctx_ok),
                                        "--noise", str(t / "missing-noise.json"), "--out", str(raw)],
                                       capture_output=True, text=True)
            self.assertEqual(r_inplace.returncode, 0, r_inplace.stderr)
            r_wrong_part = subprocess.run([sys.executable, str(bench_bin), "--recompare", str(raw),
                                           "--part", "static", "--context", str(ctx_ok)],
                                          capture_output=True, text=True)
            self.assertEqual(r_wrong_part.returncode, 2)
            bad = t / "bad.json"
            bad.write_text(json.dumps({**sample_doc, "base": None}))
            r_bad = subprocess.run([sys.executable, str(bench_bin), "--recompare", str(bad), "--part", "runtime"],
                                   capture_output=True, text=True)
            self.assertEqual(r_bad.returncode, 2)

    def test_count_within_measured_noise_passes(self):
        noise = {"metrics": {"layout_sql_statements": {"sigma_pct": 1.0}}}
        res = benchlib.compare(doc({"layout_sql_statements": ([405] * 3, [413] * 3)}), noise)  # +2.0% < 4%
        self.assertEqual(status(res, "layout_sql_statements"), "ok")

    def test_commit_trailer_counts_like_the_pr_body(self):
        ctx = {"body": "", "labels": [], "commit_messages": ["feat: x\n\nPerf-Accepted: viewer_qobjects +1%, zoom"]}
        res = benchlib.compare(doc({"viewer_qobjects": ([1962] * 3, [1970] * 3)}), context=ctx)
        self.assertEqual(status(res, "viewer_qobjects"), "accepted")

    def test_counters_that_follow_load_timing_only_inform(self):
        # A/A runs on CI saw these swing up to 8x within one build (#58).
        for metric in ("startup_qobjects", "startup_sql_statements", "album_open_qobjects",
                       "album_open_sql_statements", "album_sort_qobjects", "album_sort_sql_statements"):
            res = benchlib.compare(doc({metric: ([144] * 3, [1994] * 3)}))
            self.assertEqual(row(res, metric)["class"], "info", metric)
            self.assertFalse(res["failed"], metric)

    # -- fail band: past the fail threshold, Perf-Accepted also needs the owner's label
    def test_past_fail_threshold_needs_the_owner_label_too(self):
        samples = {"rss_steady_mb": ([152.0] * 3, [165.0] * 3)}  # the #47 regression: +13 MB, +8.6%
        bare = benchlib.compare(doc(samples))
        self.assertEqual(status(bare, "rss_steady_mb"), "fail")
        self.assertEqual(row(bare, "rss_steady_mb")["band"], "fail")
        ctx = accepted("Perf-Accepted: rss_steady_mb +9%, timeline heat map")
        self.assertEqual(status(benchlib.compare(doc(samples), context=ctx), "rss_steady_mb"), "fail")
        approved = accepted("Perf-Accepted: rss_steady_mb +9%, timeline heat map", labels=["perf-approved"])
        res = benchlib.compare(doc(samples), context=approved)
        self.assertEqual(status(res, "rss_steady_mb"), "accepted")
        self.assertIn("perf-approved", row(res, "rss_steady_mb")["detail"])

    def test_label_alone_accepts_nothing(self):
        res = benchlib.compare(doc({"rss_steady_mb": ([152.0] * 3, [165.0] * 3)}),
                               context=accepted(labels=["perf-approved"]))
        self.assertEqual(status(res, "rss_steady_mb"), "fail")

    # -- memory, instructions, size: warn band and fail band by policy floor
    def test_memory_bands(self):
        self.assertEqual(status(benchlib.compare(doc({"rss_steady_mb": ([150.0], [151.0])})), "rss_steady_mb"), "ok")
        warn = benchlib.compare(doc({"rss_steady_mb": ([150.0], [154.5])}))  # +3%
        self.assertEqual((status(warn, "rss_steady_mb"), row(warn, "rss_steady_mb")["band"]), ("fail", "warn"))
        fail = benchlib.compare(doc({"rss_steady_mb": ([150.0], [159.0])}))  # +6%
        self.assertEqual(row(fail, "rss_steady_mb")["band"], "fail")

    def test_instruction_and_size_bands(self):
        for metric in ("album_sort_instructions", "binary_size_bytes"):
            self.assertEqual(status(benchlib.compare(doc({metric: ([1000], [1004])})), metric), "ok")  # +0.4%
            warn = benchlib.compare(doc({metric: ([1000], [1010])}))  # +1%
            self.assertEqual(row(warn, metric)["band"], "warn")
            fail = benchlib.compare(doc({metric: ([1000], [1030])}))  # +3%
            self.assertEqual(row(fail, metric)["band"], "fail")

    def test_noise_raises_thresholds_but_never_lowers_them(self):
        self.assertEqual(benchlib.thresholds("rss_steady_mb", {}), {"warn": 1.0, "fail": 5.0})
        noisy = {"metrics": {"rss_steady_mb": {"sigma_pct": 1.5}}}  # 4 sigma = 6%
        self.assertEqual(benchlib.thresholds("rss_steady_mb", noisy), {"warn": 6.0, "fail": 6.0})
        res = benchlib.compare(doc({"rss_steady_mb": ([150.0], [158.0])}), noisy)  # +5.3% < 6%
        self.assertEqual(status(res, "rss_steady_mb"), "ok")

    # -- wall-clock: fails only when past +20% and slower in every round
    def test_consistent_large_slowdown_fails(self):
        res = benchlib.compare(doc({"viewer_next_p50_ms": ([16.0, 16.5, 15.8], [21.0, 22.0, 20.5])}), TIMING_NOISE)
        self.assertEqual(status(res, "viewer_next_p50_ms"), "fail")
        self.assertIn("slower in 3/3 rounds", row(res, "viewer_next_p50_ms")["detail"])

    def test_inconsistent_slowdown_is_reported_only(self):
        res = benchlib.compare(doc({"viewer_next_p50_ms": ([16.0, 25.0, 15.8], [21.0, 22.0, 20.5])}), TIMING_NOISE)
        self.assertEqual(status(res, "viewer_next_p50_ms"), "report")
        self.assertIn("not consistent", row(res, "viewer_next_p50_ms")["detail"])

    def test_small_consistent_slowdown_is_reported_only(self):
        res = benchlib.compare(doc({"viewer_next_p50_ms": ([16.0] * 3, [18.0] * 3)}), TIMING_NOISE)  # +12.5%
        self.assertEqual(status(res, "viewer_next_p50_ms"), "ok")

    def test_one_round_is_never_consistent(self):
        res = benchlib.compare(doc({"viewer_next_p50_ms": ([16.0], [30.0])}), TIMING_NOISE)
        self.assertEqual(status(res, "viewer_next_p50_ms"), "report")

    def test_timing_regression_can_be_accepted_with_label(self):
        ctx = accepted("Perf-Accepted: viewer_next_p50_ms +40%, decodes full-size for zoom", labels=["perf-approved"])
        res = benchlib.compare(doc({"viewer_next_p50_ms": ([16.0] * 3, [21.0] * 3)}), TIMING_NOISE, context=ctx)
        self.assertEqual(status(res, "viewer_next_p50_ms"), "accepted")

    # -- limits, sanity and modules
    def test_absolute_limits_fail_and_cannot_be_accepted(self):
        ctx = accepted("Perf-Accepted: idle_hidden_cpu_percent +100%, x",
                       "Perf-Accepted: album_sort_call_p50_ms +100%, y", labels=["perf-approved"])
        res = benchlib.compare(doc({"idle_hidden_cpu_percent": ([], [1.5]),
                                    "album_sort_call_p50_ms": ([300.0] * 3, [400.0] * 3)}), context=ctx)
        self.assertEqual(status(res, "idle_hidden_cpu_percent"), "fail")
        self.assertEqual(status(res, "album_sort_call_p50_ms"), "fail")
        self.assertIn("above limit 250", row(res, "album_sort_call_p50_ms")["detail"])

    def test_freed_memory_malloc_keeps_holding_fails_the_head(self):
        # #138: a catalog reload in another thread's malloc arena left the old snapshot held.
        ok = benchlib.compare(doc({"malloc_free_held_mb": ([7.5, 7.6, 7.4], [7.9, 19.3, 8.1])}))
        self.assertEqual(status(ok, "malloc_free_held_mb"), "ok")  # one outlier round is not the median
        held = benchlib.compare(doc({"malloc_free_held_mb": ([7.5, 7.6, 7.4], [45.9, 46.0, 8.0])}),
                                context=accepted("Perf-Accepted: malloc_free_held_mb +600%, x", labels=["perf-approved"]))
        self.assertEqual(status(held, "malloc_free_held_mb"), "fail")
        self.assertIn("above limit 24", row(held, "malloc_free_held_mb")["detail"])
        # A head that didn't report it, in every run or in some, fails instead of passing.
        missing = benchlib.compare(doc({"malloc_free_held_mb": ([7.5, 7.6, 7.4], [None, None, None])}))
        self.assertEqual(status(missing, "malloc_free_held_mb"), "fail")
        partial = benchlib.compare(doc({"malloc_free_held_mb": ([7.5, 7.6, 7.4], [7.9, None, None])}))
        self.assertEqual(status(partial, "malloc_free_held_mb"), "fail")
        self.assertIn("measured in 1 of 3 head runs", row(partial, "malloc_free_held_mb")["detail"])
        # An older base without the probe's malloc stats doesn't matter: the limit is on the head.
        old_base = benchlib.compare(doc({"malloc_free_held_mb": ([None] * 3, [7.9, 8.0, 8.1])}))
        self.assertEqual(status(old_base, "malloc_free_held_mb"), "ok")

    def test_one_preempted_album_call_does_not_fail(self):
        res = benchlib.compare(doc({"album_sort_call_p50_ms": ([20.0, 22.0, 21.0], [24.0, 230.0, 21.0])}), TIMING_NOISE)
        self.assertEqual(status(res, "album_sort_call_p50_ms"), "ok")

    def test_idle_is_gated_on_the_head_alone(self):
        res = benchlib.compare(doc({"idle_unfocused_wakeups": ([], [2.0]), "idle_unfocused_cpu_percent": ([], [0.01])}))
        self.assertFalse(res["failed"])
        res = benchlib.compare(doc({"idle_unfocused_wakeups": ([], [40.0])}))
        self.assertEqual(status(res, "idle_unfocused_wakeups"), "fail")

    def test_new_qt_module_is_past_the_fail_threshold(self):
        head = {"qt": MODULES["qt"] + ["libQt6Multimedia.so"], "system": MODULES["system"] + ["libpulse.so"]}
        res = benchlib.compare(doc(head_modules=head))
        self.assertEqual(status(res, "startup_modules.qt"), "fail")
        self.assertIn("libQt6Multimedia.so", row(res, "startup_modules.qt")["detail"])
        self.assertEqual(status(res, "startup_modules.system"), "ok")
        ctx = accepted("Perf-Accepted: startup_modules.qt +1%, x")
        self.assertEqual(status(benchlib.compare(doc(head_modules=head), context=ctx), "startup_modules.qt"), "fail")
        ctx["labels"] = ["perf-approved"]
        self.assertEqual(status(benchlib.compare(doc(head_modules=head), context=ctx), "startup_modules.qt"), "accepted")

    def test_dropped_and_unstable_modules_pass(self):
        unstable = {"qt": MODULES["qt"] + sorted(benchlib.UNSTABLE_MODULES), "system": MODULES["system"]}
        self.assertFalse(benchlib.compare(doc(head_modules=unstable))["failed"])
        fewer = {"qt": MODULES["qt"][:1], "system": []}
        self.assertFalse(benchlib.compare(doc(head_modules=fewer))["failed"])

    def test_sanity_failures_fail_and_cannot_be_accepted(self):
        res = benchlib.compare(doc(sanity=["head: full run failed: timed out"]),
                               context=accepted(labels=["perf-approved"]))
        self.assertTrue(res["failed"])
        self.assertEqual(status(res, "sanity"), "fail")

    def test_require_all_fails_when_any_gated_metric_or_startup_modules_is_missing(self):
        missing_static = benchlib.compare(doc({"binary_size_bytes": ([100], [100])}, parts=["static"]),
                                          require_all=True)
        self.assertTrue(missing_static["failed"])
        self.assertEqual(status(missing_static, "layout_recompute_instructions"), "fail")
        self.assertEqual(status(missing_static, "gui_watchdog_stalls"), "skip")

        no_mods = doc({"rss_steady_mb": ([150.0], [150.0])}, parts=["runtime"])
        no_mods["startup_modules"] = {}
        res = benchlib.compare(no_mods, require_all=True)
        self.assertTrue(res["failed"])
        self.assertEqual(status(res, "startup_modules.qt"), "fail")

        # bin/bench normalizes an absent startup_modules probe to {'qt': [], 'system': []}.
        empty_mods = doc({"rss_steady_mb": ([150.0], [150.0])}, parts=["runtime"])
        empty_mods["startup_modules"] = {"base": {"qt": [], "system": []}, "head": {"qt": [], "system": []}}
        res_empty = benchlib.compare(empty_mods, require_all=True)
        self.assertTrue(res_empty["failed"])
        self.assertEqual(status(res_empty, "startup_modules.qt"), "fail")

    def test_sanity_checks(self):
        ok = {"mode": "full", "assets": 10, "albums": {"albums": 3}, "watchdog": {"enabled": False}}
        self.assertEqual(benchlib.sanity_failures([ok], 10), [])
        bad = {"mode": "full", "assets": 9, "error": "boom", "child_processes": [123], "viewer": {"errors": 2},
               "scroll": {"timeouts": 1}, "albums": {"albums": 0}, "startup": {"visible_thumb_errors": 4}}
        problems = "\n".join(benchlib.sanity_failures([bad], 10))
        for needle in ("run failed: boom", "child processes", "showed 9 assets", "4 visible thumbnails",
                       "viewer: 2 steps", "scroll: 1 samples", "no albums"):
            self.assertIn(needle, problems)
        stalled = {"mode": "full", "assets": 10, "albums": {"albums": 3},
                   "watchdog": {"enabled": True, "threshold_ms": 16, "stall_count": 1,
                                "stalls": [{"stage": "fling", "elapsed_ms": 42.5}]}}
        self.assertIn("42.5 ms in fling", benchlib.sanity_failures([stalled], 10)[0])
        self.assertIn("not enabled", benchlib.sanity_failures([ok], 10, require_watchdog=True)[0])

    # -- reporting details
    def test_new_metric_on_an_older_base_is_reported_not_failed(self):
        res = benchlib.compare(doc({"viewer_qobjects": ([], [1962] * 3), "viewer_decode_instructions": ([], [5])}))
        self.assertEqual(status(res, "viewer_qobjects"), "new")
        self.assertFalse(res["failed"])

    def test_missing_required_head_measurement_fails(self):
        res = benchlib.compare(doc({"rss_steady_mb": ([150.0], [])}))
        self.assertEqual(status(res, "rss_steady_mb"), "fail")

    def test_improvements_pass(self):
        res = benchlib.compare(doc({"rss_steady_mb": ([150.0], [120.0]), "startup_qobjects": ([4592], [4000]),
                                    "viewer_next_p50_ms": ([16.0] * 3, [8.0] * 3)}))
        self.assertFalse(res["failed"])

    def test_budget_is_flagged_not_failed(self):
        res = benchlib.compare(doc({"rss_steady_mb": ([200.0], [200.0])}))
        self.assertEqual(status(res, "rss_steady_mb"), "ok")
        self.assertIn("OVER BUDGET (168)", row(res, "rss_steady_mb")["detail"])

    def test_notes_for_unused_and_malformed_perf_accepted_and_changed_fixture(self):
        d = doc({"rss_steady_mb": ([150.0], [150.0])})
        d["head"]["fixture"]["content_hash"] = "g"
        res = benchlib.compare(d, context=accepted("Perf-Accepted: rss_steady_mb +3%, not needed",
                                                   "Perf-Accepted: oops"))
        notes = "\n".join(res["notes"])
        self.assertIn("didn't regress here: rss_steady_mb", notes)
        self.assertIn("malformed", notes)
        self.assertIn("fixture differs", notes)

    def test_report_lists_rows_and_result(self):
        text = benchlib.format_comparison(benchlib.compare(doc({"rss_steady_mb": ([150.0], [150.0])})), "abc", "def")
        self.assertIn("RESULT: PASS", text)
        self.assertIn("rss_steady_mb", text)


class DriftTests(unittest.TestCase):
    def test_overlapping_counts_do_not_create_drift(self):
        res = benchlib.compare(doc({"viewer_qobjects": ([100, 100, 200], [120] * 3)}), mode="drift")
        self.assertEqual(status(res, "viewer_qobjects"), "report")
        self.assertEqual(benchlib.drift_rows(res), [])

    def test_drift_below_the_pr_timing_fail_band_is_still_tracked(self):
        noise = {"metrics": {"viewer_next_p50_ms": {"runs": 16, "sigma_pct": 1.583}}}
        res = benchlib.compare(doc({"viewer_next_p50_ms": ([100.0] * 3, [115.0] * 3)}), noise, mode="drift")
        self.assertEqual(status(res, "viewer_next_p50_ms"), "drift")

    def test_drift_mode_lists_large_drift_without_failing(self):
        d = doc({"rss_steady_mb": ([150.0], [170.0]),          # +13%: drift
                 "startup_qobjects": ([4592], [4800]),         # +4.5%: below the drift line
                 "viewer_next_p50_ms": ([16.0] * 3, [17.0] * 3)})
        res = benchlib.compare(d, mode="drift")
        self.assertFalse(res["failed"])
        self.assertEqual(status(res, "rss_steady_mb"), "drift")
        self.assertEqual(status(res, "startup_qobjects"), "ok")
        self.assertEqual([r["metric"] for r in benchlib.drift_rows(res)], ["rss_steady_mb"])

    def test_drift_mode_still_fails_on_limits_and_sanity(self):
        res = benchlib.compare(doc({"idle_hidden_cpu_percent": ([], [2.0])}, sanity=["head: x"]), mode="drift")
        self.assertTrue(res["failed"])

    def test_perf_debt_issue_lists_drift_and_reasons(self):
        rows = [{"metric": "rss_steady_mb", "base": 150.0, "head": 170.0, "change_pct": 13.3}]
        commits = [{"sha": "a" * 40, "message": "feat(viewer): zoom (#61)\n\nPerf-Accepted: rss_steady_mb +4%, zoom tiles"},
                   {"sha": "b" * 40, "message": "fix(grid): x (#62)"}]
        issue = benchlib.perf_debt_issue("c" * 40, "d" * 40, rows, commits)
        self.assertEqual(issue["title"], "Performance drift since cccccccccccc")
        self.assertIn("| rss_steady_mb | 150 | 170 | +13.3% |", issue["body"])
        self.assertIn("`aaaaaaaaaaaa` feat(viewer): zoom (#61): rss_steady_mb +4%, zoom tiles", issue["body"])
        self.assertNotIn("bbbbbbbbbbbb", issue["body"])
        empty = benchlib.perf_debt_issue("c" * 40, "d" * 40, rows, commits[1:])
        self.assertIn("None recorded", empty["body"])

    def test_merge_perf_debt_body_keeps_human_text(self):
        rows = [{"metric": "rss_steady_mb", "base": 150.0, "head": 170.0, "change_pct": 13.3}]
        fresh = benchlib.perf_debt_issue("c" * 40, "d" * 40, rows, [])["body"]
        newer = benchlib.perf_debt_issue("c" * 40, "e" * 40, rows, [])["body"]
        human = "## Triage\n\n- Size: size:S\n"
        self.assertEqual(benchlib.merge_perf_debt_body("", fresh), fresh)
        appended = benchlib.merge_perf_debt_body(human, fresh)  # an issue with no markers yet
        self.assertTrue(appended.startswith(human.rstrip()))
        self.assertIn(fresh, appended)
        again = benchlib.merge_perf_debt_body(appended + "\n\nHuman note after.", newer)
        self.assertTrue(again.startswith(human.rstrip()))
        self.assertTrue(again.endswith("Human note after."))
        self.assertIn("`eeeeeeeeeeee`", again)
        self.assertNotIn("`dddddddddddd`", again)
        self.assertEqual(again.count(benchlib.PERF_DEBT_START), 1)


class CalibrationTests(unittest.TestCase):
    def test_noise_from_aa_runs(self):
        runs = [benchlib.compare(doc({"rss_steady_mb": ([150.0], [150.0 * (1 + d / 100)]),
                                      "viewer_next_p50_ms": ([16.0] * 3, [h] * 3)}))
                for d, h in ((1.0, 16.5), (-1.0, 15.0), (0.0, 16.2))]
        noise = benchlib.calibrate(runs)
        self.assertEqual(noise["runs"], 3)
        rss = noise["metrics"]["rss_steady_mb"]
        self.assertEqual(rss["runs"], 3)
        self.assertAlmostEqual(rss["max_abs_pct"], 1.0, places=2)
        self.assertAlmostEqual(rss["sigma_pct"], 0.816, places=2)
        self.assertEqual(noise["metrics"]["viewer_next_p50_ms"]["consistently_slower_runs"], 2)
        table = benchlib.format_noise(noise)
        self.assertIn("| rss_steady_mb | memory | 3 | 0.82 | 1.00 | 3.26 | 5.00 |", table)

    def test_pct_change_edges(self):
        self.assertEqual(benchlib.pct_change(0, 0), 0.0)
        self.assertTrue(math.isinf(benchlib.pct_change(0, 3)))
        self.assertAlmostEqual(benchlib.pct_change(200, 210), 5.0)


if __name__ == "__main__":
    unittest.main()
