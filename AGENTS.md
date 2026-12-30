# Working on Chitra

Chitra is iCloud Photos for Linux: a native C++17 / Qt 6 Quick desktop app for
Omarchy / Hyprland / Wayland, with an out-of-process Python sidecar
(`chitra-sync`) that does all iCloud auth and sync. It competes on **speed, focus
and trust**, not feature count.

This file is the entry point for every coding agent (Claude, Codex, Antigravity,
Gemini, …). `CLAUDE.md` and `GEMINI.md` are symlinks to it.

**This repository is public.** Everything you push or post (commits, branches, PRs,
issues, CI logs) can be read by anyone and can't be reliably taken back. "The owner"
in these docs is the maintainer, `krthk` on GitHub. If you work for someone else, their changes
still need the owner's agreement on an issue first ([CONTRIBUTING.md](CONTRIBUTING.md)).

## Read before you start

| When | Read |
|---|---|
| Any code change | [docs/architecture.md](docs/architecture.md) and the matching subsystem file under `docs/arch/` |
| Feature work, or picking what to do next | [docs/product.md](docs/product.md): how to pick work, library model, performance constitution, feature gate, parked items, non-goals, owner decisions. Read the section you need, not the whole file |
| Planning *any* app change (feature, fix, refactor, release) | [chitra-qa skill](.agents/skills/chitra-qa/SKILL.md) and its [change-risk table](.agents/skills/chitra-qa/checklists/change-risk.md). Read it **while planning**, not just before handoff |
| QA commands and profiles | [docs/qa.md](docs/qa.md) |
| The backlog | GitHub issues: `gh issue list --label P0` (then `P1`, …; most urgent first, [meanings](docs/issues.md#priority-p0p4-and-future)). Titles keep feature IDs like `F1.1`. Skip `needs-decision` issues |
| Creating or triaging issues, or discovering extra work | [docs/issues.md](docs/issues.md): scope/split rubric, labels, evidence and acceptance criteria; [work-item template](.github/ISSUE_TEMPLATE/work-item.md) |

Agents that don't auto-discover `.agents/skills` must open the skill file directly.

## Product guardrails (decided by the owner; don't relitigate)

- **iCloud is the home of every photo.** Local disk is a cache. No Chitra-only user
  data (albums, tags, ratings, captions, edits) for iCloud photos: if iCloud can't
  store it, Chitra doesn't offer it. Derived caches/indexes are fine.
- **Local data survives broken sync.** Only an explicit iCloud deletion or expiry
  removes local data. Expired sessions, API breakage, outages, sign-out or bugs
  never wipe the cache; Chitra keeps working read-only offline.
- **Scope is an iCloud Photos client.** Local folder support is parked. Never build
  anything parked, dropped or listed as a non-goal in `docs/product.md` (non-goals:
  editor, default image viewer, resident daemon/polling, Electron/WebView, social
  features…). Push back if asked, and ask the owner.
- Issues labelled `needs-decision` wait for the owner. Don't guess.
- Writes to iCloud (favorite, hide, delete, albums, upload) are approved but must
  be tested against a mocked CloudKit and guarded (F2.14 mass-delete guard).
- Target scale is **300k+ assets**, exercised with synthetic fixtures.

## Keep it simple

- **Don't over-engineer.** Build the simplest thing that solves the problem at hand.
  Extra abstractions, options, fallbacks and handling for hypothetical cases add
  complexity that causes more bugs than it prevents.
- **Chitra is alpha software.** Don't spend effort on backward compatibility for
  settings, the sidecar protocol or the CLI (no shims or legacy code paths); fix
  forward instead. This doesn't relax the guardrails above.
- **Other people's data is the exception.** Catalogs and caches exist on machines we
  can't see or repair. Every schema change migrates them, and no upgrade may lose
  photos, sign-ins or pending work.

## Leave it better than you found it (kaizen)

Every change should leave Chitra a little better than it was, not only bigger.
Small improvements made all the time keep the code, tests and docs trustworthy,
and cost far less than an occasional big cleanup.

**Fix what you trip over during implementation.** If you find something wrong
and you are highly confident about it, fix it, even when it is outside the scope
of your task. Once the PR is published, follow [Finish and converge](#finish-and-converge):
unrelated cleanup should no longer expand a nearly finished PR. Examples:

- stale or inaccurate docs, comments, README entries and instructions (this file
  and the skills included);
- dead code, unused settings, scripts or assets, leftover debug code, duplicated
  logic, abstractions nothing needs;
- inefficiencies: repeated work, needless I/O or allocations on hot paths, work
  that could leave the GUI thread;
- code or files in the wrong place, misleading names, tests that no longer assert
  anything meaningful.

*Highly confident* means you checked, not guessed: the code and history show it is
stale or unused (search C++, QML, the sidecar, tests and scripts before deleting
anything; `git log -S` shows why it exists), and the fix changes no behaviour the
owner might rely on. If it needs a judgment call (UX, product scope, a performance
trade-off, anything the guardrails cover) or you aren't sure, leave it and open an
issue (`gh issue create`) or list it in your handoff.

**Keep cleanups reviewable.**

- Small fixes ride along on your branch as their own commits (`docs(...)`,
  `refactor(...)`, `chore(...)`), never mixed into the main change, and get a line
  in the PR description.
- Larger ones (many files, behaviour changes, risky areas such as sync writes,
  migrations or deletion paths) get their own issue and branch.
- A cleanup is a change: verify it at the tier it touches. Removing code still
  needs the tests to pass.
- This is not a licence for reformatting, style churn or rewrites, and it never
  touches another agent's uncommitted work.

**Fix the gap, not just the bug.** Every bug is evidence that our tests missed
something. When you fix one:

1. Add a regression test at the lowest layer that reproduces it, and show it fails
   without the fix.
2. Ask why it escaped and close that gap, so the *class* of bug can't come back: a
   fixture that lacks the case (an album spanning few years, a video without a
   duration), a risk missing from the change-risk table, a QA profile or lint that
   doesn't cover the area, a test that checked labels instead of asset identity
   or pixels.
3. Look for the same mistake in sibling code and fix it there too.

Features work the same way: they ship with tests that pin down the
user-observable behaviour, so a later change can't silently break them. When a
test is flaky, slow without adding confidence, or misled you, fix or replace it
instead of working around it.

**Improve the process too.** If this file, a skill, `docs/` or a `bin/` tool was
wrong, missed a step or cost you time, fix it in the same change.

## Performance is the first requirement

The owner's top priority: the app must always feel instant, use little memory and
CPU, and never lag while navigating. If a feature needs a performance trade-off,
**stop and discuss it** instead of shipping a regression. Budgets are in `docs/product.md`.
CI gates every PR against its base on the same runner (`./bin/qa bench`,
[docs/benchmarking.md](docs/benchmarking.md)). A small regression needs `Perf-Accepted: <metric> +N%, <reason>` in the
PR body; one past the fail threshold also needs the owner's `perf-approved` label. **Never
add that label yourself**, never write a Perf-Accepted line the owner hasn't agreed to
for a large regression, and never raise a threshold or edit `bench/noise.json` to make a
PR pass. Invariants:

- **Nothing blocking on the GUI thread**: no file/network I/O, image decoding or
  SQLite writes. Use the bounded thread pools; debug builds run a GUI-thread watchdog.
- **Network and auth live only in the sidecar.** The UI process never talks to Apple.
- **No polling, zero idle CPU.** Sync starts on window focus, `R`, explicit actions, and a command's read of an old catalog (Q60). A
  process may outlive the window only while it has work left, then it exits.
- **Lazy-load optional subsystems** (video, map, future ML) via `Loader`/on first
  use: zero startup modules, zero RSS when unused. `bin/bench --startup-modules`
  must not grow.
- **RAM holds only `GridAsset`.** New metadata goes into new SQLite tables/columns read
  on demand, not the in-memory struct, unless grid layout or filtering needs it.
- SQLite runs in WAL mode. The sidecar does bulk sync writes; UI-side writes stay off
  the GUI thread with short transactions so neither process stalls the other.
- Use the GPU where available; never assume it (offscreen/software must still work).
- **New dependencies and binary growth need a written justification** (size,
  startup, idle cost, why no in-tree option works). Tell the owner the size impact
  *before* implementing anything that adds > 1 MB. They will often accept growth
  that adds real value, e.g. the 9.4 MiB offline basemap.
- Offline first: features degrade gracefully without network. Avoid services that
  need API keys or accounts (that's why the map ships an offline basemap).

## Repository map

| Path | What |
|---|---|
| `src/*.cpp, *.h` | C++ core (`chitra_core` static lib, globbed by CMake; new files need no CMake edit). `backend.*` is the QML-facing facade; `catalogdb`/`catalogloader`/`catalogsnapshot` read SQLite; `photorowmodel` is the virtualized grid model; `thumbimageprovider`/`cachemanager`/`thumbnailcap` handle images and cache; `syncbridge` talks to the sidecar; `basemap`/`mapcontroller`/`maptileprovider` drive Places |
| `src/*.qml` | UI: `Main.qml` and its components (`Sidebar.qml`, `TimelineRail.qml`, `CompressedViews.qml`, `MapView.qml`, `VideoPlayerView.qml`, `InfoPanel.qml`, …), all listed in `src/resources.qrc` |
| `src/i18n/*.json` | Translations (embedded via CMake; keys are the English `qsTr`/`tr` source; plurals via CLDR `%Ln` objects; validated by `scripts/i18n.py` and `chitra_tests`) |
| `share/migrations/NNN_name.sql` | The **only** schema definition, shared by C++ and the sidecar |
| `share/basemap/world.cbm` | Offline map, built by `tools/basemap/build_basemap.py` |
| `share/regions/world.crg` | Country and state outlines, built by `tools/regions/build_regions.py` |
| `share/places/world.cpl` | Other city names (Bombay, NYC) and outlines of parks, islands, lakes and coasts, built by `tools/places/build_places.py` |
| `share/omarchy/icons/`, `tools/icon/build_icon.py` | App icon: Omarchy's themed templates (papercraft is the drawing; the arcade pixel map lives in the script), which the script turns into `share/chitra.svg`, the icon other desktops show. Edit the template or map, then run the script |
| `tools/demo/build_demo.py` | Builds `build/demo/`, the sample library `chitra --demo` opens (51 CC0 items with synthetic EXIF and a ready catalog), installed to `share/chitra/demo` |
| `share/index/chitra_index.py` | The image index worker (search by description, likeness, the text in photos and the people in them): a standalone `uv run --script` program that the app starts for what needs a model (`src/indexreader.*` reads the index itself), and through `chitra index` to get search ready. Contract in [docs/arch/image-index.md](docs/arch/image-index.md#image-index-435-445); tests in `tests/test_index*.py` |
| `src/recorder.*`, `src/recordprobe.*`, `scripts/recording_report.py` | The opt-in [usage recording](docs/arch/recording.md#usage-recording-q64) (Q64): a crash-safe ring of events written to `~/.local/state/chitra/recording`, and the report an agent reads. New features keep their slow and failing cases visible in it |
| `sync/` | `chitra-sync` sidecar (uv project): `starter.py` (`start` and `sync`: start the library's server when none listens), `hub.py` (the library's server and its clients, which connect to its socket), `server.py` (protocol, sign-in, sync runs), `reading.py` (what a sync reads from iCloud: crawl, changes, albums, passes), `writing.py` (iCloud write orchestration: favorites, deletions, albums, Shared Album posts), `records.py` (stateless CloudKit record parsing), `downloader.py` (download queue and workers), `db.py`, `schema.py`, `probe.py`; tests in `sync/tests` with a fake CloudKit |
| `tests/` | `chitra_tests_<domain>.cpp` (backend/model) and `ui_tests_<domain>.cpp` (real window input against `Main.qml`), one test class each, with shared helpers in `*_test_support.h` ([which is which](docs/qa.md#qt-test-suites)); `migration_tests.cpp`, `test_qa.py` |
| `fixtures/cc0/` | Curated 100-item CC0 1.0 media pack (92 photos, 4 Live Photos, 4 videos + `manifest.json`) used by `./bin/qa shot`, `./bin/qa try`, `./bin/qa pr`/`release` showcase PNGs, docs, and the build's demo sample library |
| `fixtures/portraits/` | Twelve painted portraits of people long dead, with a manifest of sources, for the real-model test of `search --person`. Never add pictures of living people |
| `bench/` | 300k synthetic fixture generator, callgrind hot paths, bench lib (base-vs-head gate), `noise.json` (A/A noise), `calibrate.py` |
| `bin/` | `build`, `test`, `qa`, `bench`, `sync-scale` entry points |
| `scripts/` | QA runner implementation (`qa.py`, smoke, lint, migrations, live probe) |
| `packaging/`, `.github/workflows/` | PKGBUILD template, CI (`pr`, `sanitizer`, `bench-runtime`, `bench-static` profiles; perf drift on master), nightly `release` + `sync-scale`, tag-driven release |

## Build and test

```bash
cd sync && uv sync --frozen && cd ..   # once per checkout or worktree, before the first build
./bin/build [TARGET...]                # Release build into build/ (configures it too)
./bin/test                             # full ctest suite (C++, QML UI, sidecar, migrations, runner)
./bin/qa --container pr                # optional: CI's `pr` job in its pinned container, to debug a CI failure
```

CMake picks the sidecar's Python when it configures `build/`. If `sync/.venv` didn't
exist then, the sidecar tests fail with `No module named 'pyicloud'`: run `uv sync`,
then `cmake -S . -B build` again. The QA runner never installs dependencies.

## Testing pyramid: what to run when

Test continuously but cheaply while you work, and save the broad, slow profiles
for the points where work lands. Small checks catch a wrong turn within minutes,
when it is cheap to undo. Re-running heavy profiles after every edit burns time
and context window without adding confidence. Times below are typical on the
owner's machine with a warm build; a profile's first run builds from scratch.

| Tier | When | Run | Typical time |
|---|---|---|---|
| **1. Compile & lint** | After every meaningful edit | Build only what you touched: `./bin/build chitra_core` (or `chitra_tests`, `chitra_ui_tests`). For QML: `python scripts/qa_lint.py /usr/lib/qt6/bin/qmllint src/<File>.qml` (the gate's check; bare `qmllint` exits 0 on warnings the gate fails). For Python: `python -m py_compile` on the file | seconds |
| **2. Focused tests** | After each logical step, and before every WIP commit on your branch | Only the tests for the area you changed, including the new regression test. Qt: `QT_QPA_PLATFORM=offscreen build/chitra_tests <testFunction>`, or a whole domain with `build/chitra_tests <ClassName>` (list functions with `-functions`, classes with `-help`; same for `build/chitra_ui_tests`). Sidecar: `cd sync && PYTHONPATH=src .venv/bin/python -m unittest discover -s tests -p 'test_server.py' -k <name>`. Migrations: `build/chitra_migration_tests` | < 15 s |
| **3. Full suite** | When a feature or fix is functionally complete, after a rebase/merge from `master`, and before asking for review | `./bin/test > build/test.log 2>&1; tail -15 build/test.log` | ~1.5 min |
| **4. Gate** | Every push to a PR | CI runs `pr`, `sanitizer`, `bench-runtime` and `bench-static`; all four must pass before a merge. A job whose inputs the PR doesn't change passes without running its gate ([which](docs/qa.md#landing-changes)). Push once tier 3 and the extras below pass, then babysit CI (`gh pr checks --watch`) and PR comments, fixing failures and addressing feedback before landing. Avoid redundant runs: CI resources are finite, and local gates compete with other agents on the owner's machine | ~12–18 min, on CI |
| **Nightly** | Automatic, when `master` changed | CI runs `release` and `bin/sync-scale` (`.github/workflows/nightly.yml`). A failure is a bug on `master`: open an issue or fix it | on CI |
| **5. Release / on request** | Before tagging a release, or when the owner asks | `./bin/qa release` + the [release checklist](.agents/skills/chitra-qa/checklists/release.md); `./bin/qa desktop` (opens real windows on the owner's Wayland session); `./bin/qa live-probe` (real cached iCloud session) | minutes, plus manual checks |

**Extras before pushing, chosen by what changed** (nightly also runs the first two, but
only after the change has landed):

| Change | Also run | Time |
|---|---|---|
| QML layout, visuals, strings, theme | `./bin/qa release` (theme/language/RTL matrix, 25k fixture). Review ≤ 3 relevant PNGs | ~2–2.5 min |
| Sidecar crawl, `changes/zone`, download queue, catalog writes | `bin/sync-scale` | a few minutes |
| Schema migration | Tier 4 covers it (`chitra_migration_tests`, `test_schema.py`, installed-migrations); also open an old synthetic catalog | — |
| Docs only | No tests; review content and links | — |
| Any change with new or edited files | `python scripts/publication_check.py files` (CI's *Publication & dependencies* job; `./bin/test` doesn't run it). It rejects home-directory-shaped paths even in synthetic fixtures | < 1 s |

Rules that keep this cheap and honest:

- **Local results must match CI.** `bin/qa --container <profile>` runs in
  the image built from `ci/` (a dated Arch snapshot, the same one CI installs). A host
  run is labelled "unpinned" in its scorecard and may not reproduce in CI.
- **CI is the only merge gate.** Several agents share the owner's machine, so the broad
  and timing-sensitive checks run on CI, on runners that do nothing else. Use
  `bin/qa --container <profile>` to reproduce a CI-only failure; a local
  bench verdict is advisory when other work shares the machine.
- **CI workflows stay safe for a public repository.** No self-hosted runners, and no
  `pull_request_target` workflow that runs a PR's code: both would run strangers' code
  with access it must not have.
- **Never land red.** A GitHub ruleset rejects direct pushes to `master`, and PRs
  whose four QA jobs aren't green. Merge with `bin/land <pr>`, which waits for the jobs
  and says what is missing. A green PR may land without updating its branch first, so
  `master` can break when two PRs clash: if it goes red, fix or revert it before
  landing anything else.
- **No wall-clock assertions in correctness tests**, beyond generous guards against
  algorithmic blowups in Release builds. Performance is the bench's job, where load is
  controlled. Counts that depend on thread scheduling need a bound between the healthy
  and the broken regime, not at the typical value. A test that reads what a background
  thread or another process did first waits for it to catch up (an empty queue, a marker
  command), or turns that work off. Never add automatic retries to
  tests or QA checks: they hide real races.
- **Report what a failed check observed, not a guess at its cause.** "Terminated by
  SIGTERM" or "timed out during setup" is an observation; calling it an infrastructure
  problem needs supporting evidence (e.g. the log of whatever sent the signal). A crash
  is a failure until explained, and an inconclusive required check is not green. Rerun
  a failed check once only after a documented transient cause or a corrective action,
  and keep both attempts' evidence. An unexplained failure gets a focused
  investigation, not another try.
- **Fix at the lowest tier that reproduces the failure.** When a gate fails, find
  the failing test in the logs, reproduce it with a tier 2 command, fix it, then run
  the gate once more. Never loop the heavy profile while debugging.
- **Keep output out of the context window.** Redirect builds and test runs to a
  file and read the summary (`tail`, `grep -E 'FAIL|Error|error:'`). Use
  `-V`/verbose output only for the one test you are debugging.
- **Builds and tests in all worktrees share this machine.** Compilers wait for a slot, as many
  as free memory allows, and a third `ctest` run waits for one of two before it
  ([how](docs/qa.md#sharing-one-machine)). So a build that seems stuck is usually waiting:
  leave it. Build with `./bin/build` or `bin/qa`, which set this up; a build directory you
  configure yourself doesn't have it. Don't wrap builds in a memory limit of your own.
- Don't run two heavy profiles at once on the same machine (they compete for
  CPU, and bench numbers become meaningless). `release` already includes everything in
  `pr`, so if you need `release`, you don't need a separate `pr` run.
- A passing tier never excuses a skipped higher tier at its trigger point. Report
  what you didn't run as NOT_RUN with the reason.

## Coding conventions

- **Schema changes** ship as a new numbered `share/migrations/NNN_name.sql`, its
  relative symlink in `sync/src/chitra_sync/migrations/`, and updating
  `share/migrations/LATEST` to that filename (so concurrent schema PRs conflict
  explicitly before merging instead of landing duplicate numbers). Never edit a
  migration that has been merged. Migrations must work from old synthetic catalogs.
- **Every user-visible string** is `qsTr(...)` (QML) or `tr(...)` (C++) with entries in
  **every** catalog in `src/i18n/*.json` (100% completeness, alphabetically sorted keys,
  placeholder parity, CLDR plural forms, and `share/chitra.desktop` `Comment[<code>]`
  are enforced by `./bin/test` and `python3 scripts/i18n.py check`; run
  `python3 scripts/i18n.py fmt` to keep catalog keys sorted). Never concatenate
  translated fragments or hardcode `"MMMM yyyy"` / `"MMM yyyy"` formats (use
  `Translator::formatYearMonth`). Layouts must stay RTL-safe (the release matrix
  renders Arabic RTL).
- **Every new shortcut** appears in the `?` overlay and the shortcut table in
  [docs/guide/shortcuts.md](docs/guide/shortcuts.md#keyboard-and-mouse).
  Keyboard-first: new controls need keyboard operation and focus handling.
- Follow the live Omarchy theme (dark *and* light) and window rounding via the
  theme object; avoid new hard-coded UI colors (map cartography and test fixtures
  are intentional exceptions).
- Give interactive QML items a stable `objectName` so UI tests can find them
  (`objectName` is for tests, not accessibility: also set `Accessible.*`).
- User settings live in `~/.config/chitra/config.toml` with `CHITRA_*` env overrides;
  add one by adding an entry to `config::schema()` (`src/config.cpp`), its label and
  section in `PreferencesSheet.qml` (a UI test fails without one), and the settings
  table in [docs/guide/settings.md](docs/guide/settings.md#configuration). `settings.ini` in the data directory holds the app's own
  state only. Offer new behaviour toggles in `config.toml` rather than inventing a new mechanism.
- Sidecar protocol (JSON lines over the library's socket) changes must update `docs/sync-protocol.md`
  (and [docs/arch/sync.md](docs/arch/sync.md) if the summary changes) and both ends' contract tests.
  New iCloud write actions bind to the sidecar's capability flags
  (`backend.canFavorite` …), never a hard-coded `true`.
- Match the surrounding style. Don't introduce new `-Wall -Wextra` warnings;
  `qmllint` runs in the QA gate. Test helpers stay in `tests/`, not `src/`.
- User-facing docs: update the relevant `docs/guide/*.md` page (features, shortcuts, settings),
  `docs/install.md` (install, update, removal), the README only when a headline
  feature or the install command changes (it is the landing page; keep it short),
  and the matching `docs/arch/*.md` file (or `docs/architecture.md` for process-boundary changes) when a contract changes; close the issue (`Closes #N`) when you
  finish it.

### Text in the app

Readers know computers, but don't write software and haven't seen the code.

- Say what happened to their photos and what to do next, not how Chitra works. No "sidecar",
  "catalog", "geotagged", exit codes or raw errors: those go to Diagnostics. "Cache" is fine for the
  setting, "downloaded" is better for photos.
- One idea in a sentence, one sentence where one will do. A setting has a short name, and help that says what changes for the
  user. Leave out what the control already shows.
- One word for one thing: **sync** (not updates or refresh), **index** photos (not scan or prepare search), **upload**, **thumbnail** (in the grid)
  and **preview** (its small stand-in), **Diagnostics**, **Retry**.
- Buttons and menu items are verbs in Title Case and say what they do (**Remove**, not **Apply**).
  Everything else is in sentence case. "…" ends an item that asks for more, and work under way.
- Contractions, curly quotes and apostrophes (“ ” ’), US spelling, no "please". An error says "Couldn’t …"
  and then the way out.
- A tooltip is one short line. What needs more goes in the menu or sheet it opens.
- What Chitra repairs by itself gets no message over the photos (Q62).

`python3 scripts/i18n.py check` catches the part a script can.

## Finish and converge

Once the intended work is complete, prioritize getting the PR merged. Evaluate
feedback from people and automated tools on its substance: address findings that
materially affect correctness, security, user behavior, or confidence in the
change. Respect the repository's current approval and merge requirements.

Additional edits, branch updates, investigations, and verification should have a
concrete expected benefit. Do not keep polishing, refreshing a mergeable branch,
or pursuing optional suggestions simply because more feedback is available.
Because every push triggers a full CI run and an automated Copilot re-review,
batch all necessary fixes into one commit wave and self-review that fix diff
locally before pushing. Reuse verification evidence that remains valid; changes
still require the checks appropriate to their scope, and required CI must pass
on the final head.

Exercise judgment rather than following a fixed number of review rounds.
Investigate credible material concerns; defer improvements that do not justify
delaying this PR. Give a brief, concrete reason when deferring a plausible
concern. Record substantial actionable follow-ups as issues; minor suggestions
can stay in the handoff. Once required CI is green, PR comments are adequately addressed, and no
material concern or owner-only blocker (such as `perf-approved` or an open
decision) remains unresolved, land the PR (`bin/land <pr>`) without waiting for
further input—unless the owner asked to hold off on merging or a
workflow-specific policy restricts auto-merging (such as the usage-recording
agent in `docs/product.md` Q64), in which case hand off as ready to merge. Do
not keep searching for more work.

## Plan → implement → verify → ship → hand off

For application features, bug fixes, refactors and release prep (including work
handed to you by another agent):

1. **Plan.** Write an acceptance-criteria table from the change-risk routing:
   user-observable outcome, fixture/state, automated check, and any desktop/live
   evidence needed. Include failure and recovery paths. Keep scope proportional.
   **Present options and a recommendation and wait for the owner** before writing
   code when the change adds a new view or interaction pattern, changes how an
   existing feature works for the user (beyond fixing a bug), adds a dependency or
   binary growth, or trades away performance. Choices that follow existing patterns
   go ahead without asking. For visual/UX choices, a quick web prototype of 2–3
   options in a separate worktree has worked well.
2. **Implement** with regression tests at the lowest useful layer
   (model/DB/sidecar first; real window events for input/layout/focus). For bugs,
   show the test fails without the fix and close the gap it escaped through
   ([kaizen](#leave-it-better-than-you-found-it-kaizen)). Never use UI labels as
   the only oracle: assert asset identity and rendered pixels from known fixtures.
3. **Verify** following the [testing pyramid](#testing-pyramid-what-to-run-when):
   tiers 1–2 continuously while implementing, tier 3 (plus matching extras) when the
   change is complete, and the tier 4 CI gate on the PR. Investigate
   every failure. Don't retry until green, skip checks
   or weaken assertions. "It builds" is not verification: if a feature draws
   something (map, video, thumbnails), confirm it actually renders.
4. **Ship and land.** When the work is complete and the full suite passes, run a fast
   **pre-PR local adversarial review** over `git diff origin/master` (covering
   committed, staged and unstaged edits; use a fresh review subagent or dedicated
   review pass) before the first push—and again before pushing any substantial
   review-fix batch. Check specifically for
   concurrency/cancellation races, session replacement, suspend-safe clocks
   (`CLOCK_BOOTTIME`), Qt 6.5+ compatibility, invalidation/rollback paths,
   migration/i18n invariants, and tests that would pass even if the change were
   broken. Catching those locally takes ~1–2 minutes and avoids 30–50 minute
   CI + Copilot round-trips. Then check the diff for private details, commit,
   push your branch and open a PR (following the template) without waiting to be
   asked.
   **Babysit the PR after publishing it.** Do not stop once the PR is open and
   wait to be reminded. Watch CI (`gh pr checks <pr> --watch`) and actively
   check PR reviews and comments both while CI runs and after it finishes
   (including waiting for any in-progress automated review such as Copilot to
   post: `gh pr view <pr> --json reviews,comments` and
   `gh api --paginate repos/{owner}/{repo}/pulls/<pr>/comments`, every page).
   Diagnose and fix any CI failures, and apply
   [Finish and converge](#finish-and-converge) to PR comments: evaluate findings
   on their substance, batch necessary fixes with regression coverage, reply in
   the thread with what changed or a brief concrete reason for substantive
   deferrals or disagreements, push, and keep babysitting the updated head until
   CI is green and comments are adequately addressed.
   **Land by default.** Once required CI is green and PR comments are adequately
   addressed (and no owner-only blocker such as `perf-approved` or an open
   decision remains), land the PR with `bin/land <pr>` without waiting for
   further input from the owner—unless the owner explicitly asked to hold off on
   merging or a workflow-specific policy restricts auto-merging (such as the
   usage-recording agent in `docs/product.md` Q64). When holding off on merging,
   still babysit CI and monitor and address PR comments—just stop before running
   `bin/land <pr>` and hand off as ready to merge.
   For any visible UI change, generate PR screenshots with `./bin/qa shot --view ... --theme both`
   (using the curated CC0 pack in `fixtures/cc0/`, or use the `showcase-*.png` captured
   automatically by `./bin/qa pr` / `release`) rather than solid-color `chitra_ui_tests` squares;
   never use a real photo library.
   Finished work isn't done while it sits uncommitted in a worktree. If the suite
   fails or you are blocked on an owner decision, don't open the PR; hand off
   with what's failing or open instead.
5. **Hand off** with: the PR link, commit and dirty state, change summary,
   acceptance criteria covered, commands and results, scorecard path, and
   remaining FAIL / NOT_RUN / desktop or live-account gaps. List the cleanups you
   made and the issues you filed for ones you left. Close an issue only with
   evidence.

**Finishing work.** Don't stop while you still owe work the task asked for. Carry on
with whatever doesn't depend on the owner's answer; if you notice yourself offering
to wait or inviting the owner to redirect you, do the next part instead. Ordinary
obstacles (a failing build, a timeout, a locked file, an empty result, a flaky tool)
get diagnosed first and, within the testing rules above, worked through. Deliberate
blockers (a `needs-decision` issue, another agent's uncommitted work, an approval
rule in this file, a step that needs root) are left alone: say plainly what you
found and finish what you safely can. This doesn't replace the confirmations above
for destructive or outward-facing actions.

**Offer an optional owner preview early.** For changes whose interaction, layout,
keyboard/mouse feel or native behavior would benefit from human input, prepare
`./bin/qa try --prepare-only` (65k scale library overlaid with CC0 photos) or
`./bin/qa try --showcase --prepare-only` (100-item CC0 library with playable
videos, Live Photos, synthetic EXIF and a mock connected sidecar) once focused checks
give reasonable confidence, and offer its launcher before finishing the whole feature set. Launch it when
requested, using a fixture suited to the change. Include the build identity,
synthetic fixture, relaunch command and a few things to try in the handoff/PR.
Continue independent work while feedback is pending. This adds no approval gate:
waiting for a trial must not block feature completion, PR creation or landing
the PR unless the owner explicitly asks to hold off on merging. Required CI
checks and review-comment resolution still apply. See the
[interactive preview workflow](docs/qa.md#optional-interactive-preview).

Documentation-only edits need content and link review instead of the app gate.

**Be token-efficient with QA evidence.** Read `build/qa/<run>/scorecard.md` first and
stop there if it passes. Open logs only for failures (search/tail them). Open at most
3 screenshots, only when the change affects what is drawn, and say which ones you
reviewed.

## Token efficiency

Most of an agent session's budget goes on reading, not on tests. Keep reads small:

- **Search with `git grep -n` or `rg`, never `grep -r` from the repo root.** A
  recursive grep also walks `.worktrees/` (full copies of the repo), `build/`,
  `sync/.venv/` and the 9 MB binary basemap, so each hit comes back many times.
  Scope searches to a path (`-- src/`), and start with `-l` or `-c` to see where
  the matches are before printing lines.
- **Make screenshots cheap.** Prefer pixel or asset-identity assertions in tests
  over looking at images. When you must look, crop to the changed region first
  (`magick in.png -crop WxH+X+Y out.png`) and stay within the 3-image limit.
- **Ask instead of exploring.** If a requirement is ambiguous, one question to the
  owner is cheaper than reading half the codebase to guess, and avoids building
  the wrong thing.

## Working alongside other agents

The owner often runs several agents (Claude, Codex, Antigravity) on this repo at
the same time, and hands unfinished work from one to another.

- **Always work in an isolated worktree; leave the primary checkout clean.**
  Before editing, run `git status` and `git worktree list`. Never edit, build
  or commit directly in the shared `master` checkout when other agents may be
  running; create a dedicated worktree branched from `origin/master` (e.g.
  `git worktree add .worktrees/<id> -b feat/<id>-<slug> origin/master`).
  Never create nested worktrees inside `build/`. Uncommitted changes you didn't
  make belong to someone else: leave them alone, never revert, stash or reformat
  them, and never sweep them into your commit. Stage files explicitly
  (`git add <paths>`; no `git add -A` / `-a`). If you are asked to commit
  pending work of unknown origin, review it and summarize what it does first.
- Parallel subagents and concurrent sessions each get their own worktree and
  branch, and should target disjoint subsystems (`sync/`, `src/map*`,
  `share/index/`, etc.). When two tasks must touch the same files, stack the
  second PR on the first branch (`bin/land` merges stacked PRs cleanly) instead
  of racing two independent branches against `master`.
- Before starting an issue, check it isn't already claimed (an assignee, an
  existing branch/worktree, or an active agent). Wait or pick another unclaimed item.
- When resuming another agent's half-finished work, rebuild and test it as if
  it were new; don't trust its claims of completion.
- Prune worktrees and branches you created once they're merged.

## Commits, branches, PRs and issues

- **One issue per branch/PR.** Branch `<type>/<issue>-<slug>`
  (e.g. `feat/10-viewer-zoom`); prototypes use `proto/<slug>`. Small
  [kaizen](#leave-it-better-than-you-found-it-kaizen) cleanups may ride along as
  separate commits.
- **Titles of commits and PRs are [Conventional Commits](https://www.conventionalcommits.org/):**
  `type(scope): summary`. Types: `feat`, `fix`, `refactor`, `perf`, `test`,
  `docs`, `style`, `chore` (plus `build`/`ci` for build or CI-only changes).
  Scope is the area touched: `viewer`, `grid`, `timeline`, `map`, `albums`,
  `sync`, `catalog`, `cache`, `qa`, `bench`, `i18n`, `packaging`, `agents`, …
  The summary is a short, imperative, lowercase description of the change, with no
  trailing period, ideally ≤ 72 characters in total. Examples:
  `feat(viewer): add mouse-wheel zoom and drag to pan`,
  `fix(sync): keep shared album pages from refetching expired URLs`,
  `perf(grid): lay out rows per day off the GUI thread`,
  `docs(agents): adopt conventional commit titles`.
- **Body explains why**: the problem, the user-visible effect, and the reasoning
  behind non-obvious choices or trade-offs. Don't narrate what the diff already
  shows (files touched, functions renamed). Leave out details that go stale,
  such as test counts, line counts or "all tests pass". Keep measurements that
  justify the change (e.g. RSS or startup before/after, binary size growth).
  Reference issues in the footer: `Closes #10`, `Refs #4`.
- **Screenshots for visual changes.** When a PR adds or changes something visible
  (new view, control, layout, map styling), include screenshots that clearly
  show it, before/after when it changes existing UI. Take them from the
  synthetic QA fixture (`build/qa/<run>/*.png`) or a disposable test catalog,
  never from the owner's real library. Attach them with
  `gh pr create|edit|comment --attach <png>` (gh ≥ 2.99). If the upload fails,
  quote the error and list the PNG paths in the PR.
- Keep commits focused: separate unrelated fixes, and don't mix issues.
- PRs follow [.github/pull_request_template.md](.github/pull_request_template.md)
  and the feature gate in `docs/product.md` (bench numbers, QA scorecard, screenshots reviewed).
  The template's sections hold verification evidence; the description above them
  still follows the why-not-what rule.
- **Finished work ends landed (unless told to hold off).** Commit, push and open
  the PR yourself once the full suite passes; don't wait to be asked. Once the PR
  is published, babysit it for CI failures and PR comments (including waiting
  for any in-progress automated review such as Copilot:
  `gh pr view <pr> --json reviews,comments` and
  `gh api --paginate repos/{owner}/{repo}/pulls/<pr>/comments`), fixing failures
  and addressing review comments until CI is green and comments are adequately
  addressed. Then, if no owner-only blocker (such as `perf-approved` or an open
  decision) remains, land it (`bin/land <pr>`) without waiting for further input
  from the owner—this is the default unless the owner asks to hold off on
  merging or a workflow-specific policy restricts auto-merging (such as the
  usage-recording agent in `docs/product.md` Q64). If holding off on merging,
  still monitor CI and PR comments and address them, just don't land it yet.
  Never force-push `master`, rewrite published history, or tag a release without
  being asked. Releases are cut by pushing a `v*` tag after `./bin/qa release`
  and the [release checklist](.agents/skills/chitra-qa/checklists/release.md).
- Deferred phases, substantial actionable follow-ups and feature requests become
  GitHub issues using the [issue rubric](docs/issues.md) and [work-item template](.github/ISSUE_TEMPLATE/work-item.md).
  Set exactly one native Type (`Bug`, `Feature`, `Task`) and apply actual intent,
  priority (`P0`–`P4` for urgency and user impact, `future`) and `size:` labels. Include evidence and verifiable acceptance criteria, and link the source task. Keep
  required correctness/tests/docs in scope; small verified cleanups follow the
  kaizen rule above. Never reuse a feature ID; new issues don't need one.

## Safety and privacy

- **Never commit personal information**: no Apple ID/email, names, real photo
  metadata, locations, session files, tokens or screenshots of the owner's real
  library. Fixtures are synthetic. Check diffs and QA artifacts before pushing.
- Never use real iCloud credentials or trigger a login/2FA prompt in automated work.
  `./bin/qa live-probe` (cached session, read-only) only when asked.
- Never write to the owner's real catalog or cache (`~/.local/share/chitra`,
  `~/.cache/chitra`). You *may* read it for diagnosis when the owner allows it, and
  use copies for experiments.
- Don't install from your working tree into `~/.local`: the owner's installed app is
  separate from this checkout.
- Keep machine details out of commits, PRs and issues: home directory paths,
  hostnames, private links, and counts or dates from a real library.
- QA never authorizes publishing, installing system packages, changing desktop
  settings, or using root. If root is needed, ask the user.

## Working with the owner

- Desktop with a **mouse, no trackpad**: design and test wheel/drag interactions
  for a mouse first; trackpad gestures are a bonus.
- Reference points for UX are Apple Photos (Mac) and Google Photos. Keyboard-first,
  minimal chrome, no flicker or half-loaded states (prioritize the visible
  viewport and newest items).
- When asked to "think like a PM" or brainstorm, produce a prioritized list with
  explicit questions for the owner, open each question as a `needs-decision` issue, and record
  the owner's answers under Owner decisions in `docs/product.md`.
- Keep reports short: what changed, how it was verified, what is still unverified.
