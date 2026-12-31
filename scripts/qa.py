#!/usr/bin/env python3
"""Repeatable Chitra QA gate. Standard library only."""
import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ET

sys.path.insert(0, str(Path(__file__).resolve().parent))
import machine_slot  # noqa: E402
import qa_bench_base  # noqa: E402

PROFILES = ("pr", "release", "sanitizer", "desktop", "live-probe", "bench", "bench-runtime", "bench-static")
# bench = both parts in one run; CI runs each part as its own job (bench/benchlib.py).
BENCH_PARTS = {"bench": "all", "bench-runtime": "runtime", "bench-static": "static"}

# Legitimate profile-gated Qt skips in the pinned CI container; any other QSKIP fails the run.
# columnChangesNeverShowEmptyTiles needs a GPU, and these profiles draw in software.
EXPECTED_SKIPS = {
    "pr": frozenset({"largeLibraryScrubberScale", "columnChangesNeverShowEmptyTiles"}),
    "sanitizer": frozenset({
        "largeLibraryScrubberScale",
        "columnChangesNeverShowEmptyTiles",
        "allocatorGivesLargeBlocksTheirOwnMapping",
        "badAllocThrowSiteIsTraced",
    }),
    "release": frozenset({"columnChangesNeverShowEmptyTiles"}),
}



def class_reports(source: Path, stem: str) -> set[str]:
    """The reports of one test class: <stem>.xml, or <stem>_<k>.xml for each part of a class
    declared with CHITRA_TEST_CLASS_IN_PARTS (chitra_add_class_tests in CMakeLists.txt)."""
    declared = re.search(r"^CHITRA_TEST_CLASS_IN_PARTS\(\w+, (\d)\)", source.read_text(), re.MULTILINE)
    if not declared:
        return {f"{stem}.xml"}
    return {f"{stem}_{part}.xml" for part in range(1, int(declared[1]) + 1)}


def domain_reports(root: Path) -> set[str]:
    """The reports of the two suites with a class per domain (chitra_test_suite in
    CMakeLists.txt): tests/<prefix>_<domain>.cpp writes <suite>__<domain>[_<part>].xml."""
    return {report
            for suite, prefix in (("chitra_tests", "chitra_tests"), ("chitra_ui_tests", "ui_tests"))
            for source in (root / "tests").glob(f"{prefix}_*.cpp") if source.stem != f"{prefix}_main"
            for report in class_reports(source, f"{suite}__{source.stem.removeprefix(prefix + '_')}")}


# Qt JUnit reports every test profile must produce so a missing bus or broken registration
# cannot silently omit a suite from the unexpected-skip check.
_ROOT = Path(__file__).resolve().parents[1]
REQUIRED_QT_REPORTS = frozenset(
    domain_reports(_ROOT)
    | class_reports(_ROOT / "tests/single_instance_tests.cpp", "chitra_single_instance_tests")
) | frozenset({
    "chitra_migration_tests.xml",
    "chitra_test_runner_tests.xml",
    "chitra_bench_tests.xml",
})


CONTAINER_FLAG = "CHITRA_QA_IN_CONTAINER"


def build_dir_for_profile(root: Path, profile: str, build_root: Path | None = None) -> Path:
    # The bench parts share one Release build (and its base build).
    return (build_root or root / "build") / ("qa-bench" if profile in BENCH_PARTS else f"qa-{profile}")


def cmake_generator() -> str:
    """Ninja where installed (always in the CI container). Ninja logs a command only
    once it finishes, so an object left empty or truncated by an interrupted build is
    rebuilt; Make trusts its timestamp and every later run fails to link (#74)."""
    return "Ninja" if shutil.which("ninja") else "Unix Makefiles"


def drop_tree_of_other_generator(build: Path, generator: str) -> None:
    """CMake refuses to reconfigure a tree made by another generator, e.g. a Makefile
    tree from before the switch to Ninja. QA build trees are disposable, so start over."""
    cache = build / "CMakeCache.txt"
    if cache.is_file() and f"CMAKE_GENERATOR:INTERNAL={generator}\n" not in cache.read_text():
        shutil.rmtree(build)


def cmake_configure_command(root: Path, build: Path, profile: str, launcher: str | None = None,
                            generator: str = "Unix Makefiles", pinned: bool = False) -> list:
    build_type = "Debug" if profile == "sanitizer" else "Release"
    cmd = ["cmake", "-S", root, "-B", build, "-G", generator, f"-DCMAKE_BUILD_TYPE={build_type}"]
    if pinned:  # CI's container has every test's Python packages: none may skip for want of one
        cmd.append("-DCHITRA_REQUIRE_NAMING_TESTS=ON")
    if launcher:
        cmd.append(f"-DCMAKE_CXX_COMPILER_LAUNCHER={launcher}")
    if profile == "sanitizer":
        # -O1 keeps Q_ASSERT, the debug GUI-thread watchdog, and clean ASan stack traces while
        # avoiding -O0's ~2x runtime penalty on hosted runners. -g1 keeps file:line and inlined
        # frames for ASan/UBSan without full DWARF variable/type info, nearly halving cold
        # compile time and ccache size (#787).
        cmd += [
            "-DCMAKE_CXX_FLAGS_DEBUG=-g1",
            "-DCMAKE_CXX_FLAGS=-O1 -fsanitize=address,undefined -fno-omit-frame-pointer",
            "-DCMAKE_EXE_LINKER_FLAGS=-fsanitize=address,undefined",
        ]
    return cmd


def suite_timeout(profile: str) -> int:
    """Seconds one ctest suite may run: a hang guard, so generous against normal runs.

    The release matrix runs the UI tests in every theme and language plus the 25k fixture.
    ASan/UBSan builds run 1.5-2x slower, and the sanitizer UI suite reached 179.9 s of the
    old 180 s guard on a hosted runner without hanging (#247).
    """
    return {"release": 600, "sanitizer": 360}.get(profile, 180)


# A suite over this share of its timeout is warned about, before a slow runner turns it red.
SUITE_BUDGET_WARNING = 0.6


