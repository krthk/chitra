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

sys.path.insert(0, str(Path(__file__).resolve().parent))
import qa_bench_base  # noqa: E402
import qa_journeys  # noqa: E402

PROFILES = ("pr", "release", "sanitizer", "desktop", "live-probe", "bench", "bench-runtime", "bench-static", "ci")
# bench = both parts in one run; CI runs each part as its own job (bench/benchlib.py).
BENCH_PARTS = {"bench": "all", "bench-runtime": "runtime", "bench-static": "static"}
JOURNEYS = Path(__file__).resolve().parents[1] / "tests/journeys.json"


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


def cmake_configure_command(root: Path, build: Path, profile: str, ccache: str | None = None,
                            generator: str = "Unix Makefiles") -> list:
    build_type = "Debug" if profile == "sanitizer" else "Release"
    cmd = ["cmake", "-S", root, "-B", build, "-G", generator, f"-DCMAKE_BUILD_TYPE={build_type}"]
    if ccache:
        cmd.append(f"-DCMAKE_CXX_COMPILER_LAUNCHER={ccache}")
    if profile == "sanitizer":
        cmd += [
            "-DCMAKE_CXX_FLAGS=-fsanitize=address,undefined -fno-omit-frame-pointer",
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


def step_timeout(name: str, suite_limit: int) -> int:
    """Seconds a whole step may run. Every suite has its own hang guard (suite_timeout), but
    on a machine with few cores they queue: run one after another, the `pr` suites together
    reached the two guards this step used to get (360 s) without any of them hanging."""
    if name in ("bench", "base-build", "upload-probe"):
        return 1500  # the upload probe stops itself after 15 minutes to clean up; a kill would skip that
    if name == "tests":
        return 4 * suite_limit
    return {"build": 600, "desktop-ui-tests": 2 * suite_limit}.get(name, 180)


def ctest_parallelism(cpus: int) -> int:
    """Suites to run at once: one per CPU. The Qt suites mostly wait for timers, animations
    and worker threads: each used about a quarter of one core in Release and under half of
    one with ASan/UBSan, so one after another they left a 4-vCPU CI runner idle."""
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


def container_image_tag(ci_dir: Path) -> str:
    """Tag the image by the contents of ci/, so any change there builds a new image."""
    digest = hashlib.sha256()
    for path in sorted(p for p in ci_dir.iterdir() if p.is_file()):
        digest.update(path.name.encode() + b"\0" + path.read_bytes() + b"\0")
    return f"localhost/chitra-ci:{digest.hexdigest()[:12]}"


def container_run_command(runtime: str, image: str, root: Path, git_common_dir: Path,
                          inner: list, uid: int, gid: int, extra_env: dict | None = None) -> list:
    """Run `inner` in the CI image as the calling user, with the checkout mounted at its
    own path (CMake caches and evidence paths stay valid) and the git directory
    read-only (a worktree's .git lives outside the checkout)."""
    container_build = root / "build/container"
    cmd = [runtime, "run", "--rm", "--init", "-w", str(root),
           "-v", f"{root}:{root}", "-e", "HOME=/tmp", "-e", f"{CONTAINER_FLAG}=1",
           "-e", f"CCACHE_DIR={container_build / 'ccache'}",
           "-e", f"UV_CACHE_DIR={container_build / 'uv-cache'}",
           "-e", f"UV_PROJECT_ENVIRONMENT={container_build / 'sync-venv'}"]
    for key, value in sorted((extra_env or {}).items()):
        cmd += ["-e", f"{key}={value}"]
    if not git_common_dir.is_relative_to(root):
        cmd += ["-v", f"{git_common_dir}:{git_common_dir}:ro"]
    cmd += ["--userns=keep-id"] if Path(runtime).name == "podman" else ["--user", f"{uid}:{gid}"]
    return cmd + [image, *inner]


# The container installs the sidecar as a wheel, and uv keeps an installed wheel whose
# version didn't change. Rebuild it every run, or the venv keeps stale code and
# migrations after a rebase (CI starts from a fresh venv, so it never sees this).
CONTAINER_SIDECAR_SYNC = "uv sync --frozen --no-editable --reinstall-package chitra-sync --quiet --project sync"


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
    qa_args = [profile, "--build-root", str(container_build), "--venv", str(container_build / "sync-venv/bin/python"),
               "--jobs", str(args.jobs)]
    if args.output:
        qa_args += ["--output", str(args.output.resolve())]
    inner = ["bash", "-c", f"{CONTAINER_SIDECAR_SYNC} && exec python3 scripts/qa.py " + shlex.join(qa_args)]
    extra_env = {k: v for k, v in os.environ.items()
                 if k in ("CHITRA_BENCH_BASE", "CHITRA_BENCH_MODE", "CHITRA_BENCH_ROUNDS")}
    if profile == "ci" or profile in BENCH_PARTS:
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


def check_journeys(report: dict, artifacts: Path, test_reports: Path) -> None:
    """Add the core-journeys verdict for whatever this profile ran (Qt reports from
    ctest, bench verdicts from bin/bench) as its own step."""
    ran = {step["name"]: step["status"] for step in report["steps"]}
    qt = None
    if "tests" in ran and any(test_reports.glob("*.xml")):
        # Evidence keeps its own copy: the build tree is reused by the next run.
        kept = artifacts / "test-reports"
        kept.mkdir(exist_ok=True)
        for xml in test_reports.glob("*.xml"):
            shutil.copyfile(xml, kept / xml.name)
        qt = qa_journeys.qt_results(kept)
    compare = artifacts / "bench-compare.json"
    bench = qa_journeys.bench_results([compare]) if compare.is_file() else None
    if qt is None and bench is None:
        return
    rows = qa_journeys.evaluate(qa_journeys.load(JOURNEYS), qt, ran, bench)
    report["journeys"] = rows
    (artifacts / "journeys.md").write_text(qa_journeys.to_markdown(rows) + "\n")
    status = "FAIL" if qa_journeys.failed(rows) else "PASS"
    report["steps"].append({"name": "journeys", "status": status, "log": "journeys.md"})
    print(f"{status}: journeys ({sum(r['status'] == 'PASS' for r in rows)}/{len(rows)})", flush=True)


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
        **{p: f"Chitra performance bench, {part} part (300k synthetic library, this commit vs its base)"
           for p, part in BENCH_PARTS.items()},
    }.get(profile, "Chitra offline QA")
    lines = [f"# {scope_label}", "", f"Result: **{'PASS' if report['passed'] else 'FAIL'}**",
             f"Profile: {profile}; commit: `{report['commit']}`; dirty: {report['dirty']}",
             describe_environment(report.get("environment", {})), "",
             "| Check | Status | Evidence |", "|---|---|---|"]
    for step in report["steps"]:
        evidence = f"[log]({step['log']})" if step["log"] else "—"
        lines.append(f"| {step['name']} | {step['status']} | {evidence} |")

    if report.get("journeys"):
        lines += ["", "## Core journeys", "", qa_journeys.to_markdown(report["journeys"])]

    if profile == "desktop":
        lines += [
            "", "This result covers native Wayland/GPU UI tests and staged smoke on an isolated synthetic catalog.", "",
            "Additional evidence: **NOT_RUN** — screenshot visual review, cross-application clipboard/drag,",
            "real portals, accessibility/screen reader, performance budgets, live iCloud, and packaged upgrade verification.",
            "Use the release checklist for applicability and evidence; this report is not release approval.", "",
        ]
    elif profile in BENCH_PARTS:
        base = report.get("bench_base") or {}
        lines += [
            "", f"Base: `{base.get('sha', '?')}` ({base.get('reason', '?')}), mode {base.get('mode', '?')}. Both builds",
            "ran on this machine in alternating order; the verdicts are in the bench log and",
            "[bench-compare.json](bench-compare.json), the samples in [bench.json](bench.json).", "",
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
    parser.add_argument("--no-container", action="store_true",
                        help="ci: run on this host instead of the pinned CI image (results may differ from CI)")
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
    if args.profile == "desktop" and not os.environ.get("WAYLAND_DISPLAY"):
        parser.error("desktop profile requires an active Wayland session (WAYLAND_DISPLAY is unset)")

    root = Path(__file__).resolve().parents[1]
    if args.profile == "ci":
        if not os.environ.get(CONTAINER_FLAG) and not args.no_container:
            return run_in_container(root, "ci", args)
        import qa_ci
        passthrough = []
        if args.build_root:
            passthrough += ["--build-root", str(args.build_root.resolve())]
        if args.venv:
            passthrough += ["--venv", str(args.venv.absolute())]
        return qa_ci.run(root, args, passthrough)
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
    status = git("status", "--porcelain")
    report = {"profile": args.profile, "commit": git("rev-parse", "HEAD"),
              "dirty": bool(status), "started_utc": stamp, "steps": [],
              "environment": environment_identity()}
    if report["environment"]["pinned"]:
        shutil.copyfile("/etc/chitra-ci-packages.txt", artifacts / "packages.txt")
    (artifacts / "working-tree.txt").write_text(status + "\n")
    (artifacts / "tracked.diff").write_text(git("diff", "HEAD", "--binary") + "\n")
    manifest = source_manifest(root)
    (artifacts / "source-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")

    build_root = args.build_root.resolve() if args.build_root else root / "build"
    # Read before the step environment drops CHITRA_* variables; GITHUB_* picks the base on CI.
    bench_env = {k: v for k, v in os.environ.items() if k.startswith(("CHITRA_BENCH_", "GITHUB_"))}
    build = build_dir_for_profile(root, args.profile, build_root)
    generator = cmake_generator()
    drop_tree_of_other_generator(build, generator)
    venv_python = args.venv.absolute() if args.venv else root / "sync/.venv/bin/python"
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

        configure = cmake_configure_command(root, build, args.profile, ccache, generator) + [f"-DCHITRA_SYNC_PYTHON={venv_python}"]
        if ccache:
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
            base_cmake = [f"-DCMAKE_CXX_COMPILER_LAUNCHER={ccache}"] if ccache else []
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
        else:
            steps = [
                ("configure", configure),
                ("build", ["cmake", "--build", build, f"-j{args.jobs}"]),
                ("qml-lint", [sys.executable, root / "scripts/qa_lint.py", lint, *sorted((root / "src").glob("*.qml"))]),
                ("tests", ["dbus-run-session", "--", "ctest", "--test-dir", build, "--output-on-failure",
                           "--no-tests=error", "--timeout", str(suite_limit), "--output-junit", artifacts / "ctest.xml",
                           "--parallel", str(ctest_parallelism(os.cpu_count() or 1))]),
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
        for stale in test_reports.glob("*.xml"):
            stale.unlink()  # a previous run's verdicts must not count for this one
        if args.build_only:
            steps = [step for step in steps if step[0] in ("configure", "build", "base-build")]
        failed = False
        try:
            for name, command in steps:
                if failed:
                    report["steps"].append({"name": name, "status": "NOT_RUN", "log": ""})
                    continue
                result = execute_step(name, command, root, env, artifacts, timeout=step_timeout(name, suite_limit))
                report["steps"].append(result)
                failed = result["status"] != "PASS"
            check_journeys(report, artifacts, test_reports)
        finally:
            end_status = git("status", "--porcelain")
            report["tree_changed_during_run"] = end_status != status or git("rev-parse", "HEAD") != report["commit"]
            # Capture content changes even if the porcelain status remains identical.
            report["tree_changed_during_run"] |= git("diff", "HEAD", "--binary") + "\n" != (artifacts / "tracked.diff").read_text()
            report["tree_changed_during_run"] |= source_manifest(root) != manifest
            if report["tree_changed_during_run"]:
                report["steps"].append({"name": "source-stability", "status": "FAIL", "log": "working-tree.txt"})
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
