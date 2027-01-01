#!/usr/bin/env python3
"""What Chitra's recording (diagnostics.record) says, as Markdown for an agent to read.
Standard library only.

  recording_report.py [--dir DIR] [--since YYYY-MM-DD] [--all-builds] [--host H] [--no-coredumps]

Reads the JSON lines src/recorder.h describes, from $CHITRA_RECORD_DIR or
~/.local/state/chitra/recording. By default only sessions of the installed app on this
computer count: --all-builds adds builds run from a checkout, --host reads another
computer's sessions (copied here). Sections: sessions per build, what got worse in the
newest build, how the newest build does, the slowest interactions, what led up to each mark (!), notice and error
texts, Qt's warnings, and what the sync server did (its sessions have "proc": "sync"; those of the
image index after the window closed, "proc": "index"). A torn last line or an event kind this script
doesn't know is skipped.
"""
from __future__ import annotations

import argparse
from collections import defaultdict
from dataclasses import dataclass, field
from datetime import date, datetime, timedelta
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import sys

ROWS = 15  # rows per table
SLOW_MS = 50.0  # an input over this, to its frame, is slow
WORSE_RATIO = 1.5  # what got worse: at least this many times the earlier value...
WORSE_MS = 10.0  # ...and at least this much more
MIN_SAMPLES = 5
MIN_FRAMELESS = 10  # inputs of a target before its share without a frame is compared
NO_FRAME_MS = float("inf")  # an input with no frame within 1 s
MARK_WINDOW_MS = 30000.0
LONG_TEXT = 60
# Where the owner's installer puts a build. Its first ones recorded no commit; the path has it.
RELEASE_DIR = re.compile(r"/lib/chitra/releases/\d+-([0-9a-f]{12})/")


@dataclass
class Session:
    sid: str
    info: dict = field(default_factory=dict)
    events: list = field(default_factory=list)
    trimmed: bool = False  # some of its events were before --since and left out

    @property
    def commit(self) -> str:
        if commit := self.info.get("commit"):
            return commit
        release = RELEASE_DIR.search(str(self.info.get("exe") or ""))
        return release[1] if release else self.info.get("version") or "unknown"

    @property
    def proc(self) -> str:
        """app, sync (the sync server) or index (the image index after the window closed)."""
        return self.info.get("proc") or "app"

    @property
    def wall(self) -> datetime | None:
        try:
            return datetime.fromisoformat(self.info["wall"])
        except (KeyError, ValueError, TypeError):
            return None

    def of(self, ev: str) -> list[dict]:
        return [e for e in self.events if e.get("ev") == ev]

    @property
    def quit(self) -> bool:
        return any(e.get("ev") == "quit" for e in self.events)

    @property
    def ended(self) -> bool:
        return any(e.get("ev") == "ended" for e in self.events)

    @property
    def hours(self) -> float:
        """How long the events read cover: from the start, or from the first kept one when
        --since left earlier ones out."""
        times = [e["t"] for e in self.events if isinstance(e.get("t"), (int, float))]
        start = min(times, default=0.0) if self.trimmed else 0.0
        return max(0.0, max(times, default=0.0) - start) / 3_600_000

    def when(self, t: float) -> str:
        """The wall time of an event at t, or t itself when the session's start is unknown."""
        wall = self.wall
        if wall is None:
            return f"t={t / 1000:.1f}s"
        return (wall + timedelta(milliseconds=t)).strftime("%Y-%m-%d %H:%M:%S")


def default_dir() -> Path:
    if os.environ.get("CHITRA_RECORD_DIR"):
        return Path(os.environ["CHITRA_RECORD_DIR"])
    state = os.environ.get("XDG_STATE_HOME", "")
    if not os.path.isabs(state):  # as the app does: a relative one is ignored
        state = str(Path.home() / ".local/state")
    return Path(state) / "chitra/recording"


def wanted(info: dict, host: str, all_builds: bool) -> bool:
    """Whether the report covers a session, by its session line ({} when it has none)."""
    return info.get("host", host) == host and (all_builds or info.get("installed") is True)


def load(directory: Path, since: date | None, keep=lambda info: True) -> dict[str, Session]:
    """The sessions keep(session line) wants with events written on or after since; a session
    that began earlier still gets its session line, from whichever file holds it. Read in two
    passes, a line at a time, so only the kept sessions' events are ever held."""
    files = []
    for path in sorted(directory.glob("*.jsonl")):
        try:
            files.append((path, since is not None and date.fromisoformat(path.stem) < since))
        except ValueError:
            continue

    def events(path: Path):
        with path.open(encoding="utf-8", errors="replace") as f:
            for line in f:
                try:
                    event = json.loads(line)
                except ValueError:
                    continue  # torn: the app stopped mid-write
                if isinstance(event, dict) and isinstance(event.get("s"), str):
                    yield event

    # First the session lines, and which sessions have lines before since.
    infos: dict[str, dict] = {}
    early_sids: set[str] = set()
    for path, early in files:
        with path.open(encoding="utf-8", errors="replace") as f:
            for line in f:
                if '"session"' in line:
                    try:
                        event = json.loads(line)
                    except ValueError:
                        event = None
                    if isinstance(event, dict) and event.get("ev") == "session" and isinstance(event.get("s"), str):
                        infos[event["s"]] = event
                        continue
                if early and (sid := re.search(r'"s":\s*"([0-9a-f]+)"', line)):
                    early_sids.add(sid.group(1))
    kept = {sid for sid, info in infos.items() if keep(info)}
    keep_unknown = keep({})

    # Then the events of the sessions kept.
    sessions: dict[str, Session] = {}
    for path, early in files:
        if early:
            continue
        for event in events(path):
            sid = event["s"]
            if sid not in kept and (sid in infos or not keep_unknown):
                continue
            session = sessions.setdefault(sid, Session(sid))
            if event.get("ev") != "session":
                session.events.append(event)
    for sid, session in sessions.items():
        session.info = infos.get(sid, session.info)
        session.trimmed = sid in early_sids
        session.events.sort(key=lambda e: e.get("t") if isinstance(e.get("t"), (int, float)) else 0)
    return sessions