def record_suite_times(step: dict, junit: Path, suite_limit: int) -> None:
    """Add the slowest suites in ctest's JUnit file to the tests step, and a warning for each
    one close to its timeout. It never changes the verdict: without a readable file, nothing."""
    try:
        times = sorted(((case.get("name", ""), float(case.get("time", 0)))
                        for case in ET.parse(junit).getroot().iter("testcase")),
                       key=lambda suite: suite[1], reverse=True)
    except (OSError, ET.ParseError, ValueError):
        return
    step["slowest_suites"] = [{"name": name, "seconds": round(seconds, 1),
                               "percent_of_timeout": round(100 * seconds / suite_limit)}
                              for name, seconds in times[:5]]
    step["warnings"] = [
        f"{name} took {seconds:.0f} s of its {suite_limit} s timeout: split the class with "
        "CHITRA_TEST_CLASS_IN_PARTS(Name, n) (see CMakeLists.txt) or slim it."
        for name, seconds in times if seconds > SUITE_BUDGET_WARNING * suite_limit]


def compiler_launcher(slots: str | None, ccache: str | None, root: Path) -> str | None:
    """What CMake puts before each compiler. On a machine that several checkouts share, it waits
    for a slot (machine_slot.py), also when `cmake --build` runs in the tree later."""
    if not slots:
        return ccache
    slot = str(root / "scripts/machine_slot.py")
    if not ccache:
        return slot
    if " " in slot:  # ccache splits its prefix at spaces
        return f"{slot};{ccache}"
    return f"env;CCACHE_PREFIX={slot};CCACHE_PREFIX_CPP={slot};{ccache}"


def users_ccache(ccache: str) -> dict:
    """The user's own cache, which every checkout on the machine shares. Asked for here, as the
    steps' HOME is a sandbox without the user's ccache settings."""
    def setting(key):
        return subprocess.check_output([ccache, "--get-config", key], text=True).strip()
    return {"CCACHE_DIR": setting("cache_dir"), "CCACHE_MAXSIZE": setting("max_size"), "CCACHE_NOHASHDIR": "1"}


def step_timeout(name: str, suite_limit: int) -> int:
    """Seconds a whole step may run. Every suite has its own hang guard (suite_timeout), but
    on a machine with few cores they queue: run one after another, the `pr` suites together
    reached the two guards this step used to get (360 s) without any of them hanging."""
    if name in ("bench", "base-build", "upload-probe"):
        return 1500  # the upload probe stops itself after 15 minutes to clean up; a kill would skip that
    if name == "tests":
        return max(900, 4 * suite_limit)  # healthy unsharded `pr` runs on master take 614-637 s
    if name == "flake-hunt":
        return 900  # it starts no run after its 240 s budget, and ends one run after 300 s
    # Cold ASan/UBSan -O1 -g1 builds on 4-vCPU runners take ~8-10 min when ccache is cold.
    return {"build": max(600, 3 * suite_limit), "desktop-ui-tests": 2 * suite_limit}.get(name, 180)


def flake_hunt_steps(root: Path, build: Path, env: dict) -> list:
    """With CHITRA_HUNT_BASE set (CI, on a PR): the test functions changed since that revision,
    run many times on a starved CPU (scripts/qa_hunt.py)."""
    base = env.get("CHITRA_HUNT_BASE")
    if not base:
        return []
    return [("flake-hunt", [sys.executable, root / "scripts/qa_hunt.py", "--build", build,
                            "--changed-against", base])]


FORWARDED_TO_CONTAINER = ("CHITRA_BENCH_BASE", "CHITRA_BENCH_MODE", "CHITRA_BENCH_ROUNDS",
                          "CHITRA_BENCH_RECOMPARE", "CHITRA_HUNT_BASE")


def ctest_parallelism(cpus: int) -> int:
    """Suites to run at once: one per CPU, capped at 8. Under ASan/UBSan 4 suites saturate
    a 4-vCPU runner, which is why pure-Python suites are excluded from the sanitizer profile."""
    return max(1, min(8, cpus))


def execute_step(name, argv, cwd, env, artifacts, timeout=300):
    result = {"name": name, "command": list(map(str, argv)), "status": "FAIL",
              "log": name + ".log", "exit_code": None, "reason": ""}
    started = time.monotonic()
    with (artifacts / result["log"]).open("w") as log:
        log.write(shlex.join(result["command"]) + "\n")
        log.flush()
        try:
            process = subprocess.Popen(result["command"], cwd=cwd, env=env,
                                       stdout=log, stderr=subprocess.STDOUT,
                                       start_new_session=True)
            try:
                result["exit_code"] = process.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                os.killpg(process.pid, signal.SIGKILL)
                process.wait()
                result["reason"] = f"timeout after {timeout}s"
            else:
                result["status"] = "PASS" if process.returncode == 0 else "FAIL"
                if process.returncode:
                    result["reason"] = f"exit {process.returncode}"
        except OSError as error:
            result["reason"] = str(error)
        log.write("\n" + result["reason"] + "\n")
    result["seconds"] = round(time.monotonic() - started, 3)
    print(f"{result['status']}: {name} ({result['seconds']}s)", flush=True)
    return result


def environment_identity(etc: Path = Path("/etc")) -> dict:
    """Which toolchain produced this run: a pinned CI snapshot (ci/setup-arch.sh) or
    an unpinned host, whose results may not reproduce elsewhere."""
    snapshot = etc / "chitra-ci-snapshot"
    packages = etc / "chitra-ci-packages.txt"
    if snapshot.is_file() and packages.is_file():
        return {"pinned": True, "arch_snapshot": snapshot.read_text().strip(),
                "packages_sha256": hashlib.sha256(packages.read_bytes()).hexdigest()}
    return {"pinned": False}


def describe_environment(identity: dict) -> str:
    if identity.get("pinned"):
        return (f"Environment: pinned Arch snapshot {identity['arch_snapshot']} "
                f"(packages `{identity['packages_sha256'][:12]}`, see packages.txt)")
    return "Environment: unpinned host; results may not reproduce in CI (use `bin/qa --container`)"


def ci_image_digest(ci_dir: Path) -> str:
    """Short content hash of ci/ files; shared by local --container builds and ghcr.io CI images."""
    digest = hashlib.sha256()
    for path in sorted(p for p in ci_dir.iterdir() if p.is_file()):
        digest.update(path.name.encode() + b"\0" + path.read_bytes() + b"\0")
    return digest.hexdigest()[:12]


