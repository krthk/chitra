#!/usr/bin/env python3
"""Find Qt tests that pass or fail with the speed of the machine. Standard library only.

  qa_hunt.py --build DIR [--changed-against REV] [--runs N] [--budget SECONDS] [Class::function ...]
  qa_hunt.py --build DIR --paced [--changed-against REV] [Class::function ...]

The hunt: the functions a change adds or edits, or the named ones, N times each, pinned to one core
beside a busy loop, which delays their wake-ups; with an ASan/UBSan build (the sanitizer job's flags,
or `bin/qa sanitizer`'s build/qa-sanitizer) that reproduced the flakes nothing else did (#747). One
function per core at a time, the one with the fewest runs next, so a spent time budget leaves each
with some. What it didn't reach is SHORT or NOT_RUN, not a failure.

The paced run: every window test, or the chosen ones, once, with the app given PACE_MS before each
click and key press (CHITRA_TEST_PACE_MS, tests/ui_tests_main.cpp). A test that passes only when it
acts before the app is at rest fails here every time, not now and then (#969).

The first failure ends a function; nothing is retried. Exit 1 on any failure.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import os
from pathlib import Path
import queue
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
RUNS = 10
BUDGET_SECONDS = 600
RUN_TIMEOUT_SECONDS = 300
# Longer than what the app does by itself after an input: its settle timers, crossfades and lookups.
PACE_MS = 300
UI_BINARY = "chitra_ui_tests"
SUITES = ((r"tests/chitra_tests_\w+\.cpp", "chitra_tests"), (r"tests/ui_tests_\w+\.cpp", UI_BINARY),
          (r"tests/single_instance_tests\.cpp", "chitra_single_instance_tests"))
# GestureUiTests replays wheel input in real time and asserts on the measured speed: starving it
# only shows that the CPU was busy.
EXCLUDED_CLASSES = frozenset({"GestureUiTests"})
FIXTURE_SLOTS = frozenset({"initTestCase", "cleanupTestCase", "init", "cleanup"})
# Spins until killed, or until whoever started it is gone: a SIGKILL of this script (a step
# timeout in qa.py) runs no `finally`. `parent` is this script's PID, given by it: a loop that
# asked for its parent itself could already have been adopted.
BUSY_LOOP = "import os\nwhile os.getppid() == {parent}:\n    for _ in range(10 ** 6): pass\n"


def suite_of(path: str) -> str | None:
    return next((binary for pattern, binary in SUITES
                 if re.fullmatch(pattern, path) and not path.endswith("_main.cpp")), None)


def test_functions(source: str) -> tuple[str | None, dict[str, list[tuple[int, int]]]]:
    """The file's test class, and {function: [(first, last) line, ...]} of its test functions. A
    `name_data()` slot counts as part of `name`. A body ends before the next member at the slots'
    indentation; the blank and comment lines there belong to what follows."""
    registered = re.search(r"^CHITRA_TEST_CLASS(?:_IN_PARTS)?\((\w+)", source, re.MULTILINE)
    if not registered:
        return None, {}
    name = registered[1]
    lines = source.splitlines()
    inside = slots = False
    spans: dict[str, list[tuple[int, int]]] = {}
    current: tuple[str, int] | None = None

    def close(before: int) -> None:
        nonlocal current
        if current:
            last = before - 1
            while last > current[1] and (not lines[last - 1].strip() or lines[last - 1].lstrip().startswith("//")):
                last -= 1
            spans.setdefault(current[0], []).append((current[1], last))
            current = None

    for number, line in enumerate(lines, 1):
        if not inside:
            inside = bool(re.match(rf"class {name}\b[^;]*$", line))
            continue
        if line.startswith("};"):
            close(number)
            break
        if re.match(r"(private slots|private|public|protected|signals|public slots)\s*:", line):
            close(number)
            slots = line.startswith("private slots")
            continue
        member = slots and re.match(r"    (?:static )?[\w:<>]+[\w:<>,*& ]*[ *&](\w+)\(", line)
        if member:
            close(number)
            function = member[1]
            if re.match(rf"    void {function}\(\)", line) and function not in FIXTURE_SLOTS:
                current = (function.removesuffix("_data"), number)
    return name, spans


def changed_lines(root: Path, rev: str) -> dict[str, list[tuple[int, int]]]:
    """{test file: [(line, count), ...]} of what the working tree changed against rev, from the
    hunks' new side. A count of 0 is a deletion after that line."""
    git = lambda *args: subprocess.check_output(["git", "-c", "core.quotepath=off", *args], cwd=root, text=True,
                                                errors="replace")
    diff = git("diff", "-U0", "--no-color", "--no-ext-diff", "--diff-filter=d", "--src-prefix=a/", "--dst-prefix=b/",
               rev, "--", "tests/")
    changes: dict[str, list[tuple[int, int]]] = {}
    path = None
    for line in diff.splitlines():
        if line.startswith("+++ b/"):
            path = line[6:].rstrip("\t")
        elif line.startswith("@@ ") and path:
            hunk = re.match(r"@@ -\S+ \+(\d+)(?:,(\d+))? @@", line)
            changes.setdefault(path, []).append((int(hunk[1]), 1 if hunk[2] is None else int(hunk[2])))
    for path in git("ls-files", "--others", "--exclude-standard", "--", "tests/").splitlines():
        changes[path] = [(1, sys.maxsize)]
    return changes