def chosen(sessions: dict[str, Session], host: str, all_builds: bool) -> list[Session]:
    out = [s for s in sessions.values() if wanted(s.info, host, all_builds)]
    return sorted(out, key=lambda s: s.wall.timestamp() if s.wall else 0)


def percentile(values: list[float], p: float) -> float:
    if not values:
        return float("nan")
    ordered = sorted(values)
    k = (len(ordered) - 1) * p
    lo, hi = int(k), min(int(k) + 1, len(ordered) - 1)
    return ordered[lo] + (ordered[hi] - ordered[lo]) * (k - lo)


def fmt(v: float, digits: int = 0) -> str:
    return "–" if v != v else f"{v:.{digits}f}"


def table(header: list[str], rows: list[list[str]], more: int = 0) -> str:
    if not rows:
        return "_None._\n"
    lines = ["| " + " | ".join(header) + " |", "|" + "---|" * len(header)]
    lines += ["| " + " | ".join(cell.replace("|", "\\|").replace("\n", " ") for cell in row) + " |" for row in rows]
    if more > 0:
        lines.append(f"\n_{more} more not shown._")
    return "\n".join(lines) + "\n"


def input_key(e: dict) -> str:
    kind = e.get("kind", "?")
    target = e.get("target") or "?"
    if kind == "key":
        return f"key {e.get('key', '?')} in {target}"
    return f"{kind} {target}"


def coredumps() -> dict[int, list[dict]]:
    """This computer's core dumps by pid (several: pids are reused)."""
    try:
        out = subprocess.run(["coredumpctl", "list", "--json=short", "--no-pager"], capture_output=True,
                             text=True, timeout=20).stdout
        dumps: dict[int, list[dict]] = defaultdict(list)
        for d in json.loads(out or "[]"):
            if isinstance(d, dict) and "pid" in d:
                dumps[int(d["pid"])].append(d)
        return dumps
    except (OSError, ValueError, subprocess.SubprocessError, TypeError, KeyError):
        return {}


def dump_of(session: Session, dumps: dict[int, list[dict]]) -> dict | None:
    """The core dump of the session's own process: its pid, a chitra executable, and dumped
    after the session began."""
    try:
        pid = int(session.info.get("pid", -1))
    except (TypeError, ValueError):
        return None
    wall = session.wall
    if wall is None:
        return None
    started_us = wall.timestamp() * 1e6
    for d in dumps.get(pid, []):
        exe = str(d.get("exe") or d.get("comm") or "")
        when = d.get("time")
        if os.path.basename(exe) == "chitra" and isinstance(when, (int, float)) and when >= started_us:
            return d
    return None


def builds(sessions: list[Session]) -> list[tuple[str, list[Session]]]:
    """Sessions grouped by build, newest build (by its latest session of the app) last. A build of
    which only the sync server recorded (one that didn't know its commit) never comes last."""
    groups: dict[str, list[Session]] = defaultdict(list)
    for s in sessions:
        groups[s.commit].append(s)

    def newest(group: list[Session]) -> tuple[bool, float]:
        apps = [s for s in group if s.proc == "app"]
        return bool(apps), max((s.wall.timestamp() if s.wall else 0) for s in (apps or group))

    return sorted(groups.items(), key=lambda kv: newest(kv[1]))


def apps(group: list[Session]) -> list[Session]:
    return [s for s in group if s.proc == "app"]


def section_sessions(sessions: list[Session], dumps: dict[int, list[dict]] | None) -> str:
    rows = []
    unquit = []
    for commit, group in reversed(builds(sessions)):
        no_quit = [s for s in group if not s.quit]
        unquit += no_quit
        first = min((s.wall for s in group if s.wall), default=None)
        app = apps(group)
        rows.append([commit, group[0].info.get("version", "?"), str(len(app)),
                     fmt(sum(s.hours for s in app), 1), str(sum(s.proc == "sync" for s in group)),
                     str(sum(s.proc == "index" for s in group)), str(len(no_quit)),
                     str(sum(len(s.of("mark")) for s in group)), first.strftime("%Y-%m-%d") if first else "?"])
    out = "## Sessions\n\n" + table(["build", "version", "sessions", "hours", "sync server", "index after close",
                                     "no quit", "marks", "first"], rows[:ROWS], len(rows) - ROWS)
    if unquit:
        out += "\nSessions that didn't quit (newest first):\n\n"
        lines = []
        unquit.sort(key=lambda s: s.wall.timestamp() if s.wall else 0, reverse=True)
        for s in unquit[:ROWS]:
            how = "ended without quitting" if s.ended else "still open, or not read back yet"
            line = f"- `{s.sid}` {s.when(0)} ({s.commit}{'' if s.proc == 'app' else ', ' + s.proc}): {how}"
            if dumps is not None:
                dump = dump_of(s, dumps)
                if dump:
                    line += f"; core dump: {dump.get('exe') or dump.get('comm', '?')} signal {dump.get('sig', '?')}"
            lines.append(line)
        out += "\n".join(lines) + "\n"
    return out