def container_image_tag(ci_dir: Path) -> str:
    """Tag the image by the contents of ci/, so any change there builds a new image."""
    return f"localhost/chitra-ci:{ci_image_digest(ci_dir)}"


def container_run_command(runtime: str, image: str, root: Path, git_common_dir: Path,
                          inner: list, uid: int, gid: int, extra_env: dict | None = None) -> list:
    """Run `inner` in the CI image as the calling user, with the checkout mounted at its
    own path (CMake caches and evidence paths stay valid), a writable fontconfig cache at
    /var/cache/fontconfig, and the git directory read-only (a worktree's .git lives outside
    the checkout)."""
    container_build = root / "build/container"
    cmd = [runtime, "run", "--rm", "--init", "-w", str(root),
           "-v", f"{root}:{root}",
           "-v", f"{container_build / 'fontconfig'}:/var/cache/fontconfig",
           *(["-v", f"{slots}:{slots}"] if (slots := machine_slot.slot_folder()) else []),
           "-e", "HOME=/tmp", "-e", f"{CONTAINER_FLAG}=1",
           "-e", f"CCACHE_DIR={container_build / 'ccache'}",
           "-e", f"UV_CACHE_DIR={container_build / 'uv-cache'}",
           "-e", f"UV_PROJECT_ENVIRONMENT={container_build / 'sync-venv'}"]
    for key, value in sorted((extra_env or {}).items()):
        cmd += ["-e", f"{key}={value}"]
    if not git_common_dir.is_relative_to(root):
        cmd += ["-v", f"{git_common_dir}:{git_common_dir}:ro"]
    cmd += ["--userns=keep-id"] if Path(runtime).name == "podman" else ["--user", f"{uid}:{gid}"]
    return cmd + [image, *inner]


# Rootless podman's `--userns=keep-id` copies the image layer to remap UIDs, which bumps
# `/usr/share/fonts/noto`'s mtime past the checksum recorded in `/var/cache/fontconfig` at
# build time (#556). Without a refreshed system cache, fontconfig falls back to writing into
# `$XDG_CACHE_HOME/fontconfig` on every Qt startup (unlike CI, where `setup-arch.sh` runs in
# the live container). Refreshing the bind-mounted `/var/cache/fontconfig` once keeps it valid.
CONTAINER_FONTCONFIG_SYNC = "fc-cache -s"

# The container installs the sidecar as a wheel, and uv keeps an installed wheel whose
# version didn't change. Rebuild it every run, or the venv keeps stale code and
# migrations after a rebase (CI starts from a fresh venv, so it never sees this).
CONTAINER_SIDECAR_SYNC = "uv sync --frozen --no-editable --reinstall-package chitra-sync --quiet --project sync"


def container_inner_command(qa_args: list[str]) -> list[str]:
    return [
        "bash", "-c",
        f"{CONTAINER_FONTCONFIG_SYNC} && {CONTAINER_SIDECAR_SYNC} && exec python3 scripts/qa.py "
        + shlex.join(qa_args),
    ]


def run_in_container(root: Path, profile: str, args) -> int:
    runtime = shutil.which("podman") or shutil.which("docker")
    if not runtime:
        print("bin/qa --container needs podman or docker", file=sys.stderr)
        return 2
    image = container_image_tag(root / "ci")
    if subprocess.run([runtime, "image", "inspect", image], capture_output=True).returncode:
        print(f"Building {image} from ci/Containerfile (first run downloads the toolchain) ...", flush=True)
        built = subprocess.run([runtime, "build", "-t", image, "-f", str(root / "ci/Containerfile"), str(root / "ci")])
        if built.returncode:
            return built.returncode
    git_common_dir = Path(subprocess.check_output(
        ["git", "rev-parse", "--path-format=absolute", "--git-common-dir"], cwd=root, text=True).strip())
    container_build = root / "build/container"
    (container_build / "ccache").mkdir(parents=True, exist_ok=True)
    (container_build / "fontconfig").mkdir(parents=True, exist_ok=True)
    qa_args = [profile, "--build-root", str(container_build), "--venv", str(container_build / "sync-venv/bin/python"),
               "--jobs", str(args.jobs)]
    if args.build_only:
        qa_args.append("--build-only")
    if args.skip_build:
        qa_args.append("--skip-build")
    if args.shard:
        qa_args += ["--shard", args.shard]
    if args.output:
        qa_args += ["--output", str(args.output.resolve())]
    inner = container_inner_command(qa_args)
    extra_env = {k: v for k, v in os.environ.items() if k in FORWARDED_TO_CONTAINER}
    if profile in BENCH_PARTS:
        extra_env.update(bench_context_on_host(root, container_build))
    return subprocess.run(container_run_command(runtime, image, root, git_common_dir, inner,
                                                os.getuid(), os.getgid(), extra_env)).returncode


def bench_context_on_host(root: Path, build_root: Path) -> dict:
    """The base and the PR's Perf-Accepted context, read where `gh` and its login are
    (the host), so a container run sees the same PR body and labels as CI."""
    base = qa_bench_base.resolve(root, dict(os.environ))
    path = build_root / "bench-context.json"
    path.write_text(json.dumps(qa_bench_base.context(root, base["sha"], dict(os.environ)), indent=2) + "\n")
    return {"CHITRA_BENCH_BASE": base["sha"], "CHITRA_BENCH_MODE": base["mode"], "CHITRA_BENCH_CONTEXT": str(path)}


FAILURE_MARKERS = ("FAIL!", "FAIL:", "***Failed", "AssertionError", "Traceback", "runtime error:",
                   "ERROR: AddressSanitizer", "error:", "Error:", "RESULT: FAIL", " FAIL ", "timeout")


def failure_digest(log_text: str, marker_lines: int = 30, tail_lines: int = 40) -> str:
    """What a reader of the CI job log needs to act on a failed step without
    downloading the evidence: the lines that name the failure, then the end of the log."""
    lines = log_text.splitlines()
    marked = [line for line in lines if any(m in line for m in FAILURE_MARKERS)][:marker_lines]
    parts = []
    if marked:
        parts += ["failure lines:", *("  " + line for line in marked)]
    parts += [f"last {min(tail_lines, len(lines))} lines:", *("  " + line for line in lines[-tail_lines:])]
    return "\n".join(parts)


