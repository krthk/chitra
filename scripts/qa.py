#!/usr/bin/env python3
"""Repeatable Chitra QA gate. Standard library only."""
import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import time


PROFILES = ("pr", "release", "sanitizer", "desktop", "live-probe", "bench")


def build_dir_for_profile(root: Path, profile: str) -> Path:
    return root / f"build/qa-{profile}"


def cmake_configure_command(root: Path, build: Path, profile: str) -> list:
    build_type = "Debug" if profile == "sanitizer" else "Release"
    cmd = ["cmake", "-S", root, "-B", build, f"-DCMAKE_BUILD_TYPE={build_type}"]
    if profile == "sanitizer":
        cmd += [
            "-DCMAKE_CXX_FLAGS=-fsanitize=address,undefined -fno-omit-frame-pointer",
            "-DCMAKE_EXE_LINKER_FLAGS=-fsanitize=address,undefined",
        ]
    return cmd


def ctest_parallelism(cpus: int) -> int:
    """Suites to run at once. Several suites keep generous wall-clock guards, and a
    2-vCPU CI runner has no spare core, so parallelism only uses cores to spare."""
    return max(1, min(8, cpus // 4))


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


def write_release_checklist(artifacts: Path, report: dict) -> None:
    auto_status = "PASS" if report["passed"] else "FAIL"
    lines = [
        "# Chitra release checklist completion record",
        "",
        f"- Commit: `{report['commit']}` (dirty: `{report['dirty']}`)",
        f"- Automated `./bin/qa release` gate: **{auto_status}** ([scorecard](scorecard.md))",
        "",
        "| Area | Status | Evidence / Notes |",
        "|---|---|---|",
        f"| Automated release gate (dark/light/da/ar-rtl + 25k scale + smoke) | {auto_status} | [scorecard.md](scorecard.md) |",
        "| Visual review of generated PNG screenshots | NOT_RUN | Inspect PNGs in this directory |",
        "| Native desktop Wayland/GPU run (`./bin/qa desktop`) | NOT_RUN | Record desktop scorecard path |",
        "| Sanitizer build (`./bin/qa sanitizer`) | NOT_RUN | Record sanitizer scorecard or CI run |",
        "| Live iCloud cached-session recheck (`./bin/qa live-probe`) | NOT_RUN | Record redacted probe log (or N/A) |",
        "| Cross-app clipboard, drag-and-drop & xdg-desktop-portal | NOT_RUN | Manual desktop verification |",
        "| Accessibility / screen reader / keyboard-only pass | NOT_RUN | Manual desktop verification |",
        "| Performance & memory budgets on real library | NOT_RUN | Record CPU/RSS/GPU measurements |",
        "| Packaged install & upgrade verification | NOT_RUN | Clean prefix / PKGBUILD check |",
        "",
    ]
    (artifacts / "release-checklist.md").write_text("\n".join(lines))


def write_report(artifacts, report):
    report["passed"] = bool(report["steps"]) and all(s["status"] == "PASS" for s in report["steps"])
    (artifacts / "results.json").write_text(json.dumps(report, indent=2) + "\n")
    profile = report["profile"]
    scope_label = {
        "desktop": "Chitra native desktop QA (Wayland/GPU, isolated synthetic catalog)",
        "live-probe": "Chitra opt-in live iCloud probe (cached session recheck)",
        "bench": "Chitra performance bench (300k synthetic library, offscreen software rendering)",
    }.get(profile, "Chitra offline QA")
    lines = [f"# {scope_label}", "", f"Result: **{'PASS' if report['passed'] else 'FAIL'}**",
             f"Profile: {profile}; commit: `{report['commit']}`; dirty: {report['dirty']}", "",
             "| Check | Status | Evidence |", "|---|---|---|"]
    for step in report["steps"]:
        evidence = f"[log]({step['log']})" if step["log"] else "—"
        lines.append(f"| {step['name']} | {step['status']} | {evidence} |")

    if profile == "desktop":
        lines += [
            "", "This result covers native Wayland/GPU UI tests and staged smoke on an isolated synthetic catalog.", "",
            "Additional evidence: **NOT_RUN** — screenshot visual review, cross-application clipboard/drag,",
            "real portals, accessibility/screen reader, performance budgets, live iCloud, and packaged upgrade verification.",
            "Use the release checklist for applicability and evidence; this report is not release approval.", "",
        ]
    elif profile == "bench":
        lines += [
            "", "This result compares offscreen/software-rendered performance (RSS, idle CPU and wakeups,",
            "startup modules, startup/viewer/layout/fling timings) with `bench/baseline.json`; metrics are in",
            "[bench.json](bench.json) and the comparison table in the bench log. Timings only gate on the",
            "baseline's host and are advisory elsewhere; check the recorded load average before trusting them.", "",
            "Additional evidence: **NOT_RUN** — correctness tests (`./bin/qa pr`), real Wayland/GPU frame pacing",
            "(`bin/bench --platform wayland`), performance on a real library, and visual review.", "",
        ]
    elif profile == "live-probe":
        lines += [
            "", "This result covers unattended cached iCloud session reuse (`chitra probe --recheck --json`) only.", "",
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
    if profile == "release":
        write_release_checklist(artifacts, report)


def source_manifest(root):
    paths = subprocess.check_output(["git", "ls-files", "-z", "--cached", "--others", "--exclude-standard"], cwd=root)
    result = {}
    for raw in paths.split(b"\0"):
        if not raw:
            continue
        name = os.fsdecode(raw)
        path = root / name
        if path.is_symlink():
            result[name] = "symlink:" + os.readlink(path)
        elif path.is_file():
            result[name] = hashlib.sha256(path.read_bytes()).hexdigest()
        else:
            result[name] = "missing"
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", nargs="?", choices=PROFILES, default="pr")
    parser.add_argument("--output", type=Path, help="New artifact directory (must not exist)")
    parser.add_argument("--jobs", type=int, default=min(os.cpu_count() or 2, 8))
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if args.profile == "desktop" and not os.environ.get("WAYLAND_DISPLAY"):
        parser.error("desktop profile requires an active Wayland session (WAYLAND_DISPLAY is unset)")

    root = Path(__file__).resolve().parents[1]
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S.%fZ")
    artifacts = (args.output or root / "build/qa" / f"{stamp}-{args.profile}").resolve()
    if artifacts.is_relative_to(root) and subprocess.run(
            ["git", "check-ignore", "-q", str(artifacts)], cwd=root).returncode:
        parser.error("--output inside the repository must be git-ignored (use build/qa/ or a path outside the repo)")
    # Refuse reused output, including symlinks: a failed run must not inherit PASS evidence.
    artifacts.mkdir(parents=True, exist_ok=False)
    os.chmod(artifacts, 0o700)
    git = lambda *a: subprocess.check_output(["git", *a], cwd=root, text=True).strip()
    status = git("status", "--porcelain")
    report = {"profile": args.profile, "commit": git("rev-parse", "HEAD"),
              "dirty": bool(status), "started_utc": stamp, "steps": []}
    (artifacts / "working-tree.txt").write_text(status + "\n")
    (artifacts / "tracked.diff").write_text(git("diff", "HEAD", "--binary") + "\n")
    manifest = source_manifest(root)
    (artifacts / "source-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")

    build = build_dir_for_profile(root, args.profile)
    venv_python = root / "sync/.venv/bin/python"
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

        configure = cmake_configure_command(root, build, args.profile)
        if args.profile == "sanitizer":
            # Framework process-lifetime allocations obscure app leaks; test invalid accesses/UB here.
            env.update(ASAN_OPTIONS="detect_leaks=0:halt_on_error=1",
                       UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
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
        elif args.profile == "bench":
            steps = [
                ("configure", configure),
                ("build", ["cmake", "--build", build, "--target", "chitra", "chitra_bench_fixture", f"-j{args.jobs}"]),
                # bin/bench builds its own clean HOME/XDG sandbox and never starts the sidecar.
                ("bench", [sys.executable, root / "bin/bench", "--no-build", "--build-dir", build,
                           "--compare", "--out", artifacts / "bench.json"]),
            ]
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
        else:
            steps = [
                ("configure", configure),
                ("build", ["cmake", "--build", build, f"-j{args.jobs}"]),
                ("qml-lint", [sys.executable, root / "scripts/qa_lint.py", lint, *sorted((root / "src").glob("*.qml"))]),
                ("tests", ["dbus-run-session", "--", "ctest", "--test-dir", build, "--output-on-failure",
                           "--no-tests=error", "--timeout", "180", "--output-junit", artifacts / "ctest.xml",
                           "--parallel", str(ctest_parallelism(os.cpu_count() or 1))]),
                ("install", ["cmake", "--install", build, "--prefix", stage]),
                ("installed-smoke", [sys.executable, root / "scripts/qa_smoke.py", stage, artifacts]),
                ("sidecar-venv", [sys.executable, "-c",
                                  f"import pathlib, sys; p = pathlib.Path({str(venv_python)!r}); "
                                  "sys.exit(0 if p.is_file() else 'Missing sync/.venv — run: cd sync && uv sync --frozen')"]),
                ("sidecar-version", [venv_python, "-P", "-m", "chitra_sync.cli", "--version"]),
                ("installed-migrations", [sys.executable, root / "scripts/qa_migrations.py", stage, venv_python, artifacts]),
            ]

        failed = False
        try:
            for name, command in steps:
                if failed:
                    report["steps"].append({"name": name, "status": "NOT_RUN", "log": ""})
                    continue
                timeout = 600 if name in ("build", "bench") else (240 if name in ("tests", "desktop-ui-tests") else 180)
                result = execute_step(name, command, root, env, artifacts, timeout=timeout)
                report["steps"].append(result)
                failed = result["status"] != "PASS"
        finally:
            end_status = git("status", "--porcelain")
            report["tree_changed_during_run"] = end_status != status or git("rev-parse", "HEAD") != report["commit"]
            # Capture content changes even if the porcelain status remains identical.
            report["tree_changed_during_run"] |= git("diff", "HEAD", "--binary") + "\n" != (artifacts / "tracked.diff").read_text()
            report["tree_changed_during_run"] |= source_manifest(root) != manifest
            if report["tree_changed_during_run"]:
                report["steps"].append({"name": "source-stability", "status": "FAIL", "log": "working-tree.txt"})
            write_report(artifacts, report)
    print(f"Evidence: {artifacts / 'scorecard.md'}")
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