def worse(old: float, new: float, min_delta: float) -> bool:
    return old == old and new == new and new >= WORSE_RATIO * old and new - old >= min_delta


QUICK = ", quick ones too"  # ends the key of times that count every load; misses are counted under the rest of it


def image_times(group: list[Session]) -> dict[str, list[float]]:
    """Per tier and source: how long images that were shown took (not failures or placeholders)."""
    d: dict[str, list[float]] = defaultdict(list)
    for s in group:
        for e in s.of("image"):
            if isinstance(e.get("ms"), (int, float)) and e.get("ok", True) and not e.get("placeholder"):
                d[f"{e.get('tier', '?')} from {e.get('from', '?')}"].append(float(e["ms"]))
        # Quick thumbnails and previews have no event of their own, only a count per step of time.
        for e in s.of("loads"):
            for step, n in (e.get("ms") or {}).items():
                lo, hi = (float(edge) for edge in step.split("-"))
                d[f"{e.get('tier', '?')} from {e.get('from', '?')}{QUICK}"] += [(lo + hi) / 2] * int(n)
    return d


def image_misses(group: list[Session]) -> dict[str, tuple[int, int]]:
    """Per tier and source: images that failed, and those shown as a placeholder."""
    d: dict[str, list[int]] = defaultdict(lambda: [0, 0])
    for s in group:
        for e in s.of("image"):
            if e.get("placeholder"):
                d[f"{e.get('tier', '?')} from {e.get('from', '?')}"][1] += 1
            elif not e.get("ok", True):
                d[f"{e.get('tier', '?')} from {e.get('from', '?')}"][0] += 1
    return {k: (v[0], v[1]) for k, v in d.items()}


def compare_rows(old: dict[str, list[float]], new: dict[str, list[float]], min_delta: float) -> list[list[str]]:
    rows = []
    for key in set(old) & set(new):
        a, b = old[key], new[key]
        if len(a) < MIN_SAMPLES or len(b) < MIN_SAMPLES:
            continue
        p90a, p90b = percentile(a, 0.9), percentile(b, 0.9)
        ratio = p90b / p90a if p90a > 0 else float("inf")
        rows.append((worse(p90a, p90b, min_delta), ratio, [
            "**worse**" if worse(p90a, p90b, min_delta) else "", key, f"{len(a)}/{len(b)}",
            f"{fmt(percentile(a, 0.5))} → {fmt(percentile(b, 0.5))}", f"{fmt(p90a)} → {fmt(p90b)}", fmt(ratio, 2)]))
    rows.sort(key=lambda r: (not r[0], -r[1]))
    return [r[2] for r in rows]


def texts(sessions: list[Session], kinds: tuple[str, ...]) -> dict[str, int]:
    counts: dict[str, int] = defaultdict(int)
    for s in sessions:
        for e in s.events:
            if e.get("ev") in kinds:
                counts[f"{e['ev']}: {normalise(e.get('text', ''), e.get('category'))}"] += 1
    return counts


def normalise(text: str, category: str | None = None) -> str:
    text = re.sub(r"(?:qrc|file):/+\S+?(?=[:\s]|$)|(?<![\w.])/(?:[\w.@+-]+/)+[\w.@+-]*", "<path>", text)
    text = re.sub(r"0x[0-9a-fA-F]+", "0x…", text)
    text = re.sub(r"\d+(?:\.\d+)?", "N", text)
    return f"[{category}] {text}" if category else text