def select_changed(root: Path, rev: str) -> list[tuple[str, str, str]]:
    """[(binary, Class, function)] of the test functions with an added, changed or deleted line."""
    selected = []
    for path, hunks in sorted(changed_lines(root, rev).items()):
        binary = suite_of(path)
        if not binary:
            continue
        name, spans = test_functions((root / path).read_text(errors="replace"))
        if name in EXCLUDED_CLASSES:
            print(f"note: not hunting {name} ({path}): its tests run in real time")
            continue
        for function, ranges in spans.items():
            for start, count in hunks:
                # A deletion is inside a function when the lines on both sides of it are.
                if any(start >= first and start < last if count == 0 else start <= last and start + count > first
                       for first, last in ranges):
                    selected.append((binary, name, function))
                    break
    return selected


class DiscoveryError(Exception):
    """A test binary could not say what it has."""


class Hunter:
    def __init__(self, root: Path, build: Path, runs: int = RUNS, budget: float = BUDGET_SECONDS,
                 run_timeout: float = RUN_TIMEOUT_SECONDS, cores: list[int] | None = None, paced: bool = False):
        self.root, self.build, self.runs, self.run_timeout = root, build.resolve(), runs, run_timeout
        self.deadline = time.monotonic() + budget
        self.taskset = shutil.which("taskset")
        self.dbus = shutil.which("dbus-run-session")
        self.paced = paced
        self.cores: list[int | None] = list(cores or sorted(os.sched_getaffinity(0)))
        if paced:  # these mostly wait, so two for each core, and none is tied to one
            self.runs, self.deadline = 1, float("inf")
            self.cores = [None] * (2 * len(self.cores))
        self.burners: list[int] = []  # the PIDs of every busy loop started
        self._live: set[subprocess.Popen] = set()
        self._lock = threading.Lock()
        self._stopping = False

    def environment(self, sandbox: Path) -> dict[str, str]:
        """What scripts/qa.py gives tests, with a home of their own: a test run by hand must never
        see the real library, settings or desktop."""
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(("CHITRA_", "OMARCHY_LOOK_", "QT_", "QML_"))
               and k not in {"DISPLAY", "WAYLAND_DISPLAY", "HYPRLAND_INSTANCE_SIGNATURE", "DBUS_SESSION_BUS_ADDRESS"}}
        for variable, folder in {"HOME": "home", "XDG_DATA_HOME": "data", "XDG_CACHE_HOME": "cache",
                                 "XDG_CONFIG_HOME": "config", "XDG_STATE_HOME": "state",
                                 "XDG_RUNTIME_DIR": "runtime"}.items():
            (sandbox / folder).mkdir(mode=0o700)
            env[variable] = str(sandbox / folder)
        env.update(CHITRA_OFFLINE="1", CHITRA_QA_MATRIX="minimal", LANG="C.UTF-8", LC_ALL="C.UTF-8", TZ="UTC",
                   QT_QPA_PLATFORM="offscreen", QT_QUICK_BACKEND="software", QT_SCALE_FACTOR="1",
                   PYTHONPATH=str(self.root / "sync/src"))
        env.setdefault("ASAN_OPTIONS", "detect_leaks=0:halt_on_error=1")
        env.setdefault("UBSAN_OPTIONS", "halt_on_error=1:print_stacktrace=1")
        if self.dbus:
            env["CHITRA_TEST_PRIVATE_BUS"] = "1"
        if self.paced:
            env["CHITRA_TEST_PACE_MS"] = str(PACE_MS)
        return env

    def _start(self, command: list, core: int | None, **kwargs) -> subprocess.Popen | None:
        if core is not None and self.taskset:
            command = [self.taskset, "-c", str(core), *command]
        with self._lock:
            if self._stopping:
                return None
            process = subprocess.Popen(command, start_new_session=True, **kwargs)
            self._live.add(process)
            return process

    def _end(self, process: subprocess.Popen) -> None:
        """Kill the process's whole group, also after it ended: what it left behind must not stay."""
        try:
            os.killpg(process.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        process.wait()
        with self._lock:
            self._live.discard(process)

    def stop(self) -> None:
        with self._lock:
            self._stopping = True
            live = list(self._live)
        for process in live:
            self._end(process)

    def run_binary(self, binary: str, args: list[str], core: int | None = None) -> tuple[int | None, str]:
        """(exit status, or None for a timeout; output)."""
        with tempfile.TemporaryDirectory(prefix="chitra-hunt-") as temp:
            sandbox = Path(temp)
            command = [str(self.build / binary), *args]
            if self.dbus:
                command = [self.dbus, "--config-file", str(ROOT / "tests/session-bus.conf"), "--", *command]
            log = sandbox / "output.log"
            with log.open("wb") as out:
                process = self._start(command, core, cwd=self.build, env=self.environment(sandbox), stdout=out,
                                      stderr=subprocess.STDOUT)
                if not process:
                    return None, ""
                try:
                    status = process.wait(timeout=self.run_timeout)
                except subprocess.TimeoutExpired:
                    status = None
                finally:
                    self._end(process)
            return status, log.read_text(errors="replace")

    def classes(self, binary: str) -> set[str]:
        output = self.listing(binary, ["-help"])
        listed = re.search(r"^Test classes .*\n((?:  \w+\n)+)", output, re.MULTILINE)
        if not listed:
            raise self.discovery_error(binary, ["-help"], "listed no test classes", output)
        return set(listed[1].split())

    def functions(self, binary: str, name: str) -> set[str]:
        return set(re.findall(r"^(\w+)\(\)$", self.listing(binary, [name, "-functions"]), re.MULTILINE))

    def listing(self, binary: str, args: list[str]) -> str:
        # A failure read as "has nothing" would turn the hunt into a pass.
        status, output = self.run_binary(binary, args)
        if status != 0:
            ended = f"timed out after {self.run_timeout}s" if status is None else f"exit {status}"
            raise self.discovery_error(binary, args, ended, output)
        return output

    def discovery_error(self, binary: str, args: list[str], ended: str, output: str) -> DiscoveryError:
        command = " ".join([str(self.build / binary), *args])
        return DiscoveryError(f"`{command}`: {ended}\n{failure_lines(output)}")

    def run_once(self, result: dict, core: int | None) -> None:
        binary, name, function = result["target"]
        status, output = self.run_binary(binary, [name, function], core)
        if self._stopping:
            return
        result["attempted"] += 1
        if status != 0:
            result["status"] = "FAIL"
            ended = f"timed out after {self.run_timeout}s" if status is None else f"exit {status}"
            result["output"] = f"run {result['attempted']}: {ended}\n{failure_lines(output)}"
        # Exit 0 is not enough: a QSKIP in initTestCase() runs no function at all.
        elif not re.search(rf"^PASS +: {name}::{function}\(", output, re.MULTILINE):
            result["status"] = "SKIPPED"
        else:
            result["passed"] += 1
            if result["passed"] == self.runs:
                result["status"] = "PASS"

    def hunt(self, targets: list[tuple[str, str, str]]) -> list[dict]:
        if not self.paced and not self.taskset:
            print("note: no taskset here, so the runs and busy loops are not pinned to cores")
        results = [{"target": target, "function": f"{target[1]}::{target[2]}", "passed": 0, "attempted": 0,
                    "status": "", "output": ""} for target in targets]
        waiting = list(results)
        turn = threading.Lock()

        def take() -> dict | None:
            """The function with the fewest runs of those no core has now."""
            with turn:
                if not waiting or time.monotonic() >= self.deadline:
                    return None
                result = min(waiting, key=lambda r: r["attempted"])
                waiting.remove(result)
                return result

        def work(core: int | None) -> None:
            burner = None
            try:
                while result := take():
                    if not self.paced and not burner:
                        burner = self._start([sys.executable, "-c", BUSY_LOOP.format(parent=os.getpid())], core,
                                             stdout=subprocess.DEVNULL)
                        if not burner:
                            return
                        self.burners.append(burner.pid)
                    self.run_once(result, core)
                    if self._stopping:
                        return
                    if not result["status"]:
                        with turn:
                            waiting.append(result)
                        continue
                    print(f"{result['status']}: {result['function']} ({result['passed']}/{result['attempted']})", flush=True)
                    if result["output"]:
                        print(result["output"], flush=True)
            finally:
                if burner:
                    self._end(burner)

        pool = concurrent.futures.ThreadPoolExecutor(len(self.cores))
        try:
            list(pool.map(work, self.cores))
        finally:
            self.stop()  # a no-op after a clean finish; on an interrupt, ends what the workers wait for
            pool.shutdown(cancel_futures=True)
        for result in results:
            result["status"] = result["status"] or ("SHORT" if result["attempted"] else "NOT_RUN")
        return results


def failure_lines(output: str, tail: int = 30) -> str:
    lines = output.splitlines()
    marks = ("FAIL!", "Loc:", "QFATAL", "runtime error:", "ERROR: AddressSanitizer")
    marked = [line for line in lines if any(mark in line for mark in marks)][:20]
    return "\n".join(["  " + line for line in marked]
                     + [f"  last {min(tail, len(lines))} lines:", *("    " + line for line in lines[-tail:])])


def resolve(hunter: Hunter, selected: list[tuple[str, str, str]], explicit: list[str]) \
        -> tuple[list[tuple[str, str, str]], list[str]]:
    """The targets the build really has, and the explicit ones it lacks."""
    classes: dict[str, set[str]] = {}
    functions: dict[tuple[str, str], set[str]] = {}

    def has_class(binary, name):
        if binary not in classes:
            classes[binary] = hunter.classes(binary) if (hunter.build / binary).is_file() else set()
        return name in classes[binary]

    def known(binary, name, function):
        if not has_class(binary, name):
            return False
        if (binary, name) not in functions:
            functions[binary, name] = hunter.functions(binary, name)
        return function in functions[binary, name]

    targets, unknown = [], []
    # A missing binary would quietly turn the hunt into a pass: a wrong --build is an error.
    unknown += [f"{binary} (no such file)" for binary in sorted({target[0] for target in selected})
                if not (hunter.build / binary).is_file()]
    for spec in explicit:
        name, _, function = spec.partition("::")
        found = next(((binary, name, function) for _, binary in SUITES if known(binary, name, function)), None)
        if found:
            targets.append(found)
        else:
            unknown.append(spec)
    for target in selected:
        if known(*target):
            targets.append(target)
        else:
            print(f"note: skipping {target[1]}::{target[2]}: {target[0]} in {hunter.build} has no such function")
    return list(dict.fromkeys(targets)), unknown


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("functions", nargs="*", metavar="Class::function")
    ap.add_argument("--build", type=Path, required=True, help="Build tree holding the test binaries")
    ap.add_argument("--changed-against", metavar="REV", help="Add the test functions changed since REV")
    ap.add_argument("--paced", action="store_true",
                    help="Run once, letting the app come to rest before each input; every window test unless some are chosen")
    ap.add_argument("--runs", type=int, default=RUNS, help=f"Runs of each function (default {RUNS})")
    ap.add_argument("--budget", type=float, default=BUDGET_SECONDS,
                    help=f"Seconds after which no further run starts (default {BUDGET_SECONDS})")
    ap.add_argument("--root", type=Path, default=ROOT, help=argparse.SUPPRESS)
    args = ap.parse_args(argv)
    if not args.functions and not args.changed_against and not args.paced:
        ap.error("name a Class::function or give --changed-against")
    if args.runs < 1:
        ap.error("--runs must be positive")

    selected = select_changed(args.root, args.changed_against) if args.changed_against else []
    if args.paced:
        selected = [target for target in selected if target[0] == UI_BINARY]
    everything = args.paced and not args.functions and not args.changed_against
    if not selected and not args.functions and not everything:
        print("no test functions changed")
        return 0

    def interrupted(number, frame):
        raise KeyboardInterrupt

    previous = signal.signal(signal.SIGTERM, interrupted)
    try:
        hunter = Hunter(args.root, args.build, args.runs, args.budget, paced=args.paced)
        if everything:
            selected = [(UI_BINARY, name, function) for name in sorted(hunter.classes(UI_BINARY) - EXCLUDED_CLASSES)
                        for function in sorted(hunter.functions(UI_BINARY, name))]
        targets, unknown = resolve(hunter, selected, args.functions)
        for spec in unknown:
            print(f"error: no test binary in {hunter.build} has {spec}", file=sys.stderr)
        if unknown:
            return 1
        results = hunter.hunt(targets)
    except DiscoveryError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    finally:
        signal.signal(signal.SIGTERM, previous)
    if not results:
        print("nothing to run")
        return 0
    width = max(len(r["function"]) for r in results)
    print(f"\n{'function':<{width}}  passed/runs  status")
    for r in results:
        print(f"{r['function']:<{width}}  {r['passed']:>6}/{r['attempted']:<4}  {r['status']}")
    short = [r for r in results if r["status"] in ("SHORT", "NOT_RUN")]
    if short:
        print(f"WARN: the {args.budget:.0f} s budget left {len(short)} of {len(results)} functions with fewer than {args.runs} runs")
    failed = any(r["status"] == "FAIL" for r in results)
    if failed and args.paced:
        print("The paced run failed. A test above that passes without --paced depends on speed: see docs/qa.md#paced-run")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