def working_tree_state(root: Path) -> tuple[str, str]:
    """Return (porcelain_status, content_digest) so QA detects edits to already-dirty
    or untracked files during a run, not just newly modified paths."""
    raw = subprocess.check_output(["git", "status", "--porcelain", "-uall", "-z"], cwd=root)
    digest = hashlib.sha256(raw)
    tokens = raw.split(b"\0")
    i = 0
    while i < len(tokens):
        entry = tokens[i]
        i += 1
        if len(entry) < 4:
            continue
        code, rel = entry[:2], entry[3:]
        if b"R" in code or b"C" in code:
            i += 1  # rename/copy adds an extra source-path token
        path = root / os.fsdecode(rel)
        digest.update(rel + b"\0")
        if path.is_symlink():
            digest.update(b"L" + os.fsencode(os.readlink(path)) + b"\0")
        elif path.is_file():
            digest.update(b"F" + hashlib.sha256(path.read_bytes()).digest())
        else:
            digest.update(b"M\0")
    porcelain = subprocess.check_output(["git", "status", "--porcelain"], cwd=root, text=True).strip()
    return porcelain, digest.hexdigest()


def expected_shard_reports(scheduled_tests: set[str],
                           required_reports: frozenset[str] = REQUIRED_QT_REPORTS) -> tuple[frozenset[str], bool]:
    """Map the CTest suite names scheduled in one shard to the Qt JUnit XML files that shard
    must produce, plus whether chitra_ui_tests_hidpi belongs to this shard."""
    reports: set[str] = set()
    for name in scheduled_tests:
        if name == "chitra_ui_tests_hidpi":
            continue
        if name.startswith("chitra_tests_"):
            report_name = f"chitra_tests__{name.removeprefix('chitra_tests_')}.xml"
        elif name.startswith("chitra_ui_tests_"):
            report_name = f"chitra_ui_tests__{name.removeprefix('chitra_ui_tests_')}.xml"
        else:
            report_name = f"{name}.xml"
        if report_name in required_reports:
            reports.add(report_name)
    return frozenset(reports), "chitra_ui_tests_hidpi" in scheduled_tests


def shard_report_expectations(shard_tests: set[str], all_tests: set[str], profile: str,
                              required_reports: frozenset[str] = REQUIRED_QT_REPORTS) -> tuple[frozenset[str], bool]:
    """Narrow required reports to one shard while preserving the missing-registration safeguard:
    any required report (or HiDPI outside sanitizer) absent from `all_tests` stays required so
    an unregistered suite cannot silently pass across all shards."""
    shard_reports, shard_hidpi = expected_shard_reports(shard_tests, required_reports)
    all_reports, all_hidpi = expected_shard_reports(all_tests, required_reports)
    unregistered = required_reports - all_reports
    need_hidpi = shard_hidpi or (profile != "sanitizer" and not all_hidpi)
    return shard_reports | unregistered, need_hidpi


def scheduled_ctest_names(build: Path, extra_args: list[str]) -> set[str]:
    """Return the CTest suite names selected by `extra_args` (e.g. --label-exclude and -I K,,N)."""
    out = subprocess.check_output(["ctest", "--test-dir", str(build), "-N", *extra_args], text=True)
    return set(re.findall(r"Test\s+#\d+:\s+(\S+)", out))


def check_unexpected_skips(report: dict, artifacts: Path, test_reports: Path,
                           expected_reports: frozenset[str] | None = None,
                           expect_hidpi: bool | None = None) -> None:
    """Copy Qt JUnit reports into evidence and fail on missing/unreadable reports or unexpected
    QSKIPs in the pinned CI environment (so missing libs, D-Bus, or /dev/shm cannot silently pass)."""
    ran = {step["name"]: step["status"] for step in report["steps"]}
    if "tests" not in ran:
        return
    xml_paths = sorted(test_reports.glob("*.xml"))
    enforce_skips = bool((report.get("environment") or {}).get("pinned")) and report["profile"] in EXPECTED_SKIPS
    if not xml_paths and not enforce_skips:
        return
    kept = artifacts / "test-reports"
    kept.mkdir(exist_ok=True)
    problems = []
    allowed = EXPECTED_SKIPS.get(report["profile"], frozenset())
    if enforce_skips and ran["tests"] == "PASS":
        required = REQUIRED_QT_REPORTS if expected_reports is None else expected_reports
        seen_names = {p.name for p in xml_paths}
        for missing in sorted(required - seen_names):
            problems.append(f"missing JUnit report {missing}")
        # The 2x run covers several classes, so it writes chitra_ui_tests_hidpi__<Class>.xml.
        need_hidpi = (expected_reports is None and report["profile"] != "sanitizer") if expect_hidpi is None else expect_hidpi
        if need_hidpi and not any(name.startswith("chitra_ui_tests_hidpi__") for name in seen_names):
            problems.append("missing JUnit report for chitra_ui_tests_hidpi")
    for xml_path in xml_paths:
        shutil.copyfile(xml_path, kept / xml_path.name)
        try:
            cases = list(ET.parse(xml_path).getroot().iter("testcase"))
        except ET.ParseError:
            problems.append(f"unreadable JUnit report {xml_path.name} (did the suite crash?)")
            continue
        if not enforce_skips:
            continue
        for case in cases:
            if case.find("skipped") is None:
                continue
            raw_name = case.get("name", "")
            fn = raw_name.split("(", 1)[0]
            if fn not in allowed:
                problems.append(f"unexpected QSKIP in {xml_path.stem}::{raw_name}")
    if problems or enforce_skips:
        log = artifacts / "skips.log"
        log.write_text("\n".join(problems) + "\n" if problems else "No unexpected QSKIPs.\n")
        status = "FAIL" if problems else "PASS"
        report["steps"].append({"name": "unexpected-skips", "status": status, "log": "skips.log"})
        print(f"{status}: unexpected-skips ({len(problems)} problem(s))", flush=True)