def section_health(sessions: list[Session]) -> str:
    """How the newest build does on its own, so one build already says something."""
    groups = builds(sessions)
    if not groups:
        return ""
    newest, everything = groups[-1]
    group = apps(everything)
    hours = sum(s.hours for s in group)
    out = f"## How the newest build does\n\n{newest}: {len(group)} sessions, {fmt(hours, 1)} hours.\n\n"
    rows = []
    for name in ("first_frame", "catalog_ready"):
        times = [float(e["t"]) - main for s in group
                 for main in [next((float(m["t"]) for m in s.of("milestone") if m.get("name") == "main"), None)]
                 if main is not None
                 for e in s.of("milestone") if e.get("name") == name and isinstance(e.get("t"), (int, float))]
        if times:
            rows.append([f"start to {name.replace('_', ' ')} (ms)", str(len(times)), fmt(percentile(times, 0.5)),
                         fmt(percentile(times, 0.9)), fmt(max(times))])
    by_image, missed = image_times(group), image_misses(group)
    for key in sorted(set(by_image) | set(missed)):
        v = by_image.get(key, [])
        failed, placeholders = missed.get(key.removesuffix(QUICK), (0, 0))
        rows.append([f"image: {key} (ms; failed {failed}, placeholders {placeholders})", str(len(v)),
                     fmt(percentile(v, 0.5)), fmt(percentile(v, 0.9)), fmt(max(v, default=float("nan")))])
    busy = [float(e["ms"]) for s in group for e in s.of("busy") if isinstance(e.get("ms"), (int, float))]
    if busy:
        rows.append([f"GUI thread busy over 8 ms (ms; {fmt(len(busy) / hours if hours else 0, 1)} an hour)",
                     str(len(busy)), fmt(percentile(busy, 0.5)), fmt(percentile(busy, 0.9)), fmt(max(busy))])
    worst = [float(e["worst_ms"]) for s in group for e in s.of("frames") if isinstance(e.get("worst_ms"), (int, float))]
    late = sum(e.get("late", 0) for s in group for e in s.of("frames"))
    intervals = sum(max(0, e.get("n", 0) - 1) for s in group for e in s.of("frames"))
    if worst:
        rows.append([f"worst frame of a burst (ms; {fmt(100 * late / intervals if intervals else 0, 1)}% of frames late)",
                     str(len(worst)), fmt(percentile(worst, 0.5)), fmt(percentile(worst, 0.9)), fmt(max(worst))])
    peaks = [max((float(e.get("hwm_mb", 0)) for e in s.of("mem")), default=0.0) for s in group]
    peaks = [p for p in peaks if p > 0]
    if peaks:
        rows.append(["peak memory per session (MB)", str(len(peaks)), fmt(percentile(peaks, 0.5)),
                     fmt(percentile(peaks, 0.9)), fmt(max(peaks))])
    for key, v in sorted(sync_times(everything).items()):
        rows.append([f"sync: {key} (ms)", str(len(v)), fmt(percentile(v, 0.5)), fmt(percentile(v, 0.9)), fmt(max(v))])
    for tier, (n, failed) in sorted(download_failures(everything).items()):
        rows.append([f"sync: downloads of {tier} failed (%)", str(n), share(failed, n), "", ""])
    return out + table(["measure", "samples", "p50", "p90", "max"], rows)


def section_worse(sessions: list[Session]) -> str:
    out = "## What got worse\n\n"
    groups = builds(sessions)
    if len(groups) < 2:
        return out + "Only one build recorded: nothing to compare yet.\n"
    newest, new = groups[-1]
    old = [s for _, group in groups[:-1] for s in group]
    out += f"The newest build, {newest} ({len(new)} sessions), against {len(old)} earlier sessions. "
    out += f"**worse**: p90 at least {WORSE_RATIO}× and {WORSE_MS:.0f} ms more.\n\n"

    def frames_by_target(group: list[Session]) -> dict[str, list[float]]:
        d: dict[str, list[float]] = defaultdict(list)
        for s in group:
            for e in s.of("input"):
                if isinstance(e.get("frame_ms"), (int, float)):
                    d[input_key(e)].append(float(e["frame_ms"]))
        return d

    rows = compare_rows(frames_by_target(old), frames_by_target(new), WORSE_MS)
    out += "### Input to frame (ms)\n\n" + table(["", "target", "samples", "p50", "p90", "p90 ×"], rows[:ROWS],
                                                  len(rows) - ROWS)

    # Inputs with no frame within 1 s have no time to compare: their share is compared instead.
    a, b = frameless(old), frameless(new)
    rows = []
    for key in set(a) | set(b):
        (na, za), (nb, zb) = a.get(key, (0, 0)), b.get(key, (0, 0))
        if za == 0 and zb == 0:
            continue
        flag = na >= MIN_FRAMELESS and nb >= MIN_FRAMELESS and za / na < 0.05 and zb / nb >= 0.2
        rows.append((flag, zb / nb if nb else 0.0, ["**worse**" if flag else "", key, f"{na}/{nb}",
                                                    f"{share(za, na)} → {share(zb, nb)}"]))
    rows.sort(key=lambda r: (not r[0], -r[1]))
    out += (f"\n### Inputs with no frame within 1 s\n\n**worse**: under 5% before, at least 20% now, "
            f"with {MIN_FRAMELESS} samples each.\n\n"
            + table(["", "target", "samples", "no frame"], [r[2] for r in rows[:ROWS]], len(rows) - ROWS))

    # Times of images shown; failures and placeholders counted beside them.
    rows = compare_rows(image_times(old), image_times(new), WORSE_MS)
    ma, mb = image_misses(old), image_misses(new)
    for row in rows:
        key = row[1].removesuffix(QUICK)
        (fa, pa), (fb, pb) = ma.get(key, (0, 0)), mb.get(key, (0, 0))
        row += [f"{fa} → {fb}", f"{pa} → {pb}"]
    shown = {row[1] for row in rows}
    for key in sorted((set(ma) | set(mb)) - shown):
        (fa, pa), (fb, pb) = ma.get(key, (0, 0)), mb.get(key, (0, 0))
        rows.append(["", key, "", "", "", "", f"{fa} → {fb}", f"{pa} → {pb}"])
    out += "\n### Images (ms, asked to shown)\n\n" + table(
        ["", "tier", "samples", "p50", "p90", "p90 ×", "failed", "placeholders"], rows)

    def overall(group: list[Session]) -> tuple[float, float, float]:
        group = apps(group)
        hours = sum(s.hours for s in group)
        busy = sum(len(s.of("busy")) for s in group)
        late = sum(e.get("late", 0) for s in group for e in s.of("frames"))
        intervals = sum(max(0, e.get("n", 0) - 1) for s in group for e in s.of("frames"))
        rss = [max((e.get("hwm_mb", 0) for e in s.of("mem")), default=float("nan")) for s in group]
        rss = [r for r in rss if r == r]
        return (busy / hours if hours > 0 else float("nan"), late / intervals if intervals else float("nan"),
                percentile(rss, 0.5))

    (busy_a, late_a, rss_a), (busy_b, late_b, rss_b) = overall(old), overall(new)
    rows = [
        ["**worse**" if worse(busy_a, busy_b, 10) else "", "GUI thread busy over 8 ms, per hour",
         fmt(busy_a, 1), fmt(busy_b, 1)],
        ["**worse**" if worse(late_a, late_b, 0.05) else "", "late frames, % of frame intervals",
         fmt(late_a * 100, 1), fmt(late_b * 100, 1)],
        ["**worse**" if rss_a == rss_a and rss_b == rss_b and rss_b >= 1.2 * rss_a and rss_b - rss_a >= 50 else "",
         "peak memory (MB, median session; worse: 1.2× and 50 MB)", fmt(rss_a), fmt(rss_b)],
    ]
    out += "\n### Overall\n\n" + table(["", "measure", "earlier", "newest"], rows)

    before, now = texts(old, ("notice", "error", "qt")), texts(new, ("notice", "error", "qt"))
    fresh = sorted(((n, t) for t, n in now.items() if t not in before), reverse=True)
    out += "\n### Notices, errors and Qt warnings new in this build\n\n"
    out += table(["count", "text"], [[str(n), t] for n, t in fresh[:ROWS]], len(fresh) - ROWS)
    return out


