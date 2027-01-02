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
iterating, then `./bin/test` before pushing. CI runs `pr`, `sanitizer`, `bench-runtime`
and `bench-static` on every PR, and nothing merges until all four pass. Every night
that `master` changed, CI also runs `release`, `bin/sync-scale` and the Arch package build
([nightly.yml](../.github/workflows/nightly.yml)). Timing-sensitive checks run only in CI because several agents share the
development machine; a local bench verdict is advisory unless the machine is quiet.

```bash
./bin/qa --container pr  # optional: CI's pr job in its pinned container, to debug a CI failure
./bin/qa pr            # isolated build/qa-pr, core UI workflows & mock sidecar (unpinned host)
./bin/qa release       # adds dark/light/da/ar-rtl matrix & 25k scale fixture
./bin/qa sanitizer     # separate Debug -O1 -g1 ASan/UBSan build (build/qa-sanitizer), C++ suites only
./bin/qa desktop       # native Wayland/GPU UI + staged smoke (isolated synthetic catalog)
./bin/qa live-probe    # opt-in read-only cached iCloud recheck (never prompts for password)
./bin/qa live-probe --recently-deleted  # owner only, read-only: how iCloud lists Recently Deleted (#24)
./bin/qa live-probe --uploads  # owner only: also upload synthetic files to iCloud, check them, delete them (#235)
./bin/qa bench         # 300k-asset bench: this commit vs its base on this machine (both parts; CI runs them as bench-runtime / bench-static)
```

### Optional interactive preview

Use a synthetic native app when the owner wants to judge a feature's feel, or an
agent would benefit from that feedback before finishing the feature set:

```bash
./bin/qa try                       # build this checkout and open a native preview (65k library with CC0 pool)
./bin/qa try --showcase            # open the curated 100-item CC0 showcase (playable videos, Live Photos, EXIF, mock sidecar)
./bin/qa try --count 25000         # choose a smaller synthetic scale library
./bin/qa try --prepare-only        # prepare a runnable preview without opening it
```