def write_report(artifacts, report):
    report["passed"] = bool(report["steps"]) and all(s["status"] == "PASS" for s in report["steps"])
    (artifacts / "results.json").write_text(json.dumps(report, indent=2) + "\n")
    profile = report["profile"]
    scope_label = {
        "desktop": "Chitra native desktop QA (Wayland/GPU, isolated synthetic catalog)",
        "live-probe": "Chitra opt-in live iCloud probe (cached session recheck)",
        **{p: f"Chitra performance bench, {part} part (300k synthetic library, this commit vs its base)"
           for p, part in BENCH_PARTS.items()},
    }.get(profile, "Chitra offline QA")
    meta = f"Profile: {profile}; commit: `{report['commit']}`; dirty: {report['dirty']}"
    if report.get("shard"):
        meta += f"; shard: {report['shard']}"
    lines = [f"# {scope_label}", "", f"Result: **{'PASS' if report['passed'] else 'FAIL'}**",
             meta, describe_environment(report.get("environment", {})), "",
             "| Check | Status | Evidence |", "|---|---|---|"]
    for step in report["steps"]:
        evidence = f"[log]({step['log']})" if step["log"] else "—"
        lines.append(f"| {step['name']} | {step['status']} | {evidence} |")
    warnings = [warning for step in report["steps"] for warning in step.get("warnings", [])]
    if warnings:
        lines += ["", *(f"Warning: {warning}  " for warning in warnings)]

    if profile == "desktop":
        lines += [
            "", "This result covers native Wayland/GPU UI tests and staged smoke on an isolated synthetic catalog.", "",
            "Additional evidence: **NOT_RUN** — screenshot visual review, cross-application clipboard/drag,",
            "real portals, accessibility/screen reader, performance budgets, live iCloud, and packaged upgrade verification.",
            "Use the release checklist for applicability and evidence; this report is not release approval.", "",
        ]
    elif profile in BENCH_PARTS:
        base = report.get("bench_base") or {}
        if report.get("recompared"):
            detail = (f"Base: `{base.get('sha', '?')}` ({base.get('reason', '?')}), mode {base.get('mode', '?')}. "
                      "Cached measurements were re-evaluated against updated Perf-Accepted/labels; the verdicts are "
                      "in the bench log and [bench-compare.json](bench-compare.json), the samples in [bench.json](bench.json).")
        else:
            detail = (f"Base: `{base.get('sha', '?')}` ({base.get('reason', '?')}), mode {base.get('mode', '?')}. Both builds "
                      "ran on this machine in alternating order; the verdicts are in the bench log and "
                      "[bench-compare.json](bench-compare.json), the samples in [bench.json](bench.json).")
        lines += [
            "", detail, "",
            "Additional evidence: **NOT_RUN** — correctness tests (`./bin/qa pr`), real Wayland/GPU frame pacing",
            "(`bin/bench --platform wayland`), performance on a real library, and visual review.", "",
        ]
    elif profile == "live-probe":
        lines += [
            "", "This result covers unattended cached iCloud session reuse (`chitra probe --recheck --json`)"
            + (" and the upload probe (`upload-probe.json`)" if any(s["name"] == "upload-probe" for s in report["steps"])
               else "") + " only.", "",
            "Additional evidence: **NOT_RUN** — offline/desktop UI gates, visual review, portals, accessibility,",
            "performance budgets, and packaged upgrade verification.", "",
        ]
    else:
        lines += [
            "", "This result covers automated offline checks only.", "",
            "Additional evidence: **NOT_RUN** — screenshot visual review, real desktop/GPU,",
            "cross-application clipboard/drag, real portals, accessibility/screen reader,",
            "performance budgets, live iCloud, and packaged upgrade verification.",
            "Use the release checklist for applicability and evidence; this report is not release approval.", "",
        ]
    (artifacts / "scorecard.md").write_text("\n".join(lines))


BUILD_IDENTITY_FILE = ".qa-build-identity.json"


def build_identity(profile: str, commit: str, tree_digest: str, venv: Path | str) -> dict[str, str]:
    return {"profile": profile, "commit": commit, "tree_digest": tree_digest, "venv": str(venv)}