def section_slowest(sessions: list[Session]) -> str:
    samples: dict[str, list[tuple[float, Session, dict]]] = defaultdict(list)
    for s in sessions:
        for e in s.of("input"):
            if isinstance(e.get("frame_ms"), (int, float)):
                samples[input_key(e)].append((float(e["frame_ms"]), s, e))
            elif "frame_ms" in e:  # no frame within 1 s: slower than any time
                samples[input_key(e)].append((NO_FRAME_MS, s, e))
    rows = []
    for key, values in samples.items():
        times = [v for v, _, _ in values if v != NO_FRAME_MS]
        none = len(values) - len(times)
        slow = [v for v in times if v > SLOW_MS]
        if not slow and not none:
            continue
        p90 = percentile(times, 0.9)
        worst, s, e = max(values, key=lambda v: v[0])
        rows.append(((none, len(slow) * p90 if slow else 0.0),  # frameless first, the most of them first
                     [key, str(len(values)), str(len(slow)), str(none), fmt(percentile(times, 0.5)), fmt(p90),
                      "no frame" if worst == NO_FRAME_MS else fmt(worst), f"{s.when(e.get('t', 0))} `{s.sid}`"]))
    rows.sort(key=lambda r: r[0], reverse=True)
    return (f"## Slowest interactions\n\nInputs whose next frame took over {SLOW_MS:.0f} ms, or didn't come within "
            f"1 s (no frame): those with the most frameless inputs first, then by count × p90.\n\n"
            + table(["target", "samples", "slow", "no frame", "p50 ms", "p90 ms", "worst ms", "worst at"],
                    [r[1] for r in rows[:ROWS]], len(rows) - ROWS))


def frameless(group: list[Session]) -> dict[str, tuple[int, int]]:
    """Per input target: inputs, and those with no frame within 1 s."""
    d: dict[str, list[int]] = defaultdict(lambda: [0, 0])
    for s in group:
        for e in s.of("input"):
            if "frame_ms" in e:
                d[input_key(e)][0] += 1
                d[input_key(e)][1] += e["frame_ms"] is None
    return {k: (v[0], v[1]) for k, v in d.items()}


def share(part: int, whole: int) -> str:
    return f"{100 * part / whole:.0f}%" if whole else "–"


def describe(e: dict) -> str | None:
    ev = e.get("ev")
    if ev == "input":
        frame = e.get("frame_ms")
        return f"{input_key(e)} → " + (f"{frame:.0f} ms" if isinstance(frame, (int, float)) else "no frame")
    if ev == "busy":
        return f"GUI thread busy {e.get('ms', 0):.0f} ms"
    if ev == "frames" and e.get("late"):
        return f"{e.get('late')} of {e.get('n')} frames late, worst {e.get('worst_ms', 0):.0f} ms"
    if ev in ("notice", "error"):
        return f"{ev}: {e.get('text', '')}"
    if ev == "qt":
        return f"Qt {e.get('level')}: {e.get('text', '')}"
    if ev == "image" and (not e.get("ok", True) or e.get("ms", 0) > 200):
        outcome = "failed after" if not e.get("ok", True) else "took"
        return f"{e.get('tier')} image {e.get('asset')} {outcome} {e.get('ms', 0):.0f} ms"
    if ev == "shelf":
        detail = e.get("reason") or e.get("kind")
        return f"search shelf {e.get('action')}" + (f" ({detail})" if detail else "")
    if ev == "view":
        return f"view {e.get('view')}" + (f" viewer #{e.get('index')}" if e.get("viewer") else "")
    return None


