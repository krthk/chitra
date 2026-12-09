#!/usr/bin/env python3
"""Offline Chitra gate. Standard library only; never uses a personal catalog."""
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
import tempfile
import time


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


def write_report(artifacts, report):
    report["passed"] = bool(report["steps"]) and all(s["status"] == "PASS" for s in report["steps"])
    (artifacts / "results.json").write_text(json.dumps(report, indent=2) + "\n")
    lines = ["# Chitra offline QA", "", f"Result: **{'PASS' if report['passed'] else 'FAIL'}**",
             f"Profile: {report['profile']}; commit: `{report['commit']}`; dirty: {report['dirty']}", "",
             "| Check | Status | Evidence |", "|---|---|---|"]
    for step in report["steps"]:
        evidence = f"[log]({step['log']})" if step["log"] else "—"
        lines.append(f"| {step['name']} | {step['status']} | {evidence} |")
    lines += ["", "This result covers automated offline checks only.", "",
              "Additional evidence: **NOT_RUN** — screenshot visual review, real desktop/GPU,",
              "cross-application clipboard/drag, real portals, accessibility/screen reader,",
              "performance budgets, live iCloud, and packaged upgrade verification.",
              "Use the release checklist for applicability and evidence; this report is not release approval.", ""]
    (artifacts / "scorecard.md").write_text("\n".join(lines))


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
    parser.add_argument("profile", nargs="?", choices=["pr", "release", "sanitizer"], default="pr")
    parser.add_argument("--output", type=Path, help="New artifact directory (must not exist)")
    parser.add_argument("--jobs", type=int, default=min(os.cpu_count() or 2, 8))
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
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
    build = root / ("build/qa-sanitizer" if args.profile == "sanitizer" else "build")
    python = root / "sync/.venv/bin/python"
    if not python.exists():
        python = Path(shutil.which("python3") or "python3")
    lint = shutil.which("qmllint") or "/usr/lib/qt6/bin/qmllint"
    with tempfile.TemporaryDirectory(prefix="chitra-qa-") as temp:
        sandbox = Path(temp)
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(("CHITRA_", "OMARCHY_LOOK_", "QT_", "QML_"))
               and k not in {"DISPLAY", "WAYLAND_DISPLAY", "HYPRLAND_INSTANCE_SIGNATURE", "DBUS_SESSION_BUS_ADDRESS"}}
        for variable, folder in {"HOME": "home", "XDG_DATA_HOME": "data", "XDG_CACHE_HOME": "cache",
                                 "XDG_CONFIG_HOME": "config", "XDG_STATE_HOME": "state",
                                 "XDG_RUNTIME_DIR": "runtime"}.items():
            path = sandbox / folder
            path.mkdir(mode=0o700)
            env[variable] = str(path)
        env.update(CHITRA_OFFLINE="1", QT_QPA_PLATFORM="offscreen", QT_QUICK_BACKEND="software",
                   QT_SCALE_FACTOR="1", LANG="C.UTF-8", LC_ALL="C.UTF-8", TZ="UTC",
                   CHITRA_QA_ARTIFACTS=str(artifacts),
                   CHITRA_QA_MATRIX="full" if args.profile == "release" else "minimal")
        configure = ["cmake", "-S", root, "-B", build, "-DCMAKE_BUILD_TYPE=Release"]
        if args.profile == "sanitizer":
            configure += ["-DCMAKE_BUILD_TYPE=Debug", "-DCMAKE_CXX_FLAGS=-fsanitize=address,undefined -fno-omit-frame-pointer",
                          "-DCMAKE_EXE_LINKER_FLAGS=-fsanitize=address,undefined"]
            # Framework process-lifetime allocations obscure app leaks; test invalid accesses/UB here.
            env.update(ASAN_OPTIONS="detect_leaks=0:halt_on_error=1", UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
        stage = sandbox / "stage"
        # The QML exception is the existing Qt metadata limitation; all other diagnostics fail.
        steps = [
            ("configure", configure),
            ("build", ["cmake", "--build", build, f"-j{args.jobs}"]),
            ("qml-lint", ["python3", root / "scripts/qa_lint.py", lint, *sorted((root / "src").glob("*.qml"))]),
            ("tests", ["dbus-run-session", "--", "ctest", "--test-dir", build, "--output-on-failure",
                       "--no-tests=error", "--timeout", "120", "--output-junit", artifacts / "ctest.xml"]),
            ("install", ["cmake", "--install", build, "--prefix", stage]),
            ("installed-smoke", ["python3", root / "scripts/qa_smoke.py", stage, artifacts]),
            ("sidecar-version", [python, "-P", "-m", "chitra_sync.cli", "--version"]),
        ]
        env["PYTHONPATH"] = str(root / "sync/src")
        failed = False
        try:
            for name, command in steps:
                if failed:
                    report["steps"].append({"name": name, "status": "NOT_RUN", "log": ""})
                    continue
                result = execute_step(name, command, root, env, artifacts, timeout=600 if name == "build" else 300)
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