[AGENTS.md](../AGENTS.md#plan--implement--verify--ship--hand-off) says when to offer
a preview; it is never a required approval. Do not run performance benchmarks while
someone is interacting with one.

The command builds only the app and existing fixture generator. Each invocation
gets a private `build/qa/try-*/` profile and a copy of that build, so a subsequent
rebuild cannot silently change the preview already handed to the owner. The default
scale library has about 65k primary synthetic assets, albums, favorites, shared
photos and known map locations, and overlays the curated CC0 photo pool onto its
private preview cache (leaving the benchmark fixture and its hash untouched).
Playable video clips and most originals are absent in scale mode; pass `--showcase`
for a fast 100-item CC0 library with realistic albums, Shared Albums, playable CC0
videos, playable Live Photos, synthetic EXIF metadata and a local mock sidecar in a
healthy connected state. For auth/sync failure paths or real sync changes, still
use the existing mocked boundary before offering a trial.

HOME and data/cache/config/state directories are private. The desktop's display,
GPU and session remain available. Only the current theme palette and language are
copied as appearance snapshots; library, settings, credentials and sessions are
never copied. The real sync executable is replaced with `/usr/bin/false`, startup
sync and iCloud writes are disabled, and inherited Chitra/benchmark/screenshot
overrides are removed. Do not enter real credentials. No install, desktop setting
change or replacement of the personal app occurs.

The command prints the source branch/commit and dirty state, profile location and
an executable `launch` path. Hand that exact launcher to the owner to reopen the
same build and profile. `preview.json` records the source/fixture, `generator.log`
records setup and `app.log` records each launch. Profiles remain available after
closing the window; delete an old `build/qa/try-*` directory when it is no longer
needed. Logs/profile contents stay local unless explicitly reviewed for sharing.
A failed build/setup/launch is reported; there is no automatic retry or PASS
scorecard for this manual activity.

Include in the handoff or PR:

- Launcher and source identity, plus what synthetic state/media it contains.
- A few concrete actions to try and the behavior to judge.
- Whether it was tried, is pending, or is not relevant; pending is informational.

### Deterministic PR and documentation screenshots (`bin/qa shot`)

Use `./bin/qa shot` to capture clean, reproducible screenshots against the curated
100-item CC0 media pack ([fixtures/cc0/manifest.json](../fixtures/cc0/manifest.json),
verified CC0 1.0 with stripped upstream EXIF and checked by
`scripts/publication_check.py`). One of its photos is also a burst: its other frames
are crops made when the library is built (`--demo` has one too), with
`jpegtran` from libjpeg-turbo's tools; without it, the libraries have no burst:

```bash
./bin/qa shot --view grid --theme both                  # dark + light grid shots for PR before/after
./bin/qa shot --view burst                                # the viewer on the photo that is a burst of ten
./bin/qa shot --view bursts                               # the same burst in Bursts
./bin/qa shot --view viewer --view info --view map      # multiple views in one run
./bin/qa shot --view grid --auth paused --theme dark    # simulate paused / attention / offline sync states
./bin/qa shot --view grid --lang ar --theme light       # RTL / Danish visual review
./bin/qa shot --view deletions --theme both             # the mass-delete guard's banner
./bin/qa shot --view deleted --theme both               # Recently Deleted, with a dozen photos moved there
./bin/qa shot --view icloud-menu --view sign-out        # the sidebar's iCloud menu, and the Sign Out dialog
./bin/qa shot --view delete-album                       # the question before an album is deleted
./bin/qa shot --view rename-album                       # the dialog that renames an album
./bin/qa shot --view app-menu                           # the Chitra menu
./bin/qa shot --view preferences                        # the Preferences sheet
./bin/qa shot --view search --view search-person --view search-typing --view search-running --view search-no-index  # results by description and by person, how typed words are read, a search under way, and no index yet
./bin/qa shot --view search-shelf --view search-dates --theme both  # the shelf under the search field, and its date picker
./bin/qa shot --view search-partial --theme both          # words in quotes: the exact photos, then Partial matches
./bin/qa shot --view preferences-downloading --view preferences-ready --view preferences-failed  # More accurate search: its model downloads, is there, or couldn't be had
./bin/qa shot --view search-best --view search-unclear --theme both       # checked matches: Best matches and More, and when none is clear
./bin/qa shot --view similar-menu --view similar        # Find Similar Photos in a photo's menu, and what it finds
./bin/qa shot --view index-setup --view index-more --view index-progress  # setting up search, looking at more photos, and how far it is
./bin/qa shot --view index-notice --view index-notice-total               # the notice when search gets ready by itself, before and after the total is known
./bin/qa shot --view people --view people-indexing --view person  # People (painted portraits), also during an index run, and the photos of one of them
./bin/qa shot --view proposal --theme both              # the sheet `chitra propose album` opens
./bin/qa shot --view album-picker --theme both          # the Add to Album sheet (`A`), for three selected photos
./bin/qa shot --view album-post --theme both            # its question before posting them to a Shared Album
./bin/qa shot --view album-delete --theme both          # what `Del` asks in an album, for three selected photos
./bin/qa shot --view album-removed                      # the notice with Undo once they are out of it
./bin/qa shot --view post-remove --theme both           # the question before posts leave a Shared Album
./bin/qa shot --docs                                    # regenerate docs/screenshot*.png and social-preview.png
```

Screenshots render offscreen by default into a private `build/qa/shots-<timestamp>/`
directory using a disposable showcase catalog and local mock sidecar (never touching
real user data or contacting Apple). Pass `--desktop` to capture on the live
Wayland/GPU display. `./bin/qa pr` and `./bin/qa release` also run a `showcase-shots`
step automatically, saving verified `showcase-grid-dark.png`, `showcase-grid-light.png`,
`showcase-info-dark.png`, and `showcase-map-dark.png` right into `build/qa/<run>/`
(and PR CI artifacts). Keep solid-color pixel assertions in `tests/ui_tests_*.cpp`
and the 300k benchmark fixture separate from the CC0 pack: neither replaces the other.

### Local runs match CI

CI and `bin/qa --container <profile>` run in the same environment:
`ci/setup-arch.sh` points pacman at the dated snapshot in `ci/arch-snapshot`
(archive.archlinux.org) and installs `ci/packages.txt`, moving every package to that
snapshot's version. Toolchain updates (Qt, Mesa, fonts, compilers) therefore arrive
as a PR that bumps `ci/arch-snapshot`, never as a surprise on an unrelated PR. Each
scorecard names the snapshot and a hash of the installed package list
(`packages.txt` in the evidence); host runs say "unpinned".

The image's fonts differ from a host's, so text-sized layout can sit on half pixels in CI
where it lands on whole ones on the host: a UI test that reads positions can fail only in
CI (#714). While the host's Qt is the snapshot's version, one test of a host build runs in
the image in seconds: `podman run --rm --userns=keep-id -v "$PWD:$PWD" -w "$PWD/build"
-e QT_QPA_PLATFORM=offscreen localhost/chitra-ci:<tag> ./chitra_ui_tests <Class> <function>`.

CI caches the downloaded packages (`/var/cache/pacman/pkg`) so a job rarely needs
archive.archlinux.org. The floating `archlinux:base` image moves, so which packages must
be downgraded to the snapshot moves too; the setup step logs how many packages the
cache lacked, and a push to `master` saves a new cache whenever it was missing any
([what is cached](qa-performance.md#ci-caches)).
A download that stalls is tried twice more before setup fails. Then the next step probes the
archive and logs the HTTP status and timings.

Locally the image is built with podman (docker works too) from `ci/Containerfile` and
tagged by the contents of `ci/`. The checkout is mounted at its own path, so
container builds live in `build/container/` with their own sidecar venv, ccache and
fontconfig cache, separate from host builds. Rootless podman's `--userns=keep-id`
copies the image layer to remap UIDs, which bumps `/usr/share/fonts/noto`'s `mtime`
past the checksum that `pacman`'s `fontconfig` hook recorded in `/var/cache/fontconfig`
at image-build time (CI runs `ci/setup-arch.sh` directly inside its live container, so
the two match there). Without a valid system cache, fontconfig falls back to writing
cache files into `$XDG_CACHE_HOME/fontconfig` on every Qt startup—breaking isolation
checks such as `chitra_demo_tests`—so `bin/qa --container` bind-mounts
`build/container/fontconfig` over `/var/cache/fontconfig` and runs `fc-cache -s`
before starting `scripts/qa.py`. ctest runs one suite per CPU, up to eight: the
Qt suites mostly wait for timers, animations and worker threads, so four at once fit a
4-vCPU CI runner.

A failed step prints the lines that name the failure and the end of its log, both
locally and in the CI job log, so a failure can be read without downloading evidence.

### Sharing one machine

Several checkouts often build and test at once on one machine. Each kept to its own `-j`, and
together they used up its memory until the kernel ended browsers and other apps. So all of
them share the slots of `scripts/machine_slot.py`, locked files in `/run/user/<uid>/chitra-slots`
that the kernel frees however a process ends:

- **Compilers:** as many as fit in free memory at 1.6 GB each (what the largest test files take)
  with 4 GB left over, at most half the CPUs, and always at least one. The slot is part of the
  compiler launcher that `bin/build` and `bin/qa` configure, so `cmake --build` in those
  directories waits too, whatever its `-j`. A cache hit that needs no preprocessing doesn't wait. If memory runs out anyway,
  the kernel ends a compiler first.
- **Test runs:** two `ctest` runs from `bin/test` or `bin/qa` at once.

`bin/qa` allows its build and test steps six times as long there, as that includes the
waiting. CI has its machines to itself and never waits. `fuser /run/user/$UID/chitra-slots/*`
shows who holds or waits for a slot.

Host builds share the user's own ccache. Nothing on a test's command line may name the
checkout, or ccache can't share its object with other worktrees: paths go in
`tests/source_dir.cpp`. The test files compile without optimization, which takes a fraction of
the time; the app's code that they test stays optimized.

### Unexpected skips & required metrics

In the pinned CI environment (`pr`, `release`, `sanitizer`), `scripts/qa.py` checks every
Qt JUnit XML report and fails on any unreadable report (crashed suite) or unexpected
`QSKIP` (anything outside the few profile-gated skips in `EXPECTED_SKIPS`), so a missing
library, session bus, or `/dev/shm` can never silently turn a test green. Similarly,
`bin/bench` passes `require_all=True` to `bench/benchlib.py` so any missing gated metric
or `startup_modules.qt` measurement fails the bench.

### Landing changes

A GitHub ruleset on `master` rejects direct pushes and force-pushes, so every change
lands through a PR (squash or rebase). It also requires all four QA jobs to pass on
the PR's head. `bin/land <pr>` waits for the jobs, says what is missing, and merges
(squash by default). If the PR touches `share/migrations/`, `bin/land` also checks
that the base branch has not changed `share/migrations/` since the PR diverged (in
addition to `share/migrations/LATEST` forcing a git conflict on concurrent schema PRs).
A PR that is part of a stack (its base is, or was, another PR's
branch) is one GitHub merges only in the background: `bin/land` asks for that and waits
for the answer. GitHub then moves the PR above it onto `master` with new commits, so
that one's jobs run again before it can land.

The head may be behind `master`. Requiring an update would mean another full CI run for
every open PR after each merge. The cost is that two PRs that pass alone can break
together; `pr` and `sanitizer` run again on every `master` push to catch that, while
`release`, `sync-scale`, the Arch package build (`packaging/build_arch_package.sh`, the release's own) and
cumulative bench drift run nightly (`nightly.yml`). If
`master` goes red, fix or revert it before landing anything else. Update the branch when an actual
merge conflict or a concrete integration risk requires it, such as intervening changes
to the same sync-write contract or migration sequence. Branch age, being behind
`master`, or overlapping filenames alone do not justify another integration cycle.
[Finish and converge](../AGENTS.md#finish-and-converge) says when to land a green PR.

**Skipped gates.** On a PR, a lightweight `plan` job checks `scripts/qa_scope.py`
and existing `qa-green` caches before booting any Arch container, so skipped gates finish
in seconds:

| The PR changes only | Skipped |
|---|---|
| Docs: `docs/`, `.agents/`, issue/PR templates, `.github/copilot-instructions.md`, `*.md` in the root except `THIRD_PARTY_NOTICES.md` | All four gates |
| Test-only Python (`sync/tests/`, `bench/tests/`, `tests/test_qa*.py`, `tests/test_land.py`, `tests/test_install.py`), dev scripts (`bin/build`, `bin/land`, `bin/test`), or `packaging/` | `sanitizer` and both bench gates |
| `sync/src/`, or `tests/*.cpp` and other `tests/*.py` | Both bench gates: the bench runs the app without the sidecar or any test |
| Anything else, or a PR into a branch other than `master` | Nothing |

`pr` and `sanitizer` each build once (`bin/qa <profile> --build-only`; a PR saves its
own `ccache` when a cold build has ≥5 misses, so follow-up pushes stay warm) and
upload the runnable test binaries to parallel shards (2 for `pr`, 3 for `sanitizer`)
running `bin/qa <profile> --skip-build --shard K/N` (`ctest -I K,,N`; shard 1 also runs
non-ctest checks). The [paced run](#paced-run) and the [flake hunt](#flake-hunt) are jobs of
their own on the same binaries, so they take no time from the suites. The required checks
(`QA (pr, Arch Linux)`, etc.) pass only if every job behind them did.
A push to `master` runs the same jobs, without the hunt. When it ran everything in one job
instead, a slow runner hit the step's time limit there with every test passing (#969).
When a pre-baked `ghcr.io/<owner>/<repo>/ci:snap-<digest>` image built by
`.github/workflows/ci-image.yml` exists and is publicly pullable for `ci/` (if newly
created as private, set the package visibility to Public once in GitHub Packages
settings), CI uses it directly and skips `ci/setup-arch.sh`; otherwise it falls back to
`archlinux:base` + `ci/setup-arch.sh`.
For bench profiles, raw `bench.json` measurements are cached separately from
`Perf-Accepted` / `perf-approved` context so editing the PR body or labels re-evaluates
the cached measurements (`bin/bench --recompare`) in seconds instead of re-running the
300k workload.

A job also skips when the same inputs already passed in an earlier run of the same PR, so
pushing a docs fix to a green PR doesn't test its code again. For the bench, the base and
the PR's `Perf-Accepted` lines and `perf-approved` label count as inputs too. The job
summary says what was skipped and links the run it relies on. Re-running a job that
already passed therefore does nothing; run the profile locally to repeat it.

Every push to `master` runs `pr` and `sanitizer` whatever it changes (bench drift runs nightly), and
the Security workflow runs on every PR. Files are listed as harmless, never as relevant,
so a new kind of file runs everything. Before adding one to `is_doc`, delete it from a
clone and run `./bin/test` there. If a test starts reading a listed file, remove it from
the list in the same change.

Renaming a QA job means updating the GitHub branch ruleset; `bin/land` queries the
repository's required checks directly (`gh pr checks --required`).

For sidecar (`sync/`) changes that affect crawl, `changes/zone`, the download queue or
catalog writes, also run `bin/sync-scale` (F0.8b). It drives the real `chitra-sync` code
against a deterministic fake CloudKit zone with 300k assets in temp directories, and
reports crawl time, peak RSS, write-lock hold times seen by a separate "UI" process,
SIGKILL/resume correctness, large-delta and mass-delete costs, and thumbnail backfill
ordering, latency and cancellation. It is opt-in and takes a few minutes. Its
small-scale counterpart, `sync/tests/test_sync_scale.py`, runs in every `bin/qa pr`.
Record the load average it prints next to any numbers you quote.

The `bench*` profiles compare this commit with its base on the same machine (see
[benchmarking.md](benchmarking.md)); nothing is compared with numbers recorded on another machine. The base
is the merge-base with `origin/master` (CI: master's tip, `CHITRA_BENCH_BASE` overrides
it). If two PRs landed with the same migration number, no catalog opens in a build of it, so the
base is the newest commit before that, and the PR that repairs it can be measured; `bin/qa --container` reads the PR body and labels with `gh` on the host,
so a `Perf-Accepted` line counts locally as it does on CI. Each threshold is the larger of
a policy floor and 4× the noise in `bench/noise.json`. To recalibrate after a toolchain
or scenario change, push a branch carrying a temporary A/A workflow (one commit
compared with itself 10× per part) and run `bench/calibrate.py` on its artifacts; show
the owner the table before committing new noise. Run the bench on a quiet machine,
not alongside other builds or the sanitizer profile; `bench.json` records the load average.
Timing sensitivity and the CI cache design are in [qa-performance.md](qa-performance.md).
Its 300k fixture (`build/chitra_bench_fixture`) is a performance workload: an iCloud
source with realistic mix (video, Live Photos, shared zone, clustered dates) and
pooled JPEG thumbnails. The release profile's 25k scale fixture in
`tests/ui_tests_grid.cpp` is a correctness oracle instead: a synthetic iCloud source whose
known months carry known colours, so scrubber jumps can be checked by pixel. Keep the two
separate; neither can stand in for the other.

The runner configures/builds each profile into its own `build/qa-<profile>/`
directory (leaving developer `build/` untouched), lints QML, runs CTest suites,
stages an install, checks the staged executable's CLI and rendered fixture PNG
(rejecting QML stderr errors and blank renders; the fixture is a one-photo catalog
seeded in a private data directory), and verifies the locked
`sync/.venv` sidecar entrypoint. Install dependencies as documented in [install.md](install.md#build-from-source)
first (`cd sync && uv sync --frozen`). Offline profiles use private temporary
HOME/XDG directories and software rendering; `desktop` preserves the live
Wayland/GPU display while still isolating HOME/XDG data/cache/config; `live-probe`
is strictly opt-in and only runs `chitra probe --recheck --json` with redacted output.
`live-probe --recently-deleted` then runs `sync/src/chitra_sync/deleted_probe.py`, which reads
how iCloud lists Recently Deleted in each zone (#24) and writes nothing
(`recently-deleted-probe.json`). Put a few photos in Recently Deleted first.
`live-probe --uploads` then runs `sync/src/chitra_sync/upload_probe.py`, the only check that
writes to iCloud, so only the owner starts it: it uploads synthetic files and a test album and
cleans them up afterwards. What it couldn't clean up is listed under `manual` in the redacted
`upload-probe.json`; a failed step's traceback goes to `upload-probe.log`. It refuses to run in
CI or offline. Each script's docstring says what it checks.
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
and disables leak detection for framework process-lifetime allocations. Its builds
run 1.5–2× slower, so each test suite gets a 360 s hang guard instead of the usual
180 s (`suite_timeout` in `scripts/qa.py`; release gets 600 s). The guard catches
hangs, not slowness: if a suite's normal time on CI nears it, trim or split the
suite rather than raising it again (#247). Suites queue when there
are more of them than CPUs, so the whole `tests` step gets four times the guard (`step_timeout`).
If a job nears that, give it another shard: a longer limit only hides how close it is.
After the `tests` step, `results.json` lists the five slowest suites. A suite that took
more than 60% of its guard is also named in a warning on the console and in
`scorecard.md`: split its class into more parts or slim it. The warning never fails the run.
The two C++ suites run as one CTest entry per domain class, long classes as several
([Qt test suites](#qt-test-suites)).
The sanitizer profile does not substitute for a leak investigation or a thread sanitizer. Run it separately from performance
measurements. Debug builds (including `sanitizer`) also enable
the >16 ms GUI-thread watchdog (F0.2), which logs a symbolized backtrace on
blocking GUI dispatches and causes `bin/bench` (with `--require-watchdog` or
any Debug build) to fail if stalls occur during scripted runs; Release builds
compile the watchdog out completely.

When an exception escapes a Qt test function, QTest reports only `Caught unhandled
exception` and rethrows it from its own frame, losing the stack that threw. For a
failed allocation (`std::bad_alloc`) the Qt suites print that stack first, in every
build type (`tests/throw_trace.cpp`, #345): look for `chitra: St9bad_alloc thrown on
thread N at:` in the test log, and pipe the frames through `c++filt` to read them.

Automation architecture: use Qt Test against real QML and synthetic SQLite/local
images, alongside Python sidecar tests. Keep external services behind controlled
boundaries. `QAbstractItemModelTester` checks the row model during UI operations.
If future exploration needs remote control, evaluate Qt automation tools such as
Spix or Squish before maintaining a custom socket protocol.

### Paced run

A window test runs faster than any person, and on most machines faster than the app: it clicks
while a lookup is still out, or before a timer has fired. A test that passes only because of that
is green until a runner is slow at the wrong moment, often after the PR has landed (#969). The
paced run makes it fail at once, on every machine. It runs the window tests with
`CHITRA_TEST_PACE_MS=300`: before each click and key press the app gets 300 ms, enough for what it
does by itself to be done. CI runs all of them this way on every PR and push to `master`
(`QA (pr paced)`). For what your branch changes, or one function:

```sh
python3 scripts/qa_hunt.py --paced --build build --changed-against origin/master
python3 scripts/qa_hunt.py --paced --build build SearchUiTests::slashStartsAnotherSearch
```

A failure here is a wrong test or a bug in the app, not bad luck. Mostly the test expects a state
the app only passes through: wait for the state it ends in, or hold the app in the one you mean (a
worker that doesn't answer yet, a longer interval). If the subject is input that comes quickly (a
double-click, a second key while the first is at work), put `const AtSpeed why;`
(`tests/ui_test_support.h`) around that input only.

It covers clicks and keys sent to the window. A core test that counts what another thread did, or
one that checks too soon after its last input, is the flake hunt's to find.

### Flake hunt

A new test runs once on its PR, so a race in it tends to show up later
on `master`. On a PR, the `QA (sanitizer flake hunt)` job therefore runs each Qt test function the
PR adds or changes again ([scripts/qa_hunt.py](../scripts/qa_hunt.py)): 10
times, pinned to one core beside a busy loop, stopping at the first failure. ASan/UBSan on
a starved core reproduced flakes that a quiet or merely loaded machine didn't (#747).
`GestureUiTests` runs in real time and is left out. No run starts after 600 s. The functions take
turns, so each has had some runs by then: one with fewer than 10 is listed as SHORT, one with none
as NOT_RUN, and neither fails the job.

To reproduce a flake, build with the sanitizer's flags and name the function:

```sh
cmake -S . -B build/asan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_COMPILER_LAUNCHER="$PWD/scripts/machine_slot.py" \
  -DCMAKE_CXX_FLAGS_DEBUG=-g1 \
  -DCMAKE_CXX_FLAGS="-O1 -fsanitize=address,undefined -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS=-fsanitize=address,undefined
cmake --build build/asan --target chitra_tests -j6
python3 scripts/qa_hunt.py --build build/asan --runs 50 SearchShelfTests::aRecountWaitsForTheNewNamesOfPlaces
```

How often a race shows depends on the machine and what else runs on it, so a pass doesn't
prove there is none: raise `--runs` and `--budget`. `--changed-against origin/master`
picks the functions your branch changes.

## Qt test suites

`chitra_tests` (core) and `chitra_ui_tests` (window input against `Main.qml`) are one executable
each, holding one test class per domain. A new test goes in the class for what it exercises:

| File | Class | Domain |
|---|---|---|
| `tests/chitra_tests_browsing.cpp` | `BrowsingTests` | selection, go to date, history, info panel, EXIF |
| `tests/chitra_tests_info.cpp` | `InfoTests` | what Info says of a photo or a selection: people, text, albums, town |
| `tests/chitra_tests_bursts.cpp` | `BurstTests` | bursts: which frames each view shows, the frames under a tile, the counts on tiles |
| `tests/chitra_tests_catalog.cpp` | `CatalogTests` | catalog queries, row model, loader, albums, library filter |
| `tests/chitra_tests_cli.cpp` | `CliTests` | command line, MCP, regions |
| `tests/chitra_tests_export.cpp` | `ExportTests` | export, drag out, Open with, portals |
| `tests/chitra_tests_media.cpp` | `MediaTests` | images, caches, video, slideshow, map |
| `tests/chitra_tests_nearby.cpp` | `NearbyTests` | the groups below a search's own photos: those around a town and partial matches of words (the queries, the grid's sections), the towns only near photos |
| `tests/chitra_tests_search.cpp` | `SearchTests` | search, people, the image index |
| `tests/chitra_tests_searchshelf.cpp` | `SearchShelfTests` | the shelf under the search field, the order of chips, places and stretches of dates |
| `tests/chitra_tests_settings.cpp` | `SettingsTests` | config, theme, translations, app startup |
| `tests/chitra_tests_sync.cpp` | `SyncTests` | sidecar protocol, sign-in and out, uploads, downloads, demo |
| `tests/ui_tests_app.cpp` | `AppUiTests` | menus, Preferences, dialogs, Go to Date |
| `tests/ui_tests_bursts.cpp` | `BurstUiTests` | burst stacks: flipping through a tile, the viewer's strip, deleting |
| `tests/ui_tests_gestures.cpp` | `GestureUiTests` | real-time wheel and touchpad input |
| `tests/ui_tests_grid.cpp` | `GridUiTests` | grid, scrubber, zoom, thumbnails, keyboard |
| `tests/ui_tests_library.cpp` | `LibraryUiTests` | sidebar, albums, uploads, actions on photos |
| `tests/ui_tests_map.cpp` | `MapUiTests` | Places |
| `tests/ui_tests_search.cpp` | `SearchUiTests` | search, people |
| `tests/ui_tests_searchshelf.cpp` | `SearchShelfUiTests` | the shelf under the search field and the date picker |
| `tests/ui_tests_searchsetup.cpp` | `SearchSetupUiTests` | getting search ready |
| `tests/ui_tests_sync.cpp` | `SyncUiTests` | sign-in and out, sync status, held deletions |
| `tests/ui_tests_timeline.cpp` | `TimelineUiTests` | the timeline rail |
| `tests/ui_tests_viewer.cpp` | `ViewerUiTests` | viewer, video, Info drawer, slideshow |
| `tests/ui_tests_info.cpp` | `InfoUiTests` | Info drawer: people and the outline of their face, text, albums, map, summary |

Add the test as a private slot of that class, with its `name_data()` beside it. Helpers,
harnesses and fake services that classes share are in `tests/chitra_test_support.h` and
`tests/ui_test_support.h`, as is the base class that gives every class the same setup.
Both headers are compiled into every class, so keep includes of the app's headers there few:
include a type in the `.cpp` that uses it, and define a shared helper that needs it in the
matching `*_test_support.cpp`.

Each run of a suite (these two and `chitra_single_instance_tests`) points `TMPDIR` at a
`chitra-run-*` folder of its own, so `QTemporaryDir` and child processes write inside it. A run
removes it when it ends. A killed or crashed run leaves it behind, and the next run of any of
these suites removes it: to look at what a dead run left, copy it first.

```bash
export QT_QPA_PLATFORM=offscreen
build/chitra_ui_tests goToDateBox                 # a function, in whichever class has it
build/chitra_ui_tests goToDateBox:escape          # one data row
build/chitra_ui_tests AppUiTests                  # a class; Qt Test arguments follow it
build/chitra_ui_tests -functions                  # every function
ctest --test-dir build -R chitra_ui_tests_app     # a class as CTest runs it (all its parts)
```

CTest has one entry per class (`chitra_tests_<domain>`, `chitra_ui_tests_<domain>`), so they run
side by side and each gets the whole hang guard; their JUnit reports
(`build/test-reports/chitra_tests__<domain>.xml`) are what the unexpected-skip check reads; in the
pinned environment it fails when a domain file's report is missing.

A class that takes more than about half the hang guard on a slow CI runner (90 s in `pr`, 180 s
under `sanitizer`) is declared with `CHITRA_TEST_CLASS_IN_PARTS(Name, n)` instead, and so is
`SingleInstanceTests`. It gets `n` entries (`chitra_ui_tests_grid_1`, `_2`, …) with a report each
(`chitra_ui_tests__grid_1.xml`), and entry `k` runs every `n`-th function starting at the `k`-th
(`build/chitra_ui_tests GridUiTests --part 1/2`). A new function needs no list: it is in one part
by its place in the class. So functions of a class must not depend on each other, and, as the parts
run side by side, must not write a file that another one writes. When one run of a
binary covers several classes, each writes its own report (`-o r.xml,junitxml` becomes
`r__<Class>.xml`). A new domain is a new `tests/<prefix>_<domain>.cpp` with a
`CHITRA_TEST_CLASS(Name)` line: CMake finds it. Because classes run side by side, a test must not
write a file that another test also writes: the 2x run (`chitra_ui_tests_hidpi`, its function list
in `CMakeLists.txt`) names its screenshots `…@2x.png`. Tests that replay wheel or touchpad input in
real time and assert on the speed the app measured need a quiet CPU: put them in `GestureUiTests`,
which runs alone.

A test or fake that asks whether another process still runs reads `/proc/<pid>/stat` of a process
that may be exiting at that moment: the file can vanish between two reads, a read can fail with
`ESRCH`, and the state can be `Z` or `X`. All of those mean gone. Use `SearchWorker::lives()`, or
in Python treat any `OSError` and the states `Z` and `X` as gone (#705).

## Shipping a Release

Pull requests and pushes to main/master run the standard QA, sanitizer and bench profiles on Arch Linux ([.github/workflows/test.yml](../.github/workflows/test.yml)). CI saves logs, JUnit results and screenshots even on failure. Tagged releases run the automated release profile before packaging; complete the additional [release checks](../.agents/skills/chitra-qa/checklists/release.md) before tagging.

To publish a release tarball, stamped Arch `PKGBUILD`, and `SHA256SUMS.txt` via [.github/workflows/release.yml](../.github/workflows/release.yml):

```bash
git tag v0.1.0
git push origin v0.1.0
```

0.x tags are published as GitHub pre-releases, so they never show up as "Latest".

Between releases, every push to master whose `pr` job passes keeps that tested Release
build for 14 days as the `chitra-build-<commit>` artifact: `chitra-build.tar.gz`, the
`cmake --install` tree under `chitra/`. PRs never upload one. Fetch it with
`gh run download -R krthk/chitra -n chitra-build-<commit>`; it needs the `chitra-sync`
sidecar from the same commit (`cd sync && uv sync --frozen --no-editable`) beside it.

Rehearse it first. A manual run does the same build, checks and packaging on any branch,
and never creates a tag or release; the files it would publish are in the run's
`release-<commit>` artifact:

```bash
gh workflow run release.yml --ref <branch>
```