def section_marks(sessions: list[Session]) -> str:
    marks = [(s, e) for s in sessions for e in s.of("mark")]
    out = "## Around each mark\n\n"
    if not marks:
        return out + "_No marks._\n"

    def at(m: tuple[Session, dict]) -> float:  # when it was pressed; a session without a start goes last
        wall = m[0].wall
        return wall.timestamp() + float(m[1].get("t", 0)) / 1000 if wall else float("-inf")

    for s, mark in sorted(marks, key=at, reverse=True)[:ROWS]:
        t = mark.get("t", 0)
        out += f"### {s.when(t)} (`{s.sid}`, {s.commit})\n\n"
        lines = []
        for e in s.events:
            et = e.get("t", 0)
            if t - MARK_WINDOW_MS <= et < t and (text := describe(e)):
                lines.append(f"- {(et - t) / 1000:+.1f} s {text}")
        out += ("\n".join(lines[-25:]) if lines else "_Nothing recorded in the 30 s before._") + "\n\n"
    return out


def section_texts(sessions: list[Session]) -> str:
    counts: dict[tuple[str, str], int] = defaultdict(int)
    for s in sessions:
        for e in s.events:
            if e.get("ev") in ("notice", "error"):
                counts[(e["ev"], e.get("text", ""))] += 1
    rows = sorted(counts.items(), key=lambda kv: -len(kv[0][1]))
    return ("## Text\n\nNotices and errors, longest first. **long**: over 60 characters.\n\n"
            + table(["", "kind", "length", "count", "text"],
                    [["**long**" if len(text) > LONG_TEXT else "", kind, str(len(text)), str(n), text]
                     for (kind, text), n in rows[:ROWS]], len(rows) - ROWS))


def section_qt(sessions: list[Session]) -> str:
    counts: dict[str, int] = defaultdict(int)
    capped = 0
    for s in sessions:
        for e in s.events:
            if e.get("ev") == "qt":
                counts[f"{e.get('level')}: {normalise(e.get('text', ''), e.get('category'))}"] += 1
            capped += e.get("ev") == "qt_capped"
    rows = sorted(counts.items(), key=lambda kv: -kv[1])
    out = "## Qt warnings\n\n" + table(["count", "warning"], [[str(n), t] for t, n in rows[:ROWS]], len(rows) - ROWS)
    if capped:
        out += f"\n{capped} sessions logged more than 2000 and stopped recording them.\n"
    return out


def sync_times(group: list[Session]) -> dict[str, list[float]]:
    """How long the sync server's runs and each zone's steps took (ms), by mode and by step and zone.
    Only runs that were done, whole: not one stopped, failed or left part way, nor a partial one
    (recording began while it went on); nor a zone step cut short. The others still count where runs
    are counted."""
    d: dict[str, list[float]] = defaultdict(list)
    for s in group:
        for e in s.events:
            if not isinstance(e.get("ms"), (int, float)):
                continue
            if e.get("ev") == "run" and e.get("phase") == "end":
                if e.get("outcome") == "done" and not e.get("partial"):
                    d[f"run {e.get('mode', '?')}"].append(float(e["ms"]))
            elif e.get("ev") == "zone" and e.get("complete") is not False:
                d[f"{e.get('how', '?')} {e.get('zone', '?')}"].append(float(e["ms"]))
    return d


def download_failures(group: list[Session]) -> dict[str, tuple[int, int]]:
    """Per tier: downloads that ended (not cancelled), and those that failed."""
    d: dict[str, list[int]] = defaultdict(lambda: [0, 0])
    for s in group:
        for e in s.of("download"):
            if e.get("outcome") in ("ok", "failed"):
                d[e.get("tier", "?")][0] += 1
                d[e.get("tier", "?")][1] += e["outcome"] == "failed"
    return {k: (v[0], v[1]) for k, v in d.items()}


def sync_builds(sessions: list[Session]) -> list[tuple[str, list[Session]]]:
    """The builds whose sync server recorded, newest (by its latest server session) last. A build a
    command started has no app session, so builds() can't order these. One whose servers didn't
    know their commit (grouped by version) never comes after one that did."""
    groups: dict[str, list[Session]] = defaultdict(list)
    for s in sessions:
        groups[s.commit].append(s)

    def newest(group: list[Session]) -> tuple[bool, float]:
        servers = [s for s in group if s.proc == "sync"]
        return (any(s.info.get("commit") for s in servers),
                max((s.wall.timestamp() if s.wall else 0) for s in servers))

    return sorted(((c, g) for c, g in groups.items() if any(s.proc == "sync" for s in g)), key=lambda kv: newest(kv[1]))


