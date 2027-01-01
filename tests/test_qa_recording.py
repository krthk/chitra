"""scripts/recording_report.py: what the recording's report flags, from synthetic sessions."""
from pathlib import Path
import importlib.util
import json
import subprocess
import sys
import tempfile
from datetime import datetime
import unittest
import unittest.mock

ROOT = Path(__file__).resolve().parents[1]
REPORT = ROOT / "scripts" / "recording_report.py"
HOST = "testhost"


def report_module():
    spec = importlib.util.spec_from_file_location("recording_report", REPORT)
    module = importlib.util.module_from_spec(spec)
    sys.modules["recording_report"] = module  # dataclasses look their module up
    spec.loader.exec_module(module)
    return module


def session(sid, commit, wall, installed=True, host=HOST, pid=100):
    return {"ev": "session", "s": sid, "t": 0, "wall": wall, "commit": commit, "version": "0.9",
            "installed": installed, "host": host, "pid": pid}


def clicks(sid, target, frames, start=1000.0):
    return [{"ev": "input", "s": sid, "t": start + i * 500, "kind": "click", "target": target,
             "repeat": False, "frame_ms": ms} for i, ms in enumerate(frames)]


class RecordingReportTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.dir = Path(temp.name)

    def write(self, day, events, torn=""):
        with (self.dir / f"{day}.jsonl").open("a") as f:
            for e in events:
                f.write(json.dumps(e) + "\n")
            f.write(torn)

    def run_report(self, *args):
        out = subprocess.run([sys.executable, str(REPORT), "--dir", str(self.dir), "--host", HOST, "--no-coredumps",
                              *args], capture_output=True, text=True, check=True)
        return out.stdout

    def section(self, text, title):
        start = text.index(title)
        end = text.find("\n## ", start + 1)
        return text[start:end if end >= 0 else None]

    def seed(self):
        old_notice = {"ev": "notice", "s": "aaaa0001", "t": 9000, "text": "Synced.", "len": 7}
        # The earlier build: two sessions, both quit.
        for sid, wall in (("aaaa0001", "2026-12-01T10:00:00+05:30"), ("aaaa0002", "2026-12-02T10:00:00+05:30")):
            self.write("2026-12-01", [session(sid, "1111111", wall)]
                       + clicks(sid, "sidebar/navRecent", [20, 21, 22, 19, 20, 23])
                       + clicks(sid, "grid/photoTile", [30, 31, 29, 30, 32, 30], start=5000)
                       + [dict(old_notice, s=sid), {"ev": "quit", "s": sid, "t": 10000}])
        # The newest: navRecent got three times slower, photoTile moved within the noise.
        new_notice = {"ev": "notice", "s": "bbbb0001", "t": 9000,
                      "text": "A brand new notice that says far more than anybody wants to read in one line.",
                      "len": 79}
        self.write("2026-12-10", [session("bbbb0001", "2222222", "2026-12-10T10:00:00+05:30")]
                   + clicks("bbbb0001", "sidebar/navRecent", [60, 65, 70, 62, 66, 61])
                   + clicks("bbbb0001", "grid/photoTile", [31, 33, 30, 34, 32, 33], start=5000)
                   + [new_notice, dict(old_notice, s="bbbb0001"), {"ev": "quit", "s": "bbbb0001", "t": 10000}])
        # Not counted by default: a build from a checkout, and another computer.
        self.write("2026-12-11", [session("cccc0001", "3333333", "2026-12-11T11:00:00+05:30", installed=False)]
                   + clicks("cccc0001", "sidebar/navRecent", [500] * 6) + [{"ev": "quit", "s": "cccc0001", "t": 9e3}])
        self.write("2026-12-11", [session("dddd0001", "4444444", "2026-12-11T12:00:00+05:30", host="elsewhere")])
        # A session of the newest build that never quit, cut off mid-line.
        self.write("2026-12-11", [session("bbbb0002", "2222222", "2026-12-11T10:00:00+05:30", pid=4242),
                                  {"ev": "mark", "s": "bbbb0002", "t": 2000},
                                  {"ev": "busy", "s": "bbbb0002", "t": 1500, "ms": 40.0},
                                  {"ev": "future_kind", "s": "bbbb0002", "t": 1600}],
                   torn='{"ev":"input","s":"bbbb0002","t":21')

    def test_builds_that_recorded_no_commit_are_told_apart_by_their_install_path(self):
        for day, sid, sha in (("2026-12-01", "aaaa0001", "1" * 12), ("2026-12-02", "bbbb0001", "2" * 12)):
            info = session(sid, "", f"{day}T10:00:00+05:30")
            info["exe"] = f"/opt/x/lib/chitra/releases/1700000000000-{sha}/bin/chitra"
            self.write(day, [info, {"ev": "quit", "s": sid, "t": 10000}])
        text = self.run_report()
        builds = self.section(text, "## Sessions")
        self.assertIn("1" * 12, builds)
        self.assertIn("2" * 12, builds)
        self.assertNotIn("Only one build recorded", text)

    def test_flags_what_got_slower_and_not_noise(self):
        self.seed()
        worse = self.section(self.run_report(), "## What got worse")
        rows = {line.split("|")[2].strip(): line for line in worse.splitlines() if line.startswith("|")}
        self.assertIn("**worse**", rows["click sidebar/navRecent"])
        self.assertNotIn("**worse**", rows["click grid/photoTile"])
        self.assertIn("2222222", worse)
        # New text is listed; text seen before isn't.
        new_texts = self.section(worse, "### Notices, errors and Qt warnings new")
        self.assertIn("A brand new notice", new_texts)
        self.assertNotIn("Synced.", new_texts)

    def test_reports_sessions_that_did_not_quit_and_marks(self):
        self.seed()
        text = self.run_report()
        sessions = self.section(text, "## Sessions")
        self.assertIn("`bbbb0002`", sessions)
        self.assertNotIn("`bbbb0001`", sessions)
        self.assertNotIn("3333333", sessions)  # a checkout's build
        self.assertNotIn("4444444", sessions)  # another computer
        marks = self.section(text, "## Around each mark")
        self.assertIn("GUI thread busy 40 ms", marks)
        self.assertIn("**long**", self.section(text, "## Text"))

    def test_all_builds_adds_checkouts(self):
        self.seed()
        self.assertIn("3333333", self.section(self.run_report("--all-builds"), "## Sessions"))

    def test_newest_build_summary_needs_no_earlier_build(self):
        sid = "eeee0001"
        self.write("2026-12-12", [session(sid, "5555555", "2026-12-12T10:00:00+05:30"),
                                  {"ev": "milestone", "s": sid, "t": -50, "name": "main"},
                                  {"ev": "milestone", "s": sid, "t": 250, "name": "first_frame"},
                                  {"ev": "image", "s": sid, "t": 400, "tier": "display", "from": "disk", "ms": 18.0},
                                  {"ev": "image", "s": sid, "t": 900, "tier": "display", "from": "disk", "ms": 42.0},
                                  # Not shown: counted, not timed.
                                  {"ev": "image", "s": sid, "t": 950, "tier": "display", "from": "disk", "ms": 900.0,
                                   "ok": False},
                                  {"ev": "image", "s": sid, "t": 960, "tier": "display", "from": "disk", "ms": 700.0,
                                   "ok": False, "placeholder": True},
                                  {"ev": "busy", "s": sid, "t": 1000, "ms": 25.0},
                                  {"ev": "frames", "s": sid, "t": 1100, "n": 11, "ms": 180, "late": 1,
                                   "worst_ms": 33.0, "hz": 60},
                                  {"ev": "mem", "s": sid, "t": 2000, "rss_mb": 140, "hwm_mb": 151},
                                  {"ev": "quit", "s": sid, "t": 3600000}])
        text = self.run_report()
        self.assertIn("nothing to compare yet", text)
        rows = {line.split("|")[1].strip(): [c.strip() for c in line.split("|")[2:6]]
                for line in self.section(text, "## How the newest build does").splitlines() if line.startswith("| ")}
        self.assertEqual(rows["start to first frame (ms)"], ["1", "300", "300", "300"])
        image = rows["image: display from disk (ms; failed 1, placeholders 1)"]
        self.assertEqual(image[0], "2")
        self.assertEqual(image[3], "42")
        self.assertEqual(rows["peak memory per session (MB)"][3], "151")
        self.assertIn("1.0 an hour", " ".join(rows))
        self.assertIn("10.0% of frames late", " ".join(rows))

    def test_since_keeps_sessions_begun_before_it(self):
        # bbbb0003 began on the 1st and went on into the 3rd; aaaa0003 ended on the 1st.
        self.write("2026-12-01", [session("aaaa0003", "1111111", "2026-12-01T09:00:00+05:30"),
                                  {"ev": "mark", "s": "aaaa0003", "t": 1000},
                                  session("bbbb0003", "2222222", "2026-12-01T23:00:00+05:30"),
                                  {"ev": "busy", "s": "bbbb0003", "t": 500, "ms": 12.0}])
        self.write("2026-12-03", [{"ev": "busy", "s": "bbbb0003", "t": 1500, "ms": 40.0},
                                  {"ev": "mark", "s": "bbbb0003", "t": 2000}])
        text = self.run_report("--since", "2026-12-02")
        sessions = self.section(text, "## Sessions")
        self.assertIn("`bbbb0003`", sessions)
        self.assertIn("2222222", sessions)
        self.assertNotIn("aaaa0003", text)
        marks = self.section(text, "## Around each mark")
        self.assertIn("GUI thread busy 40 ms", marks)
        self.assertNotIn("12 ms", marks)  # before the cutoff

    def test_since_counts_hours_over_what_it_kept(self):
        # Ten hours on the 1st, then one more on the 3rd, with two long passes of the loop.
        sid = "abcd0001"
        hour = 3_600_000
        self.write("2026-12-01", [session(sid, "1111111", "2026-12-01T09:00:00+05:30"),
                                  {"ev": "busy", "s": sid, "t": 10 * hour - 1000, "ms": 9.0}])
        self.write("2026-12-03", [{"ev": "busy", "s": sid, "t": 10 * hour, "ms": 20.0},
                                  {"ev": "busy", "s": sid, "t": 11 * hour, "ms": 30.0},
                                  {"ev": "quit", "s": sid, "t": 11 * hour}])
        health = self.section(self.run_report("--since", "2026-12-02"), "## How the newest build does")
        self.assertIn("1 sessions, 1.0 hours", health)
        self.assertIn("2.0 an hour", health)
        # Without --since it counts from the start.
        self.assertIn("1 sessions, 11.0 hours", self.section(self.run_report(), "## How the newest build does"))

    def test_core_dumps_match_the_sessions_own_process(self):
        rr = report_module()
        s = rr.Session("abcd0002", info={"pid": 4242, "wall": "2026-12-11T10:00:00+05:30"})
        started_us = s.wall.timestamp() * 1e6
        dumps = {4242: [{"pid": 4242, "exe": "/usr/bin/bash", "time": started_us + 5e6, "sig": 11},
                        {"pid": 4242, "exe": "/usr/bin/chitra", "time": started_us - 5e6, "sig": 6},
                        {"pid": 4242, "exe": "/usr/bin/chitra", "time": started_us + 9e6, "sig": 11}],
                 7: [{"pid": 7, "exe": "/usr/bin/chitra", "time": started_us + 1e6, "sig": 11}]}
        self.assertEqual(rr.dump_of(s, dumps)["time"], started_us + 9e6)
        self.assertIsNone(rr.dump_of(s, {4242: dumps[4242][:2]}))  # another program; an earlier chitra
        self.assertIsNone(rr.dump_of(rr.Session("x", info={"pid": 7}), dumps))  # no start to compare

    def test_core_dumps_only_for_this_computer(self):
        self.seed()
        rr = report_module()
        asked = []
        rr.coredumps = lambda: asked.append(1) or {}
        rr.local_host = lambda: "thiscomputer"
        rr.report(self.dir, None, HOST, False, True)
        self.assertEqual(asked, [])  # testhost's sessions, read elsewhere
        rr.local_host = lambda: HOST
        wall = datetime.fromisoformat("2026-12-11T10:00:00+05:30").timestamp() * 1e6
        rr.coredumps = lambda: {4242: [{"pid": 4242, "exe": "/opt/x/chitra", "time": wall + 60e6, "sig": 11}]}
        sessions = self.section(rr.report(self.dir, None, HOST, False, True), "## Sessions")
        self.assertIn("core dump: /opt/x/chitra signal 11", sessions)

    def test_failed_images_are_counted_not_timed(self):
        # Six 80 ms loads before; six 80 ms loads and six quick failures now: no faster, two failures more.
        def images(sid, ok_ms, failed_ms, placeholders=0):
            return ([{"ev": "image", "s": sid, "t": 100 + i, "tier": "thumb", "from": "disk", "ms": ms, "ok": True}
                     for i, ms in enumerate(ok_ms)]
                    + [{"ev": "image", "s": sid, "t": 200 + i, "tier": "thumb", "from": "disk", "ms": ms, "ok": False,
                        "placeholder": i < placeholders} for i, ms in enumerate(failed_ms)])
        self.write("2026-12-01", [session("aaaa0010", "1111111", "2026-12-01T10:00:00+05:30")]
                   + images("aaaa0010", [80.0] * 6, []) + [{"ev": "quit", "s": "aaaa0010", "t": 9999}])
        self.write("2026-12-10", [session("bbbb0010", "2222222", "2026-12-10T10:00:00+05:30")]
                   + images("bbbb0010", [80.0] * 6, [10.0] * 6, placeholders=4)
                   + [{"ev": "quit", "s": "bbbb0010", "t": 9999}])
        worse = self.section(self.run_report(), "### Images")
        row = next(line for line in worse.splitlines() if "thumb from disk" in line)
        cells = [c.strip() for c in row.split("|")[1:-1]]
        self.assertEqual(cells[2], "6/6")  # only the images shown are timed
        self.assertEqual(cells[3], "80 → 80")
        self.assertEqual(cells[6:8], ["0 → 2", "0 → 4"])

    def test_quick_loads_that_got_slower_are_flagged(self):
        # #715: all thumbnails took about 20 ms, and now take 45. Only the slow ones have an event of their own.
        for day, sid, commit, steps in (("2026-12-01", "aaaa0012", "1111111", {"12-16": 200, "16-24": 900}),
                                        ("2026-12-10", "bbbb0012", "2222222", {"24-32": 100, "32-48": 700})):
            self.write(day, [session(sid, commit, f"{day}T10:00:00+05:30"),
                             {"ev": "loads", "s": sid, "t": 500, "tier": "thumb", "from": "disk", "ms": steps},
                             {"ev": "loads", "s": sid, "t": 500, "tier": "preview", "from": "disk", "ms": {"4-6": 50}},
                             {"ev": "image", "s": sid, "t": 600, "tier": "thumb", "from": "disk", "ms": 9, "ok": False},
                             {"ev": "quit", "s": sid, "t": 9999}])
        rows = {line.split("|")[2].strip(): line
                for line in self.section(self.run_report(), "### Images").splitlines() if line.startswith("|")}
        thumbs = rows["thumb from disk, quick ones too"]
        self.assertIn("**worse**", thumbs)
        self.assertIn("1100/800", thumbs)
        self.assertIn("20 → 40", thumbs)
        self.assertIn("1 → 1", thumbs)  # the failures, which are not among the loads
        self.assertNotIn("**worse**", rows["preview from disk, quick ones too"])

    def test_marks_newest_first_across_sessions(self):
        # Two sessions at once: the older one's mark came last.
        self.write("2026-12-11", [session("aaaa0011", "1111111", "2026-12-11T10:00:00+05:30"),
                                  {"ev": "mark", "s": "aaaa0011", "t": 3_600_000},
                                  session("bbbb0011", "1111111", "2026-12-11T10:30:00+05:30", pid=101),
                                  {"ev": "mark", "s": "bbbb0011", "t": 60_000}])
        marks = self.section(self.run_report(), "## Around each mark")
        self.assertLess(marks.index("### 2026-12-11 11:00:00"), marks.index("### 2026-12-11 10:31:00"))

    def test_relative_state_home_is_ignored(self):
        rr = report_module()
        env = {"HOME": str(self.dir), "XDG_STATE_HOME": "relative/state"}
        with unittest.mock.patch.dict("os.environ", env, clear=True):
            self.assertEqual(rr.default_dir(), self.dir / ".local/state/chitra/recording")
        env["XDG_STATE_HOME"] = str(self.dir / "state")
        with unittest.mock.patch.dict("os.environ", env, clear=True):
            self.assertEqual(rr.default_dir(), self.dir / "state/chitra/recording")

    def test_only_the_reported_sessions_are_read(self):
        # Two sessions of this computer's installed build, one per day; one of another
        # computer and one of a checkout on the same days; one begun before --since.
        self.write("2026-12-01", [session("aaaa0012", "1111111", "2026-12-01T10:00:00+05:30"),
                                  session("eeee0012", "1111111", "2026-12-01T23:00:00+05:30")]
                   + clicks("aaaa0012", "a", [10.0] * 3) + clicks("eeee0012", "e", [10.0] * 2))
        self.write("2026-12-02", [session("bbbb0012", "1111111", "2026-12-02T10:00:00+05:30"),
                                  session("cccc0012", "1111111", "2026-12-02T10:00:00+05:30", host="elsewhere"),
                                  session("dddd0012", "1111111", "2026-12-02T10:00:00+05:30", installed=False)]
                   + clicks("bbbb0012", "b", [10.0] * 2) + clicks("cccc0012", "c", [10.0] * 4)
                   + clicks("dddd0012", "d", [10.0] * 5) + clicks("eeee0012", "e", [10.0] * 1, start=9e7))
        rr = report_module()
        keep = lambda info: rr.wanted(info, HOST, False)
        loaded = rr.load(self.dir, None, keep)
        self.assertEqual(sorted(loaded), ["aaaa0012", "bbbb0012", "eeee0012"])
        self.assertEqual(len(loaded["aaaa0012"].events), 3)
        self.assertEqual(loaded["eeee0012"].info["wall"], "2026-12-01T23:00:00+05:30")
        loaded = rr.load(self.dir, datetime.fromisoformat("2026-12-02").date(), keep)
        self.assertEqual(sorted(loaded), ["bbbb0012", "eeee0012"])
        self.assertEqual(len(loaded["eeee0012"].events), 1)  # only what was written since
        self.assertTrue(loaded["eeee0012"].trimmed)
        self.assertFalse(loaded["bbbb0012"].trimmed)
        everything = rr.load(self.dir, None, lambda info: rr.wanted(info, "elsewhere", True))
        self.assertEqual(sorted(everything), ["cccc0012"])

    def test_inputs_that_stop_drawing_are_worse(self):
        # The newest build stopped drawing after a third of the clicks on navRecent.
        for sid, commit, wall, frames in (
                ("aaaa0009", "1111111", "2026-12-01T10:00:00+05:30", [20.0] * 12),
                ("bbbb0009", "2222222", "2026-12-10T10:00:00+05:30", [20.0] * 8 + [None] * 4)):
            self.write(wall[:10], [session(sid, commit, wall)] + clicks(sid, "sidebar/navRecent", frames)
                       + [{"ev": "quit", "s": sid, "t": 99999}])
        text = self.run_report()
        frameless = self.section(text, "### Inputs with no frame within 1 s")
        row = next(line for line in frameless.splitlines() if "navRecent" in line)
        self.assertIn("**worse**", row)
        self.assertIn("0% → 33%", row)
        slowest = self.section(text, "## Slowest interactions")
        row = next(line for line in slowest.splitlines() if "navRecent" in line)
        cells = [c.strip() for c in row.split("|")[1:-1]]
        self.assertEqual(cells[3], "4")  # no frame
        self.assertEqual(cells[6], "no frame")  # the worst

    def test_frameless_targets_rank_by_how_often(self):
        # navAlbums missed one frame and comes first; navPeople, which missed five, must still come before it.
        sid = "cafe0010"
        self.write("2026-12-01", [session(sid, "1111111", "2026-12-01T10:00:00+05:30")]
                   + clicks(sid, "sidebar/navAlbums", [None] + [20.0] * 5)
                   + clicks(sid, "sidebar/navPeople", [None] * 5 + [20.0])
                   + [{"ev": "quit", "s": sid, "t": 99999}])
        slowest = self.section(self.run_report(), "## Slowest interactions")
        order = [t for line in slowest.splitlines() for t in ("navPeople", "navAlbums") if t in line]
        self.assertEqual(order, ["navPeople", "navAlbums"])

    def test_frameless_ties_rank_by_slow_clicks(self):
        # Both missed two frames; navPlaces also drew slowly, so it comes first, though navAlbums drew nothing at all.
        sid = "cafe0011"
        self.write("2026-12-01", [session(sid, "1111111", "2026-12-01T10:00:00+05:30")]
                   + clicks(sid, "sidebar/navAlbums", [None] * 2)
                   + clicks(sid, "sidebar/navPlaces", [None] * 2 + [300.0] * 4)
                   + [{"ev": "quit", "s": sid, "t": 99999}])
        slowest = self.section(self.run_report(), "## Slowest interactions")
        order = [t for line in slowest.splitlines() for t in ("navPlaces", "navAlbums") if t in line]
        self.assertEqual(order, ["navPlaces", "navAlbums"])

    def test_sessions_that_did_not_quit_newest_first(self):
        # The newer build's 10 sessions are all newer than the older build's 10.
        for i in range(20):
            sid = f"cafe{i:04d}"
            commit = "1111111" if i < 10 else "2222222"
            self.write(f"2026-12-{i + 1:02d}", [session(sid, commit, f"2026-12-{i + 1:02d}T10:00:00+05:30"),
                                                {"ev": "mark", "s": sid, "t": 1000}])
        listed = [line.split("`")[1] for line in self.section(self.run_report(), "## Sessions").splitlines()
                  if line.startswith("- `")]
        self.assertEqual(listed, [f"cafe{i:04d}" for i in range(19, 4, -1)])

    def seed_sync(self):
        """Two builds of the app, each with its sync server; the newer one's crawls took longer and its
        thumbnails failed more. Also a checkout's sync server, and another computer's."""
        def server(sid, commit, wall, crawl_ms, thumbs_failed, installed=True, host=HOST):
            events = [dict(session(sid, commit, wall, installed=installed, host=host), proc="sync"),
                      {"ev": "server", "s": sid, "t": -900, "what": "start"}]
            for i, ms in enumerate(crawl_ms):
                events += [{"ev": "run", "s": sid, "t": 1000 * i, "phase": "end", "mode": "incremental",
                            "why": "app", "window": True, "outcome": "done", "ms": ms + 50},
                           {"ev": "zone", "s": sid, "t": 1000 * i, "zone": "PrimarySync", "how": "changes", "ms": ms}]
            events += [{"ev": "download", "s": sid, "t": 9000 + i, "tier": "thumb", "ms": 30.0, "attempt": 1,
                        "outcome": "failed" if i < thumbs_failed else "ok"} for i in range(10)]
            return events + [{"ev": "quit", "s": sid, "t": 99999}]

        self.write("2026-12-01", [session("aaaa0020", "1111111", "2026-12-01T10:00:00+05:30")]
                   + server("5aaa0020", "1111111", "2026-12-01T10:00:01+05:30", [100.0] * 6, 0))
        newer = server("5bbb0020", "2222222", "2026-12-10T10:00:01+05:30", [400.0] * 6, 5)
        newer += [
            # A request iCloud was too busy for, sent again after a wait; one that never got there.
            {"ev": "request", "s": "5bbb0020", "t": 20000, "endpoint": "records/modify", "zone": "PrimarySync",
             "status": 409, "ms": 80.0},
            {"ev": "request", "s": "5bbb0020", "t": 20600, "endpoint": "records/modify", "zone": "PrimarySync",
             "status": 200, "attempt": 2, "backoff_ms": 500.0, "ms": 90.0},
            {"ev": "request", "s": "5bbb0020", "t": 21000, "endpoint": "changes/zone",
             "error": "ConnectionError: network is down", "ms": 3.0},
            {"ev": "request", "s": "5bbb0020", "t": 21500, "endpoint": "records/query", "status": 200, "ms": 40.0},
            {"ev": "skipped", "s": "5bbb0020", "t": 22000, "type": "CPLAsset", "reason": "ValueError", "n": 3,
             "examples": ["AaA", "AbB"], "text": "no assetDate"},
            {"ev": "stall", "s": "5bbb0020", "t": 30000, "what": "downloads", "waited_s": 60},
            {"ev": "exception", "s": "5bbb0020", "t": 31000, "type": "KeyError", "where": "chitra-dl-0",
             "text": "Traceback (most recent call last):\n  File \"threading.py\", line 1012, in _bootstrap_inner\n"
                     "    self.run()\n  File \"downloader.py\", line 77, in fetch\n    sizes[tier]\n"
                     "KeyError: 'x'\n"},
            # The window closed: a run went on alone, then the server left.
            {"ev": "server", "s": "5bbb0020", "t": 40000, "what": "alone", "sync": True, "uploads": False},
            {"ev": "run", "s": "5bbb0020", "t": 40100, "phase": "end", "mode": "incremental", "why": "queued",
             "window": False, "outcome": "done", "ms": 7000.0},
            {"ev": "server", "s": "5bbb0020", "t": 48000, "what": "exit", "why": "done"},
        ]
        self.write("2026-12-10", [session("bbbb0020", "2222222", "2026-12-10T10:00:00+05:30")] + newer)
        # The image index ran after the window closed, and was stopped when the app opened.
        self.write("2026-12-10", [dict(session("1bbb0020", "2222222", "2026-12-10T20:00:00+05:30"), proc="index"),
                                  {"ev": "index", "s": "1bbb0020", "t": 1, "state": "start"},
                                  {"ev": "index", "s": "1bbb0020", "t": 1, "state": "end", "why": "asked_to_stop",
                                   "ms": 600000},
                                  {"ev": "quit", "s": "1bbb0020", "t": 600001}])
        # A sync server that didn't know its commit (no CHITRA_COMMIT), the newest of all: grouped by its
        # version, it mustn't pass for the newest build of the app.
        self.write("2026-12-12", [dict(session("5eee0020", None, "2026-12-12T10:00:00+05:30"), proc="sync"),
                                  {"ev": "quit", "s": "5eee0020", "t": 1000}])
        self.write("2026-12-11", server("5ccc0020", "3333333", "2026-12-11T10:00:00+05:30", [900.0] * 6, 9,
                                        installed=False)
                   + server("5ddd0020", "4444444", "2026-12-11T10:00:00+05:30", [900.0] * 6, 9, host="elsewhere"))

    def test_sync_section_flags_slower_runs_and_failing_downloads(self):
        self.seed_sync()
        text = self.run_report()
        sync = self.section(text, "## Sync")
        runs = self.section(sync, "### Runs and zones")
        row = next(line for line in runs.splitlines() if "changes PrimarySync" in line)
        self.assertIn("**worse**", row)
        self.assertIn("100 → 400", row)
        self.assertIn("2222222", runs)
        downloads = next(line for line in self.section(sync, "### Downloads by tier").splitlines() if "thumb" in line)
        self.assertIn("**worse**", downloads)
        self.assertIn("0% → 50%", downloads)
        # Only installed builds of this computer: the checkout's and the other computer's servers are left out.
        self.assertNotIn("3333333", text)
        self.assertNotIn("4444444", text)
        # The app's newest build stays the newest, with its sync server in its summary.
        health = self.section(text, "## How the newest build does")
        self.assertIn("2222222: 1 sessions", health)
        self.assertIn("sync: changes PrimarySync (ms)", health)
        sessions = self.section(text, "## Sessions")
        row = next(line for line in sessions.splitlines() if "2222222" in line)
        self.assertEqual([c.strip() for c in row.split("|")[3:7]], ["1", "0.0", "1", "1"])

    def test_sync_section_lists_errors_skipped_records_stalls_and_what_went_on_alone(self):
        self.seed_sync()
        sync = self.section(self.run_report(), "## Sync")
        requests = self.section(sync, "### Errors and retries")
        modify = next(line for line in requests.splitlines() if "records/modify" in line)
        self.assertEqual([c.strip() for c in modify.split("|")[1:7]], ["records/modify", "2", "1", "409×1", "1", "500"])
        changes = next(line for line in requests.splitlines() if "changes/zone" in line)
        self.assertIn("ConnectionError: network is down", changes)
        self.assertNotIn("records/query", requests)  # nothing went wrong with it
        skipped = self.section(sync, "### Records left out")
        self.assertIn("| CPLAsset | ValueError | 3 | 1 | AaA, AbB | no assetDate |", skipped)
        stalls = self.section(sync, "### Stalls and exceptions")
        self.assertIn("downloads waited 60 s without moving", stalls)
        # The end of the traceback: where it was raised and why, not the thread's outer frame.
        self.assertIn("KeyError in chitra-dl-0: File \"downloader.py\", line 77, in fetch / sizes[tier] / KeyError: 'x'",
                      stalls)
        alone = self.section(sync, "### While no window was open")
        self.assertIn("| the server went on after the window closed | 1 | sync 1 |", alone)
        self.assertIn("| sync runs with no window open | 1 | done 1; p50 7000 ms", alone)
        self.assertIn("| the server ended | 1 | done 1 |", alone)
        self.assertIn("asked_to_stop 1; p50 10.0 min", alone)

    def sync_server(self, sid, commit, wall, run_ms, partial=None):
        runs = [{"ev": "run", "s": sid, "t": 1000 * i, "phase": "end", "mode": "incremental", "why": "app",
                 "window": True, "outcome": "done", "ms": ms} for i, ms in enumerate(run_ms)]
        if partial is not None:
            runs.append({"ev": "run", "s": sid, "t": 99000, "phase": "end", "mode": "incremental", "why": "queued",
                         "window": False, "outcome": "done", "ms": partial, "partial": True})
        return [dict(session(sid, commit, wall), proc="sync")] + runs + [{"ev": "quit", "s": sid, "t": 99999}]

    def run_row(self, text):
        runs = self.section(self.section(text, "## Sync"), "### Runs and zones")
        return [c.strip() for c in next(line for line in runs.splitlines() if "run incremental" in line).split("|")[1:-1]]

    def test_a_partial_run_is_counted_but_not_timed(self):
        # Recording began during the newest build's last run: its time is only what came after.
        self.write("2026-12-01", [session("aaaa0030", "1111111", "2026-12-01T10:00:00+05:30")]
                   + self.sync_server("5aaa0030", "1111111", "2026-12-01T10:00:01+05:30", [100.0] * 6))
        self.write("2026-12-10", [session("bbbb0030", "2222222", "2026-12-10T10:00:00+05:30")]
                   + self.sync_server("5bbb0030", "2222222", "2026-12-10T10:00:01+05:30", [100.0] * 6,
                                      partial=900000.0))
        text = self.run_report()
        row = self.run_row(text)
        self.assertEqual(row[0], "")  # not worse
        self.assertEqual(row[2], "6/6")
        self.assertNotIn("900000", text)
        alone = self.section(self.section(text, "## Sync"), "### While no window was open")
        self.assertIn("| sync runs with no window open | 1 | done 1;", alone)

    def test_only_runs_and_zone_steps_that_were_done_are_timed(self):
        # The older build's runs were all stopped part way or gave way to a queued sync (100 ms); the
        # newer one's were done (1000 ms).
        def server(sid, commit, wall, ms, outcome, complete):
            events = [dict(session(sid, commit, wall), proc="sync")]
            for i in range(6):
                ended = "yielded" if outcome == "stopped" and i % 2 else outcome
                events += [{"ev": "run", "s": sid, "t": 1000 * i, "phase": "end", "mode": "incremental",
                            "why": "app", "window": ended == "done", "outcome": ended, "ms": ms},
                           dict({"ev": "zone", "s": sid, "t": 1000 * i, "zone": "PrimarySync", "how": "crawl",
                                 "ms": ms, "seen": 10}, **({} if complete else {"complete": False}))]
            return events + [{"ev": "quit", "s": sid, "t": 99999}]

        self.write("2026-12-01", [session("aaaa0032", "1111111", "2026-12-01T10:00:00+05:30")]
                   + server("5aaa0032", "1111111", "2026-12-01T10:00:01+05:30", 100.0, "stopped", False))
        self.write("2026-12-10", [session("bbbb0032", "2222222", "2026-12-10T10:00:00+05:30")]
                   + server("5bbb0032", "2222222", "2026-12-10T10:00:01+05:30", 1000.0, "done", True))
        report = self.section(self.run_report(), "## Sync")
        runs = self.section(report, "### Runs and zones")
        alone = self.section(report, "### While no window was open")
        self.assertIn("| sync runs with no window open | 6 | stopped 3, yielded 3; p50 – ms, max – ms |", alone)
        for step in ("run incremental", "crawl PrimarySync"):
            row = [c.strip() for c in next(line for line in runs.splitlines() if step in line).split("|")[1:-1]]
            self.assertEqual((row[0], row[2], row[3]), ("", "–/6", "– → 1000"))  # nothing earlier to compare with

    def test_a_newer_build_only_a_command_started_is_the_newest_sync(self):
        # The older build ran the app and its server; the newer one only a server `chitra sync` started.
        self.write("2026-12-01", [session("aaaa0031", "1111111", "2026-12-01T10:00:00+05:30")]
                   + self.sync_server("5aaa0031", "1111111", "2026-12-01T10:00:01+05:30", [100.0] * 6))
        self.write("2026-12-10", self.sync_server("5bbb0031", "2222222", "2026-12-10T10:00:00+05:30", [400.0] * 6))
        row = self.run_row(self.run_report())
        self.assertEqual((row[0], row[3]), ("**worse**", "100 → 400"))

    def test_sync_section_without_a_sync_server(self):
        self.seed()
        self.assertIn("_The sync server recorded nothing._", self.section(self.run_report(), "## Sync"))

    def test_nothing_recorded(self):
        self.assertIn("No sessions", self.run_report())


if __name__ == "__main__":
    unittest.main()