def verify_build_identity(build: Path, expected: dict[str, str]) -> str | None:
    """Return an error message if `build` does not match the current source identity, else None."""
    if not (build / "CTestTestfile.cmake").is_file():
        return f"--skip-build requires an existing configured build at {build}"
    identity_path = build / BUILD_IDENTITY_FILE
    if not identity_path.is_file():
        return f"--skip-build requires {BUILD_IDENTITY_FILE} in {build} (rebuild without --skip-build)"
    try:
        recorded = json.loads(identity_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        return f"--skip-build could not read {identity_path}: {exc}"
    if recorded != expected:
        return (
            f"--skip-build refuses stale build at {build}: "
            f"recorded {recorded!r} != current {expected!r} (rebuild without --skip-build)"
        )
    return None


def parse_shard(spec: str) -> tuple[int, int]:
    match = re.fullmatch(r"(\d+)/(\d+)", spec)
    if not match:
        raise ValueError("expected K/N (for example 1/2)")
    index, total = int(match.group(1)), int(match.group(2))
    if total < 1 or index < 1 or index > total:
        raise ValueError("require 1 <= K <= N")
    return index, total


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        epilog="For an optional native synthetic preview, use bin/qa try --help. "
               "For deterministic CC0 PR/docs screenshots, use bin/qa shot --help.",
    )
    parser.add_argument("profile", nargs="?", choices=PROFILES, default="pr")
    parser.add_argument("--output", type=Path, help="New artifact directory (must not exist)")
    parser.add_argument("--jobs", type=int, default=min(os.cpu_count() or 2, 8))
    parser.add_argument("--container", action="store_true",
                        help="Run the profile inside the pinned CI image (ci/Containerfile) with podman or docker")
    parser.add_argument("--build-root", type=Path, help="Where profile build trees go (default: build/)")
    parser.add_argument("--venv", type=Path, help="Sidecar Python (default: sync/.venv/bin/python)")
    parser.add_argument("--build-only", action="store_true", help="Stop after configure and build")
    parser.add_argument("--skip-build", action="store_true",
                        help="Skip configure and build, reusing an existing build directory (pr, release, sanitizer)")
    parser.add_argument("--shard", help="Run ctest shard K/N (for example 1/2); shard 1 also runs non-ctest checks")
    parser.add_argument("--uploads", action="store_true",
                        help="live-probe: also upload synthetic files to iCloud, check them, and delete them (#235)")
    parser.add_argument("--recently-deleted", action="store_true",
                        help="live-probe: also ask iCloud, read-only, how it lists Recently Deleted (#24)")
    args = parser.parse_args()
    if args.uploads and (args.profile != "live-probe" or args.container):
        parser.error("--uploads only goes with the live-probe profile, on this host")
    if args.recently_deleted and (args.profile != "live-probe" or args.container):
        parser.error("--recently-deleted only goes with the live-probe profile, on this host")
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if args.build_only and args.skip_build:
        parser.error("--build-only and --skip-build cannot be combined")
    if args.skip_build and args.profile not in ("pr", "release", "sanitizer"):
        parser.error("--skip-build only applies to pr, release, and sanitizer profiles")
    shard: tuple[int, int] | None = None
    if args.shard:
        if args.profile not in ("pr", "release", "sanitizer"):
            parser.error("--shard only applies to pr, release, and sanitizer profiles")
        try:
            shard = parse_shard(args.shard)
        except ValueError as exc:
            parser.error(f"invalid --shard {args.shard!r}: {exc}")
    if args.profile == "desktop" and not os.environ.get("WAYLAND_DISPLAY"):
        parser.error("desktop profile requires an active Wayland session (WAYLAND_DISPLAY is unset)")

    root = Path(__file__).resolve().parents[1]
    if args.container:
        if args.profile in ("desktop", "live-probe"):
            parser.error(f"{args.profile} needs the host session; run it without --container")
        if os.environ.get(CONTAINER_FLAG):
            parser.error("already running inside the CI container")
        return run_in_container(root, args.profile, args)
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S.%fZ")
    artifacts = (args.output or root / "build/qa" / f"{stamp}-{args.profile}").resolve()
    if artifacts.is_relative_to(root) and subprocess.run(
            ["git", "check-ignore", "-q", str(artifacts)], cwd=root).returncode:
        parser.error("--output inside the repository must be git-ignored (use build/qa/ or a path outside the repo)")
    # Refuse reused output, including symlinks: a failed run must not inherit PASS evidence.
    artifacts.mkdir(parents=True, exist_ok=False)
    os.chmod(artifacts, 0o700)
    git = lambda *a: subprocess.check_output(["git", *a], cwd=root, text=True).strip()
    status, start_tree_digest = working_tree_state(root)
    report = {"profile": args.profile, "commit": git("rev-parse", "HEAD"),
              "dirty": bool(status), "started_utc": stamp, "steps": [],
              "environment": environment_identity()}
    if shard is not None:
        report["shard"] = f"{shard[0]}/{shard[1]}"
    if report["environment"]["pinned"]:
        shutil.copyfile("/etc/chitra-ci-packages.txt", artifacts / "packages.txt")
    (artifacts / "working-tree.txt").write_text(status + "\n")

    build_root = args.build_root.resolve() if args.build_root else root / "build"
    # Read before the step environment drops CHITRA_* variables; GITHUB_* picks the base on CI.
    bench_env = {k: v for k, v in os.environ.items() if k.startswith(("CHITRA_BENCH_", "GITHUB_"))}
    build = build_dir_for_profile(root, args.profile, build_root)
    generator = cmake_generator()
    venv_python = args.venv.absolute() if args.venv else root / "sync/.venv/bin/python"
    expected_identity = build_identity(args.profile, report["commit"], start_tree_digest, venv_python)
    if args.skip_build:
        err = verify_build_identity(build, expected_identity)
        if err:
            parser.error(err)
    else:
        drop_tree_of_other_generator(build, generator)
        # Invalidate any prior marker before rebuilding so an interrupted/failed rebuild cannot
        # leave a stale build looking valid for --skip-build.
        (build / BUILD_IDENTITY_FILE).unlink(missing_ok=True)
    ccache = shutil.which("ccache")
    lint = shutil.which("qmllint") or "/usr/lib/qt6/bin/qmllint"

    with tempfile.TemporaryDirectory(prefix="chitra-qa-") as temp:
        sandbox = Path(temp)
        if args.profile == "live-probe":
            # Opt-in live-probe preserves the user's cached session directory for read-only recheck.
            env = os.environ.copy()
            env.pop("CHITRA_OFFLINE", None)
        else:
            strip_desktop = args.profile != "desktop"
            stripped_vars = {"DISPLAY", "WAYLAND_DISPLAY", "HYPRLAND_INSTANCE_SIGNATURE", "DBUS_SESSION_BUS_ADDRESS"}
            env = {k: v for k, v in os.environ.items()
                   if not k.startswith(("CHITRA_", "OMARCHY_LOOK_", "QT_", "QML_"))
                   and (not strip_desktop or k not in stripped_vars)}
            sandbox_dirs = {"HOME": "home", "XDG_DATA_HOME": "data", "XDG_CACHE_HOME": "cache",
                            "XDG_CONFIG_HOME": "config", "XDG_STATE_HOME": "state"}
            if strip_desktop:
                sandbox_dirs["XDG_RUNTIME_DIR"] = "runtime"
            for variable, folder in sandbox_dirs.items():
                path = sandbox / folder
                path.mkdir(mode=0o700)
                env[variable] = str(path)
            env.update(
                CHITRA_OFFLINE="1",
                LANG="C.UTF-8",
                LC_ALL="C.UTF-8",
                TZ="UTC",
                CHITRA_QA_ARTIFACTS=str(artifacts),
                CHITRA_QA_MATRIX="full" if args.profile == "release" else "minimal",
            )
            if args.profile == "desktop":
                env.update(QT_QPA_PLATFORM="wayland", CHITRA_QA_REQUIRE_GPU="1")
            else:
                env.update(QT_QPA_PLATFORM="offscreen", QT_QUICK_BACKEND="software", QT_SCALE_FACTOR="1")

        slots = machine_slot.slot_folder()
        launcher = compiler_launcher(slots, ccache, root)
        configure = cmake_configure_command(root, build, args.profile, launcher, generator,
                                            pinned=report["environment"]["pinned"]) + [f"-DCHITRA_SYNC_PYTHON={venv_python}"]
        if ccache:
            if slots and not os.environ.get(CONTAINER_FLAG):
                env = {**users_ccache(ccache), **env}
            # One cache shared by every profile; HOME is a throwaway sandbox here.
            env.setdefault("CCACHE_DIR", str(build_root / "ccache"))
            env.setdefault("CCACHE_BASEDIR", str(root))
        if args.profile == "sanitizer":
            # Framework process-lifetime allocations obscure app leaks; test invalid accesses/UB here.
            env.update(ASAN_OPTIONS="detect_leaks=0:halt_on_error=1",
                       UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        suite_limit = suite_timeout(args.profile)
        stage = sandbox / "stage"
        env["PYTHONPATH"] = str(root / "sync/src")

        if args.profile == "live-probe":
            steps = [
                ("configure", configure),
                ("build", ["cmake", "--build", build, "--target", "chitra", f"-j{args.jobs}"]),
                ("sidecar-venv", [sys.executable, "-c",
                                  f"import pathlib, sys; p = pathlib.Path({str(venv_python)!r}); "
                                  "sys.exit(0 if p.is_file() else 'Missing sync/.venv — run: cd sync && uv sync --frozen')"]),
                ("live-probe", [sys.executable, root / "scripts/qa_live_probe.py", build / "chitra"]),
            ]
            if args.recently_deleted:
                # Read-only: what iCloud's Recently Deleted index answers (#24). Names and yes/no only.
                steps.append(("recently-deleted-probe", [venv_python, "-m", "chitra_sync.deleted_probe",
                                                         "--report", artifacts / "recently-deleted-probe.json"]))
            if args.uploads:
                # Writes to the signed-in library, then cleans up; refuses to run in CI.
                steps.append(("upload-probe", [venv_python, "-m", "chitra_sync.upload_probe", "--yes-write-to-icloud",
                                               "--report", artifacts / "upload-probe.json",
                                               "--media", root / "fixtures/upload-probe"]))
        elif args.profile in BENCH_PARTS:
            base = qa_bench_base.resolve(root, bench_env)
            report["bench_base"] = base
            context = Path(bench_env["CHITRA_BENCH_CONTEXT"]) if bench_env.get("CHITRA_BENCH_CONTEXT") \
                else artifacts / "bench-context.json"
            recompare = (Path(bench_env["CHITRA_BENCH_RECOMPARE"])
                         if bench_env.get("CHITRA_BENCH_RECOMPARE") and not args.build_only else None)
            if recompare is not None:
                report["recompared"] = True
                steps = []
                if not bench_env.get("CHITRA_BENCH_CONTEXT"):
                    steps.append(("bench-context", [sys.executable, root / "scripts/qa_bench_base.py", "context",
                                                    "--base", base["sha"], "--out", context]))
                steps.append(("bench", [sys.executable, root / "bin/bench", "--recompare", recompare,
                                        "--part", BENCH_PARTS[args.profile],
                                        "--base-label", base["sha"], "--head-label", report["commit"],
                                        "--mode", base["mode"], "--context", context,
                                        "--out", artifacts / "bench.json"]))
            else:
                base_cmake = [f"-DCMAKE_CXX_COMPILER_LAUNCHER={launcher}"] if launcher else []
                steps = [
                    ("configure", configure),
                    ("build", ["cmake", "--build", build, "--target", "chitra", "chitra_bench_fixture",
                               "chitra_bench_hotpaths", f"-j{args.jobs}"]),
                    ("base-build", [sys.executable, root / "scripts/qa_bench_base.py", "build", "--base", base["sha"],
                                    "--build-root", build_root, "--head-build", build, "--jobs", str(args.jobs),
                                    "--", *base_cmake]),
                ]
                if not bench_env.get("CHITRA_BENCH_CONTEXT"):
                    steps.append(("bench-context", [sys.executable, root / "scripts/qa_bench_base.py", "context",
                                                    "--base", base["sha"], "--out", context]))
                # bin/bench builds its own clean HOME/XDG sandboxes and never starts the sidecar.
                steps.append(("bench", [sys.executable, root / "bin/bench", "--no-build", "--build-dir", build,
                                        "--base-build-dir", qa_bench_base.binaries_dir(build_root, base["sha"]),
                                        "--base-label", base["sha"], "--head-label", report["commit"],
                                        "--part", BENCH_PARTS[args.profile], "--mode", base["mode"],
                                        "--context", context, "--out", artifacts / "bench.json",
                                        *(["--rounds", bench_env["CHITRA_BENCH_ROUNDS"]]
                                          if bench_env.get("CHITRA_BENCH_ROUNDS") else [])]))
        elif args.profile == "desktop":
            steps = [
                ("configure", configure),
                ("build", ["cmake", "--build", build, f"-j{args.jobs}"]),
                ("qml-lint", [sys.executable, root / "scripts/qa_lint.py", lint, *sorted((root / "src").glob("*.qml"))]),
                ("desktop-ui-tests", [build / "chitra_ui_tests"]),
                ("install", ["cmake", "--install", build, "--prefix", stage]),
                ("installed-smoke", [sys.executable, root / "scripts/qa_smoke.py", stage, artifacts]),
                ("sidecar-venv", [sys.executable, "-c",
                                  f"import pathlib, sys; p = pathlib.Path({str(venv_python)!r}); "
                                  "sys.exit(0 if p.is_file() else 'Missing sync/.venv — run: cd sync && uv sync --frozen')"]),
                ("sidecar-version", [venv_python, "-P", "-m", "chitra_sync.cli", "--version"]),
                ("installed-migrations", [sys.executable, root / "scripts/qa_migrations.py", stage, venv_python, artifacts]),
            ]
        elif args.profile == "sanitizer":
            # Exclude pure-Python suites and the HiDPI rerun by negative label: a forgotten
            # label costs time rather than dropping ASan/UBSan coverage.
            ctest_shard = ["-I", f"{shard[0]},,{shard[1]}"] if shard and shard[1] > 1 else []
            primary_shard = shard is None or shard[0] == 1
            steps = [
                ("configure", configure),
                ("build", ["cmake", "--build", build, f"-j{args.jobs}"]),
                ("sidecar-venv", [sys.executable, "-c",
                                  f"import pathlib, sys; p = pathlib.Path({str(venv_python)!r}); "
                                  "sys.exit(0 if p.is_file() else 'Missing sync/.venv — run: cd sync && uv sync --frozen')"]),
                ("tests", ["dbus-run-session", "--", "ctest", "--test-dir", build, "--output-on-failure",
                           "--no-tests=error", "--timeout", str(suite_limit), "--output-junit", artifacts / "ctest.xml",
                           "--label-exclude", "pure-python|hidpi", *ctest_shard,
                           "--parallel", str(ctest_parallelism(os.cpu_count() or 1))]),
            ]
            if primary_shard:
                steps += [
                    *flake_hunt_steps(root, build, os.environ),
                    ("install", ["cmake", "--install", build, "--prefix", stage]),
                    ("installed-smoke", [sys.executable, root / "scripts/qa_smoke.py", stage, artifacts]),
                ]
        else:
            ctest_shard = ["-I", f"{shard[0]},,{shard[1]}"] if shard and shard[1] > 1 else []
            primary_shard = shard is None or shard[0] == 1
            steps = [
                ("configure", configure),
                ("build", ["cmake", "--build", build, f"-j{args.jobs}"]),
            ]
            if primary_shard:
                steps.append(("qml-lint", [sys.executable, root / "scripts/qa_lint.py", lint,
                                           *sorted((root / "src").glob("*.qml"))]))
            steps.append(("tests", ["dbus-run-session", "--", "ctest", "--test-dir", build, "--output-on-failure",
                                    "--no-tests=error", "--timeout", str(suite_limit), "--output-junit",
                                    artifacts / "ctest.xml", *ctest_shard,
                                    "--parallel", str(ctest_parallelism(os.cpu_count() or 1))]))
            if primary_shard:
                steps += [
                    ("install", ["cmake", "--install", build, "--prefix", stage]),
                    ("installed-smoke", [sys.executable, root / "scripts/qa_smoke.py", stage, artifacts]),
                    ("sidecar-venv", [sys.executable, "-c",
                                      f"import pathlib, sys; p = pathlib.Path({str(venv_python)!r}); "
                                      "sys.exit(0 if p.is_file() else 'Missing sync/.venv — run: cd sync && uv sync --frozen')"]),
                    ("sidecar-version", [venv_python, "-P", "-m", "chitra_sync.cli", "--version"]),
                    ("installed-migrations", [sys.executable, root / "scripts/qa_migrations.py", stage, venv_python, artifacts]),
                ]
                if args.profile in ("pr", "release") and (root / "fixtures/cc0/manifest.json").is_file():
                    steps.append((
                        "showcase-shots",
                        [sys.executable, root / "scripts/qa_showcase.py", "--qa-bundle",
                         "--binary", stage / "bin/chitra", "--output", artifacts],
                    ))

        test_reports = build / "test-reports"
        test_reports.mkdir(parents=True, exist_ok=True)
        for stale in test_reports.glob("*.xml"):
            stale.unlink()  # a previous run's verdicts must not count for this one
        if args.build_only:
            steps = [step for step in steps if step[0] in ("configure", "build", "base-build")]
        elif args.skip_build:
            steps = [step for step in steps if step[0] not in ("configure", "build")]
        failed = False
        try:
            for name, command in steps:
                if failed:
                    report["steps"].append({"name": name, "status": "NOT_RUN", "log": ""})
                    continue
                limit = step_timeout(name, suite_limit)
                if slots and name in ("build", "base-build", "tests"):
                    limit *= 6  # these wait for other checkouts' builds and tests
                    if name == "tests":
                        command = [root / "scripts/machine_slot.py", "--tests", *command]
                result = execute_step(name, command, root, env, artifacts, timeout=limit)
                if name == "build" and result["status"] == "PASS":
                    (build / BUILD_IDENTITY_FILE).write_text(
                        json.dumps(expected_identity, sort_keys=True) + "\n", encoding="utf-8"
                    )
                if name == "tests":
                    record_suite_times(result, artifacts / "ctest.xml", suite_limit)
                    for warning in result.get("warnings", []):
                        print(f"WARN: {warning}", flush=True)
                report["steps"].append(result)
                failed = result["status"] != "PASS"
            shard_expected: frozenset[str] | None = None
            shard_hidpi: bool | None = None
            tests_passed = any(s["name"] == "tests" and s["status"] == "PASS" for s in report["steps"])
            if shard and shard[1] > 1 and tests_passed:
                base_filter = ["--label-exclude", "pure-python|hidpi"] if args.profile == "sanitizer" else []
                shard_tests = scheduled_ctest_names(build, [*base_filter, "-I", f"{shard[0]},,{shard[1]}"])
                all_tests = scheduled_ctest_names(build, base_filter)
                shard_expected, shard_hidpi = shard_report_expectations(shard_tests, all_tests, args.profile)
            check_unexpected_skips(report, artifacts, test_reports, shard_expected, shard_hidpi)
        finally:
            end_status, end_tree_digest = working_tree_state(root)
            report["tree_changed_during_run"] = (
                end_status != status or end_tree_digest != start_tree_digest
                or git("rev-parse", "HEAD") != report["commit"]
            )
            if report["tree_changed_during_run"]:
                report["steps"].append({"name": "source-stability", "status": "FAIL", "log": "working-tree.txt"})
                if not args.skip_build:
                    (build / BUILD_IDENTITY_FILE).unlink(missing_ok=True)
            write_report(artifacts, report)
    for step in report["steps"]:
        log = artifacts / step["log"] if step.get("log") else None
        if step["status"] == "FAIL" and log and log.is_file():
            print(f"---- {step['name']} failed ({step['log']}) ----")
            print(failure_digest(log.read_text(errors="replace")), flush=True)
    print(f"Evidence: {artifacts / 'scorecard.md'}")
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