def section_sync(sessions: list[Session]) -> str:
    """What the sync server did: runs, zones, requests, skipped records, downloads, stalls,
    exceptions, and what went on while no window was open."""
    out = "## Sync\n\n"
    servers = [s for s in sessions if s.proc != "app"]
    if not servers:
        return out + "_The sync server recorded nothing._\n"
    groups = sync_builds(sessions)

    # Runs and zones, the newest build against the earlier ones.
    newest, new = groups[-1] if groups else ("", [])
    old = [s for _, group in groups[:-1] for s in group]
    out += "### Runs and zones (ms)\n\n"
    if not old:
        out += "Only one build recorded the sync server: nothing to compare yet.\n\n"
    else:
        out += (f"The newest build, {newest}, against earlier ones. **worse**: p90 at least {WORSE_RATIO}× and "
                f"{WORSE_MS:.0f} ms more, with {MIN_SAMPLES} samples each.\n\n")
    rows = compare_rows(sync_times(old), sync_times(new), WORSE_MS)
    shown = {row[1] for row in rows}
    for key, v in sorted(sync_times(new).items()):
        if key not in shown:  # too few samples to compare, or nothing earlier
            rows.append(["", key, f"–/{len(v)}", f"– → {fmt(percentile(v, 0.5))}", f"– → {fmt(percentile(v, 0.9))}", ""])
    out += table(["", "run or zone step", "samples", "p50", "p90", "p90 ×"], rows[:ROWS], len(rows) - ROWS)

    # Requests that failed or were sent again, by what they asked for.
    requests: dict[str, dict] = defaultdict(lambda: {"n": 0, "failed": 0, "retried": 0, "backoff": 0.0,
                                                     "status": defaultdict(int), "errors": defaultdict(int)})
    for s in servers:
        for e in s.of("request"):
            r = requests[e.get("endpoint", "?")]
            r["n"] += 1
            status = e.get("status")
            if e.get("error") or (isinstance(status, int) and status >= 400):
                r["failed"] += 1
                r["status"][status if status is not None else "none"] += 1
                if e.get("error"):
                    r["errors"][normalise(str(e["error"]))] += 1
            if isinstance(e.get("attempt"), int) and e["attempt"] > 1:
                r["retried"] += 1
                r["backoff"] += float(e.get("backoff_ms") or 0)
    rows = []
    for endpoint, r in sorted(requests.items(), key=lambda kv: (-kv[1]["failed"], -kv[1]["retried"], kv[0])):
        if not r["failed"] and not r["retried"]:
            continue
        statuses = ", ".join(f"{k}×{n}" for k, n in sorted(r["status"].items(), key=lambda kv: -kv[1]))
        error = max(r["errors"].items(), key=lambda kv: kv[1])[0] if r["errors"] else ""
        rows.append([endpoint, str(r["n"]), str(r["failed"]), statuses, str(r["retried"]), fmt(r["backoff"]), error])
    out += "\n### Errors and retries by request\n\n" + table(
        ["request", "sent", "failed", "status", "sent again", "waited ms", "most common error"], rows[:ROWS],
        len(rows) - ROWS)

    # Records left out.
    skipped: dict[tuple[str, str], list] = defaultdict(lambda: [0, 0, [], ""])
    for s in servers:
        for e in s.of("skipped"):
            entry = skipped[(e.get("type", "?"), e.get("reason", "?"))]
            entry[0] += int(e.get("n", 0))
            entry[1] += 1
            entry[2] = (entry[2] + list(e.get("examples") or []))[:3]
            entry[3] = entry[3] or str(e.get("text") or "")
    rows = [[t, reason, str(n), str(runs), ", ".join(examples), text]
            for (t, reason), (n, runs, examples, text) in sorted(skipped.items(), key=lambda kv: -kv[1][0])]
    out += "\n### Records left out\n\n" + table(["record type", "reason", "records", "runs", "for example", "text"],
                                                  rows[:ROWS], len(rows) - ROWS)

    # Downloads by tier: how often they fail, newest build against earlier ones.
    before, now = download_failures(old), download_failures(new)
    rows = []
    for tier in sorted(set(before) | set(now)):
        (na, fa), (nb, fb) = before.get(tier, (0, 0)), now.get(tier, (0, 0))
        flag = na >= MIN_SAMPLES and nb >= MIN_SAMPLES and fb / nb >= max(2 * fa / na, fa / na + 0.05)
        times = [float(e["ms"]) for s in new for e in s.of("download")
                 if e.get("tier") == tier and e.get("outcome") == "ok" and isinstance(e.get("ms"), (int, float))]
        refetched = sum(1 for s in new for e in s.of("download") if e.get("tier") == tier and e.get("refetched"))
        rows.append(["**worse**" if flag else "", tier, f"{na}/{nb}", f"{share(fa, na)} → {share(fb, nb)}",
                     str(refetched), fmt(percentile(times, 0.5)), fmt(percentile(times, 0.9))])
    out += ("\n### Downloads by tier\n\nFailed share, earlier builds → the newest; **worse**: at least twice the "
            "earlier share and 5 points more. Links asked for again, and times of those that worked, in the newest.\n\n"
            + table(["", "tier", "samples", "failed", "new link", "p50 ms", "p90 ms"], rows))

    # Stalls and exceptions, newest first.
    def at(s: Session, e: dict) -> float:
        return s.wall.timestamp() + float(e.get("t", 0)) / 1000 if s.wall else float("-inf")

    happened = sorted(((s, e) for s in servers for e in s.events if e.get("ev") in ("stall", "exception")),
                      key=lambda se: at(*se), reverse=True)
    lines = []
    for s, e in happened[:ROWS]:
        if e["ev"] == "stall":
            lines.append(f"- {s.when(e.get('t', 0))} `{s.sid}` ({s.commit}): {e.get('what')} waited "
                         f"{e.get('waited_s', '?')} s without moving")
        else:
            # The end of a traceback: the innermost frame, its line, and the message.
            text = [line.strip() for line in str(e.get("text", "")).splitlines() if line.strip()]
            last = " / ".join(text[-3:])
            lines.append(f"- {s.when(e.get('t', 0))} `{s.sid}` ({s.commit}): {e.get('type')} in "
                         f"{e.get('where') or '?'}: {last}")
    out += "\n### Stalls and exceptions\n\n" + ("\n".join(lines) + "\n" if lines else "_None._\n")
    if len(happened) > ROWS:
        out += f"\n_{len(happened) - ROWS} more not shown._\n"

    # While no window was open.
    alone_runs = [e for s in servers for e in s.of("run") if e.get("phase") == "end" and e.get("window") is False]
    outcomes: dict[str, int] = defaultdict(int)
    for e in alone_runs:
        outcomes[str(e.get("outcome", "?"))] += 1
    times = [float(e["ms"]) for e in alone_runs  # timed as sync_times() does
             if isinstance(e.get("ms"), (int, float)) and e.get("outcome") == "done" and not e.get("partial")]
    went_on = [e for s in servers for e in s.of("server") if e.get("what") == "alone"]
    exits: dict[str, int] = defaultdict(int)
    for s in servers:
        for e in s.of("server"):
            if e.get("what") == "exit":
                exits[str(e.get("why", "?"))] += 1
    index_runs = [e for s in servers if s.proc == "index" for e in s.of("index") if e.get("state") == "end"]
    stopped: dict[str, int] = defaultdict(int)
    for e in index_runs:
        stopped[str(e.get("why", "?"))] += 1
    index_ms = [float(e["ms"]) for e in index_runs if isinstance(e.get("ms"), (int, float))]
    index_errors = sum(len(s.of("error")) for s in servers if s.proc == "index")

    def counts(d: dict[str, int]) -> str:
        return ", ".join(f"{k} {n}" for k, n in sorted(d.items(), key=lambda kv: -kv[1]) if n) or "–"

    rows = [
        ["the server went on after the window closed", str(len(went_on)),
         counts({k: sum(1 for e in went_on if e.get(k)) for k in ("sync", "uploads")})],
        ["sync runs with no window open", str(len(alone_runs)),
         f"{counts(outcomes)}; p50 {fmt(percentile(times, 0.5))} ms, max {fmt(max(times, default=float('nan')))} ms"],
        ["the server ended", str(sum(exits.values())), counts(exits)],
        ["the image index ran after the window closed", str(len(index_runs)),
         f"{counts(stopped)}; p50 {fmt(percentile(index_ms, 0.5) / 60000, 1)} min, "
         f"max {fmt(max(index_ms, default=float('nan')) / 60000, 1)} min; {index_errors} failures"],
    ]
    out += "\n### While no window was open\n\n" + table(["what", "times", "how"], rows)
    return out


