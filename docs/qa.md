# Developing with QA

Read [AGENTS.md](../AGENTS.md) and the
[QA skill](../.agents/skills/chitra-qa/SKILL.md) during planning, not just before
release. They apply to any agent implementing the desktop application.

A normal feature plan includes:

| Acceptance criterion | Fixture / risk | Check | Evidence |
|---|---|---|---|
| Jumping to March 2019 shows March photos after resize | Fixed multi-year catalog; recycled delegates | Window click, visible asset identity, ready image and red fixture pixels | Qt test, PNG |
| Missing original recovers without blocking browsing | Controlled download failure | Sidecar/backend integration test, then successful retry | Test output |
| New custom control works without a mouse | Keyboard focus and accessibility semantics | Qt input test and applicable desktop accessibility check | Automated log + manual result |

Implement the relevant regression with the feature. Run focused tests while
iterating, then the standard gate before handoff:

```bash
./bin/qa pr            # isolated build/qa-pr, core UI workflows & mock sidecar
./bin/qa release       # adds dark/light/da/ar-rtl matrix, 25k scale fixture & release-checklist.md
./bin/qa sanitizer     # separate Debug ASan/UBSan build (build/qa-sanitizer)
./bin/qa desktop       # native Wayland/GPU UI + staged smoke (isolated synthetic catalog)
./bin/qa live-probe    # opt-in read-only cached iCloud recheck (never prompts for password)
./bin/qa bench         # 300k-asset performance bench vs bench/baseline.json (build/qa-bench, bench.json)
```

For sidecar (`sync/`) changes that affect crawl, `changes/zone`, the download queue or
catalog writes, also run `bin/sync-scale` (F0.8b). It drives the real `chitra-sync` code
against a deterministic fake CloudKit zone with 300k assets in temp directories, and
reports crawl time, peak RSS, write-lock hold times seen by a separate "UI" process,
SIGKILL/resume correctness, large-delta and mass-delete costs, and thumbnail backfill
ordering, latency and cancellation. It is opt-in and takes a few minutes. Its
small-scale counterpart, `sync/tests/test_sync_scale.py`, runs in every `bin/qa pr`.
Record the load average it prints next to any numbers you quote.

`bench` wraps `bin/bench --compare` (see README "Benchmarking"): it gates on RSS,
idle CPU/wakeups and the startup module set everywhere, and on timings only on the
machine that recorded the baseline. Run it on a quiet machine, not alongside other
builds or the sanitizer profile; the scorecard's `bench.json` records the load average.
Its 300k fixture (`build/chitra_bench_fixture`) is a performance workload: an iCloud
source with realistic mix (video, Live Photos, shared zone, clustered dates) and
pooled JPEG thumbnails. The release profile's 25k scale fixture in
`tests/qa_ui_tests.cpp` is a correctness oracle instead: a local source whose known
months carry known colours, so scrubber jumps can be checked by pixel. Keep the two
separate; neither can stand in for the other.

The runner configures/builds each profile into its own `build/qa-<profile>/`
directory (leaving developer `build/` untouched), lints QML, runs CTest suites,
stages an install, checks the staged executable's CLI and rendered fixture PNG
(rejecting QML stderr errors and blank renders; the folder fixture is opened with
`CHITRA_EXPERIMENTAL_LOCAL_FOLDERS=1`, and a default launch must refuse it), and verifies the locked
`sync/.venv` sidecar entrypoint. Install dependencies as documented in README
first (`cd sync && uv sync --frozen`). Offline profiles use private temporary
HOME/XDG directories and software rendering; `desktop` preserves the live
Wayland/GPU display while still isolating HOME/XDG data/cache/config; `live-probe`
is strictly opt-in and only runs `chitra probe --recheck --json` with redacted output.
Commands have timeouts; failure stops later checks, which are marked NOT_RUN. No
automatic retry or interactive login occurs. Existing `bin/test` remains usable.

Each run creates a new private `build/qa/<timestamp>-<profile>/` directory with a
Markdown scorecard, JSON results, CTest JUnit, logs, UI PNGs, and source identity.
Use `--output /new/path` for another destination; existing paths are refused to
prevent stale evidence reuse. `--jobs N` controls build parallelism. Dirty runs
are labelled: they verify the working tree, not necessarily the named commit.
The runner also fails if tracked sources change while it runs. Do not share
artifacts without checking their contents. Reports are retained locally in the
ignored build tree and uploaded by CI even when checks fail.

The release profile's PNGs require visual review; automated screenshots alone
do not establish acceptable layout. Headless PASS does not establish real
Wayland/portal/clipboard integration, GPU performance, live iCloud behavior,
screen-reader usability or package upgrades. Use the
[release checklist](../.agents/skills/chitra-qa/checklists/release.md) to record
applicable evidence and gaps. CI blocks on executable failures; hosting branch
protection must require its check to prevent merges outside that policy.

For C++ memory checks, the sanitizer profile enables AddressSanitizer and UBSan
and disables leak detection for framework process-lifetime allocations. It does
not substitute for a leak investigation or a thread sanitizer. Run it separately
from performance measurements. Debug builds (including `sanitizer`) also enable
the >16 ms GUI-thread watchdog (F0.2), which logs a symbolized backtrace on
blocking GUI dispatches and causes `bin/bench` (with `--require-watchdog` or
any Debug build) to fail if stalls occur during scripted runs; Release builds
compile the watchdog out completely.

Automation architecture: use Qt Test against real QML and synthetic SQLite/local
images, alongside Python sidecar tests. Keep external services behind controlled
boundaries. `QAbstractItemModelTester` checks the row model during UI operations.
If future exploration needs remote control, evaluate Qt automation tools such as
Spix or Squish before maintaining a custom socket protocol.