def report(directory: Path, since: date | None, host: str, all_builds: bool, with_coredumps: bool) -> str:
    sessions = chosen(load(directory, since, lambda info: wanted(info, host, all_builds)), host, all_builds)
    head = f"# Chitra recording: {directory}\n\n"
    if not sessions:
        return head + (f"No sessions of {'any' if all_builds else 'the installed'} build on {host}"
                       + (f" since {since}" if since else "") + ".\n")
    # Core dumps are this computer's: of no use for another's sessions.
    dumps = coredumps() if with_coredumps and host == local_host() else None
    parts = [section_sessions(sessions, dumps), section_health(sessions),
             section_worse(sessions),
             section_slowest(sessions), section_marks(sessions), section_texts(sessions), section_qt(sessions),
             section_sync(sessions)]
    return head + "\n".join(parts)


def local_host() -> str:
    return socket.gethostname()


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--dir", type=Path, default=default_dir(), help="where the recording is")
    parser.add_argument("--since", type=date.fromisoformat, help="only days from this one (YYYY-MM-DD)")
    parser.add_argument("--all-builds", action="store_true", help="also builds run from a checkout")
    parser.add_argument("--host", default=local_host(), help="sessions of this computer")
    parser.add_argument("--no-coredumps", action="store_true", help="don't look for core dumps")
    args = parser.parse_args(argv)
    sys.stdout.write(report(args.dir, args.since, args.host, args.all_builds, not args.no_coredumps))
    return 0


if __name__ == "__main__":
    sys.exit(main())
