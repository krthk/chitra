# Chitra — Product Roadmap

**Status:** Living document. Last revised 2026-12-09 (after v0.1 MVP, commit `c1bb407`). Owner questions Q1–Q16 decided; Q17 (thumbnail backfill) open. **P0 progress:** F0.1, F0.2, F0.3, F0.7 and F0.8 merged to `master`; F0.4, F0.5 and F0.6 open. **Chitra is now scoped as an iCloud Photos client.**
**Audience:** The owner, plus any coding agent that picks up work from this file.
**Companion doc:** [architecture.md](architecture.md) covers *how* v0.1 is built. This file covers *what* to build next, in what order, and under what constraints.

---

## 0. How an agent should use this file

1. **Pick the lowest-numbered phase that still has open items.** Inside a phase, take items in the order listed unless an item says it is blocked.
2. **Skip anything marked `❓`** until the matching question in [§8 Open Questions](#8-open-questions-for-the-owner) has a decision written under it. **Never build anything in [§6 Parked](#6-parked--dropped).** Don't guess on either.
3. **Follow the repo's QA workflow** ([AGENTS.md](../AGENTS.md) and the [chitra-qa skill](../.agents/skills/chitra-qa/SKILL.md)) from planning onwards: write an acceptance-criteria table using its change-risk routing, and run `./bin/qa pr` before handing off. **Read [§1a Library model](#1a-library-model-decided) and [§2 Performance Constitution](#2-performance-constitution-non-negotiable) before writing code.** Every item has to pass the [§3 Feature Gate](#3-feature-gate-checklist-every-pr). If an item can't meet a budget, stop and record why under that item instead of shipping a regression.
4. **One item per PR.** Use the item ID in the branch name (for example `feat/F1.1-viewer-zoom`) and in the commit/PR footer (`Roadmap: F1.1`). Titles follow the conventional-commit rule in [AGENTS.md](../AGENTS.md#commits-branches-prs-and-issues) (for example `feat(viewer): add zoom and pan`).
5. **When you finish an item**, change its status box from `[ ]` to `[x]`, add the PR or commit hash, and record the measured bench numbers next to it. If you find new work, add it as a new item with a new ID. Never renumber or reuse IDs; gaps in numbering are expected because some items were parked or dropped.
6. **Keep the existing invariants:** no GUI-thread I/O, network and auth only in the sidecar, SQLite WAL with a single writer, live Omarchy theme and i18n (`en` + `da`, RTL-safe), keyboard-first, and every new string translated.

Status legend: `[ ]` open · `[~]` in progress · `[x]` done · `❓` needs owner decision · `✅` decided · Size: **S** ≤ 1 day · **M** 2–4 days · **L** 1–2 weeks.

---

## 1. Product vision

> **Chitra is iCloud Photos for Linux.** It brings the experience of Photos on a Mac to Omarchy, but faster, lighter and keyboard-first.

### Who it's for
An Omarchy or Hyprland user whose photos all come from an iPhone and live in iCloud Photos (60k today, possibly 200–300k later). They want to:
- see new iPhone photos on the desktop **immediately**;
- browse, find, tidy (favorite, hide, delete) and grab photos without waiting;
- see changes made on the iPhone (including deletes) reflected in Chitra, and changes made in Chitra reflected on the iPhone;
- keep their photos on disk if Apple ever cuts off web access;
- use Chitra on more than one machine.

### The six jobs Chitra must do excellently
| # | Job | Today (v0.1) | Target |
|---|---|---|---|
| J1 | **See it:** fast browsing and viewing | Grid + basic viewer | Zoom, in-app video and Live Photos, info panel, justified grid |
| J2 | **Find it:** get to any photo in seconds | Scroll + scrubber | Search, media types, albums, library switcher; later a dedicated intelligent-search release |
| J3 | **Grab it:** get photos into other apps | Copy, drag, export | Export presets, right-click Open with…, wallpaper, CLI |
| J4 | **Tidy it:** changes that sync with iCloud | Read-only | Favorite, hide, delete (with Recently Deleted), albums |
| J5 | **Keep it:** your library survives on disk | Optimize Storage cache | Download Originals mode, sync-safety guards, export the whole library |
| J6 | **Add to it:** get files into iCloud | None | Upload from Chitra or the file manager (low priority) |

### What "excellent" means here
Chitra competes on **speed, focus and trust**, not on feature count. When choosing between a feature that's 80% as capable but costs nothing at idle and one that's 100% capable but adds a resident process, choose the first.

---

## 1a. Library model (decided)

This is the product's foundation. Every item must respect it.

1. **iCloud is the home of every photo.** Chitra is a client, like Photos on a Mac. Anything on local disk is a cache of iCloud.
2. **No Chitra-only data.** Chitra never stores anything you create (albums, tags, ratings, captions, edits) that doesn't sync to iCloud. If iCloud can't store it, Chitra doesn't offer it. Indexes derived from photos (thumbnails, search indexes) are fine because they're caches.
3. **Two storage modes per machine**, the same as Photos on a Mac:
   - **Optimize Storage** (default, as in v0.1): thumbnails are kept, and full-size images and originals are downloaded on demand into a bounded cache.
   - **Download Originals:** every original is kept on this machine, in a location you choose (for example an external disk).
4. **Deletes follow iCloud.** A photo deleted anywhere (iPhone, Mac, icloud.com or Chitra) shows up in Chitra's **Recently Deleted**. When iCloud permanently removes it (about 30 days later), Chitra removes its local copies too.
5. **Local data survives broken sync.** Local data is only removed because of an explicit deletion or expiry from iCloud, protected by a mass-delete guard (F2.14). An expired sign-in, a broken Apple API, a network outage, sign-out or a sync bug never wipe local data. If sync stops working, Chitra keeps working read-only from what's on disk.
6. **Getting photos out:** copy, drag, export, Open with… and a full **Export Library** escape hatch (F2.13).
7. **Getting photos in:** upload to iCloud (F3.7, low priority).
8. **Multiple machines:** each machine is an independent iCloud client with its own trusted session, cache and storage mode. iCloud is the only shared state; Chitra never syncs anything between machines itself. Settings travel via dotfiles (`config.toml`).
9. **Scale:** must handle libraries of **300k+ assets** without slowing down.

---

## 2. Performance Constitution (non-negotiable)

These budgets are **product requirements**, not aspirations. They are measured by the bench harness (F0.1) on a synthetic **300k-asset** library unless noted.

| Metric | Budget | Notes |
|---|---|---|
| Cold start → first painted grid (cached library) | **≤ 400 ms** | Process exec to first frame with thumbnails from disk |
| Scroll / fling | **No dropped frames** at display refresh (60/120 Hz) | p99 frame time < 1 frame interval during scripted fling |
| Viewer next/prev (cached display image) | **≤ 50 ms** | Neighbors are prefetched |
| Idle CPU (window unfocused or hidden) | **0%** (no timers, no polling) | Only event-driven wakeups |
| RSS, browsing 300k library | **≤ 168 MB** (post-F0.8 baseline 152 MB + 10%) | Steady-state VmRSS after fling, viewer and resize, offscreen software renderer. Gated in CI by `bin/bench --compare`. Was 553 MB before F0.8 |
| RSS of optional modules when unused | **0 bytes** | Video player and future intelligence code load lazily and unload when done |
| Search keystroke → results updated | **≤ 50 ms** (300k) | Indexed SQL or in-RAM filtering only |
| Row layout recompute on resize | **≤ 10 ms** (300k) | Includes the justified layout |
| Binary / package size growth per feature | Flag anything **> 1 MB** | Large dependencies need an owner decision |
| Background downloads (Download Originals, upload) | **No visible jank** while browsing | Background work always yields to on-screen requests |

### Architectural rules that protect the budgets
- **Lazy everything optional.** Qt Multimedia and any future ML code load via `Loader` or plugins only when first used, and never at startup.
- **Network and auth live only in the sidecar.** `chitra-sync` only runs while it has work and exits when idle.
- **SQLite is the index; RAM holds only `LightAsset`.** New metadata goes into new tables or columns read on demand, never into the in-RAM struct unless it's needed for grid layout or filtering.
- **No background polling.** Sync runs on window focus, `R`, and explicit actions. "Eventually reflected" means "on the next focus or refresh".
- **Every new dependency needs a written justification** in its PR, covering what it costs in size, startup and idle time and why no in-tree option works.

---

## 3. Feature Gate checklist (every PR)

- [ ] `bin/bench` shows no budget regression (paste before/after numbers into the PR).
- [ ] No new work on the GUI thread (I/O, decoding, SQL writes); verified by the GUI-thread watchdog (F0.2).
- [ ] Optional subsystems are not loaded at startup (`bin/bench --startup-modules` shows an unchanged module list).
- [ ] Acceptance-criteria table written per the chitra-qa change-risk checklist, with evidence for each row.
- [ ] `./bin/qa pr` passes. Report the scorecard path, plus any FAIL or NOT_RUN checks. UI changes also run `./bin/qa release` with the PNGs inspected; model, thread or image changes also run `./bin/qa sanitizer`.
- [ ] Unit/QML tests added; `bin/test` green; `qmllint` clean. iCloud writes are tested against a mocked CloudKit.
- [ ] Respects the §1a library model: no Chitra-only user data, and no path that deletes local data except an iCloud deletion or expiry.
- [ ] Every new shortcut appears in the `?` overlay and the README; all new strings are in `en.json` and `da.json`.
- [ ] Works offline; cloud-dependent UI degrades gracefully.
- [ ] Dark, light and RTL screenshots checked (`omarchy agent look app`).
- [ ] Any schema change ships as a numbered migration (F0.3).
- [ ] Docs updated: this file's status, plus `architecture.md` if a contract changed.

---

## 4. Roadmap at a glance

| Phase | Theme | Outcome | Rough size |
|---|---|---|---|
| **P0** | Foundations | Bench at 300k, migrations, settings, single instance, iCloud-only focus | ~2 weeks |
| **P1** | "I can live in it" | Table-stakes viewing (zoom, video), finding, grabbing, right-click menu. Chitra becomes a daily driver | ~4 weeks |
| **P2** | Photos-on-Mac parity | Favorite, hide and delete synced with iCloud, Recently Deleted, albums, Download Originals, Export Library, sync safety | ~4 weeks |
| **P3** | Adding photos (low priority) | Upload to iCloud from Chitra and the file manager | ~1–2 weeks |
| **P4** | Delight | On This Day, shared albums, album editing | Open-ended |
| **Future** | Intelligence release | Google Photos-class search: people, places, things, text. Starts only after its design doc is approved | Major release |

---

## 5. Feature backlog

### P0 — Foundations

#### F0.1 Performance bench harness & CI gate — **M** `[x]` (branch `feat/F0.1-bench`, merged in `93758b4`)
**Why:** Performance is the #1 product criterion, so it has to be measured before features pile up.
- `bin/bench` generates a deterministic synthetic library (**300k assets**, mixed aspect ratios, ~8% video, Live Photos, Personal and Shared Library zones) into a temp data dir with pre-baked thumbnails.
- Measures cold start to first frame, scripted fling frame times (p50/p95/p99), viewer step latency, layout recompute, search latency, RSS at steady state, idle CPU over 30 s unfocused, and the list of loaded shared libraries at startup.
- Emits JSON; CI compares against `bench/baseline.json` and fails on a >10% regression in any budget.
- **Done when:** CI runs it offscreen on every PR, and the baseline numbers are recorded in §2 (replacing the provisional RSS ceiling).
- **Built:** `bin/bench` (driver), `build/chitra_bench_fixture` (300k library in ~5–9 s, cached per generator version), `src/benchprobe.cpp` (in-app probe, only when `CHITRA_BENCH` is set), `bench/benchlib.py` + `bench/baseline.json` (gate), `./bin/qa bench` profile (in the CI QA matrix). Gate policy and offscreen caveats are in the README "Benchmarking" section.
- **Baseline (2026-12-09, i7-13700F, 24 threads, Qt 6.12.1, offscreen + software scene graph, 300,000 assets / 297,513 visible):**

  | Metric | Measured | Budget | |
  |---|---|---|---|
  | Cold start → first grid frame with thumbnails (median of 3) | 855 ms (runs: 873 / 842 / 855) | ≤ 400 ms | ❌ ~780 ms of it is loading 300k rows and building the layout synchronously before the window exists (76 ms with 2k assets) |
  | Fling frame interval p50 / p95 / p99 | 15.7 / 16.8 / 17.4 ms, 0 frames > 25 ms | p99 < 16.7 ms | offscreen intervals follow Qt's animation timer, not vsync; per-frame cost p99 1.2 ms. Needs `--platform wayland` to judge |
  | Viewer next (display cache on disk) p50 / p95 | 15.1 / 18.9 ms; prev 4.2 ms; open 17.3 ms | ≤ 50 ms | ✅ |
  | Row layout recompute on resize p50 / max | 84 / 90 ms (resize → frame 86 ms) | ≤ 10 ms | ❌ `PhotoRowModel::setColumns` resets the model and rebuilds the 300k key hash + layout |
  | Search latency | not measured | ≤ 50 ms | search doesn't exist yet (F1.7); the metric slot is reserved |
  | RSS after startup / steady state | 356 / 553 MB (RssAnon 498 MB) | was 350 MB provisional | now locked at 608 MB in §2 |
  | Idle CPU, 30 s unfocused / 30 s hidden | 0.003% / 0.001% | 0% | ✅ 1 wakeup in each window (counted on threads alive for the whole window; 15 thread-pool workers retire during the unfocused one) |
  | Startup modules | 19 Qt modules + 10 Qt/QML plugins, no Multimedia | unchanged | `libQt6Network` also maps curl, krb5 and libproxy at startup |

  The two ❌ rows are existing behaviour the bench exposed, not regressions from F0.1; they are recorded under F0.8. Search latency gets measured once F1.7 exists.
- **Zero cost when `CHITRA_BENCH` is unset** (A/B against `f37e5be`, 300k fixture, offscreen, 3 alternating runs each, load ≤ 1.2 on 24 threads): startup CPU 0.89–0.91 s vs 0.90–0.92 s, RSS 359–362 MB vs 358–359 MB, 0 idle CPU and 0 wakeups over 30 s, 4 threads and no child processes in both. Same linked libraries; the binary grows by 97 KB (the probe code).
- **Deviation from "fails on a >10% regression in any budget":** memory, idle wakeups/CPU, the startup module set and run sanity gate everywhere; wall-clock timings gate at +10% only on the host that recorded the baseline and are advisory (warn past +50%) on other machines, CI runners included, because a different CPU says nothing about a regression. Budgets are flagged in the report but don't fail a run, since the baseline already misses two of them.

#### F0.2 GUI-thread watchdog (debug builds) — **S** `[x]` (branch `feat/F0.2-gui-watchdog`, merged in `5881155`)
- Debug builds log a warning with a backtrace whenever the GUI thread is blocked for more than 16 ms, and the bench fails if any occur during scripted runs.
- **Built:** `src/guiwatchdog.h` / `src/guiwatchdog.cpp` (compiled in only when `CHITRA_GUI_WATCHDOG=1`, set automatically for Debug builds; inline no-ops and `using GuiApplication = QGuiApplication` in Release builds for zero overhead). Uses `chitra::GuiApplication::notify()` to time GUI-thread dispatches, disarms in `QAbstractEventDispatcher::aboutToBlock()` so idle/modal `poll()` waits produce zero wakeups, and interrupts blocked dispatches via async-signal-safe `SIGUSR2` + pre-warmed `backtrace()` (symbolized off-thread via `dladdr`/`abi::__cxa_demangle` with `-rdynamic` in Debug). Configurable via `CHITRA_WATCHDOG_THRESHOLD_MS` and `CHITRA_WATCHDOG_DISABLE=1`.
- **Bench integration:** `src/benchprobe.cpp` tags each bench stage (`fling`, `viewer`, `layout`, `idle`) and writes `watchdog` status/stalls into the probe JSON; `bench/benchlib.py` fails `sanity_failures()` and `gui_watchdog_stalls` (`limit: 0`) whenever stalls occur during a Debug scripted run; `bin/bench --require-watchdog` enforces that the watchdog was active.
- **Verified:** `guiWatchdogDetectsStallAndCapturesBacktrace` passes under Debug ASan/UBSan (`./bin/qa sanitizer`), catching a 55 ms test block at 16.1 ms with demangled stack frames and 0 false positives while idle. End-to-end plain Debug `bin/bench --count 1000 --require-watchdog` passed with 0 stalls (`idle wakeups: 3/3`), and failed (`exit 1`, `45.2 ms in fling` with backtrace) when a 45 ms stall was injected via `CHITRA_BENCH_TEST_STALL_MS=45`. Note: on a Debug+ASan build (4× slower than plain Debug), resize also surfaced `Theme::colors()` rebuilding a `QVariantMap` on each QML read (~21–31 ms under ASan), a useful lead for F0.8/F1.5.

#### F0.3 Versioned schema migrations — **S** `[x]` (branch `feat/F0.3-migrations`, merged in `629acee`)
**Why:** Nearly every later feature adds tables. Ad-hoc `ALTER TABLE` checks won't scale.
- Use `PRAGMA user_version` with ordered migration steps, shared by the C++ `CatalogDb` and the Python `db.py` (one source of truth: SQL files in `share/migrations/NNN_*.sql` that both apply).
- Back up `catalog.db` before running any migration; on failure, roll back and show a clear error.
- Fold the existing `crawl_offset` and `migrate_legacy_movies` fixes into migration 001/002.
- **Done:** `share/migrations/001–003` (baseline, `crawl_offset`, legacy movies) are embedded in C++ and packaged for `chitra-sync`. Both runners use `BEGIN IMMEDIATE` + a re-check, keep 3 `VACUUM INTO` backups, and refuse newer schemas. Mechanism is in architecture.md §5. The open-time fast path is one `PRAGMA user_version` read. `bin/qa` gained an `installed-migrations` step that upgrades a synthetic v0.1 catalog through the staged app and sidecar, and checks a too-new catalog is refused unmodified.

#### F0.4 Settings: config file + minimal Preferences panel — **M** `[ ]`
- Omarchy-style, human-editable `~/.config/chitra/config.toml`, read at startup and watched for changes. It replaces `settings.ini` for user-facing options (keep `settings.ini` for internal state). Being a dotfile, it also carries settings between machines.
- A small Preferences dialog (`,` shortcut) covering the account, storage mode (F2.6), cache budget, grid style, export presets and the `icloud.writes` switch. It only edits the TOML file.
- **Done when:** every option is settable both in the TOML and in the UI, and changes apply without a restart where feasible.

#### F0.5 Single instance + D-Bus activation — **S** `[ ]`
- Register a D-Bus name (for example `org.chitra.Chitra`; final ID to be confirmed). A second `chitra …` invocation forwards its args (focus, upload files) to the running instance and exits.
- Prerequisite for the CLI (F1.13) and file-manager upload (F3.7).

#### F0.6 Sync protocol v2 & capability flags — **M** `[ ]`
**Why:** P2 adds iCloud writes. The UI needs to know what's currently allowed, and the sidecar contract has to stay versioned and documented.
- Version the JSONL contract as **Sync Protocol v2** and document it in `docs/sync-protocol.md`. Add a `capabilities` event (`canFavorite`, `canHide`, `canDelete`, `canUpload`, `canAlbums`) that the sidecar sends after authenticating, combining the `icloud.writes` setting with anything it knows about API health.
- The UI enables or disables actions from these capabilities instead of hard-coding them.
- Contract tests with a mocked sidecar. Don't add any write commands yet; those come in P2.

#### F0.7 Focus: hide local-folder browsing — **S** `[x]` ✅ (branch `feat/F0.7-hide-local-folders`, merged in `e319f71`)
- **Built:** `[experimental] local_folders` in `settings.ini` (env `CHITRA_EXPERIMENTAL_LOCAL_FOLDERS`), default off; hides `O`, sidebar entries, empty-state hint, `?` row and `chitra /path` (prints a notice, opens iCloud); local rows and cache kept. QA: `bin/qa pr`/`release`/`sanitizer` pass, with window-level tests in `qa_ui_tests.cpp`; the installed smoke check opts in to local folders and also checks the default launch refuses them.
**Why:** Owner decision: Chitra is an iCloud client for now, and local folders are parked (§6).
- Hide the local-folder entry points (the `O` shortcut, the sidebar entry, `chitra /path` and first-run prompts) behind a `experimental.local_folders = false` config flag. **Keep the code**; don't delete `LocalFolderSource`.
- Existing local sources in a user's catalog stay readable when the flag is on, and are hidden when it's off. Their data is never deleted automatically.
- Update the README and shortcuts overlay.

#### F0.8 300k-scale hardening — **M** `[x]` (branches `feat/F0.8a-startup-layout`, `feat/F0.8b-sync-scale`, `feat/F0.8c-footprint`, merged in `a3b5c57`, `63c36ac`, `b02dd0c`; C++ WAL-switch race fixed in `2937f18`)
- **Verified (integrated, `2937f18`):** `bin/qa pr`, `sanitizer` and `release` PASS on a clean tree. Release `bin/bench` at 300k, load ≤ 0.6: first grid frame 855 → **127 ms**, layout recompute max 89.6 → **3.4 ms** (p50 1.97 ms), resize to frame 86 → 8.7 ms, steady RSS 553 → **152 MB**, idle unchanged (1 wakeup per 30 s), startup modules unchanged. Debug `bin/bench --require-watchdog` at 300k: **0 stalls**. `bench/baseline.json` re-recorded from this build. Viewer open 17 → 17–23 ms (noisy; display images are now released when the viewer closes), within the 50 ms budget.
- Profile and fix any step that grows faster than linearly with library size: initial crawl resumability across restarts, thumbnail backfill throughput and ordering (newest first, on-screen first), `changes/zone` handling of very large deltas, catalog reload cost after `catalog_batch`, and SQL indexes for every filter the UI uses.
- **Bench findings from F0.1** (see the F0.1 table): cold start at 300k is 855 ms against a 400 ms budget because `Backend` loads every `LightAsset` and builds the row layout on the GUI thread before `engine.load`; a resize that changes the column count costs ~84 ms against 10 ms because `PhotoRowModel::setColumns` does a full model reset and rebuilds the 300k-entry key hash; steady RSS is 553 MB, mostly `LightAsset` strings (RssAnon 498 MB). `QtNetwork` is only used for the Hyprland `QLocalSocket` in `theme.cpp`, yet it maps curl, krb5 and libproxy into every start; a plain socket would drop them.
- **Part a — cold start, grid layout, reload cost (branch `feat/F0.8a-startup-layout`):**
  - **Built:** `CatalogSnapshot`/`GridAsset` (immutable, shared grid index; all text packed in one `QByteArray`, no per-photo key hash) and `CatalogLoader` (own `CatalogDb` connection on a one-thread pool; one read transaction posts the day skeleton, counts and newest 2,000 photos, then fills the rest in 25k-row chunks). `Backend` waits only for that first part before `engine.load`. `PhotoRowModel` derives rows from per-day offsets: a column change is `O(days)` with tail inserts/removes and `dataChanged`, no reset; catalog updates become per-day-run `beginInsertRows`/`beginRemoveRows`. After `catalog_batch` the loader reads `rowid > maxRowid` and merges; a count mismatch (tombstone), sync going idle and local rescans trigger a verify pass that diffs day by day off the GUI thread. Selection, focus and viewer follow photos by `(local_day, capture, key)`. `Main.qml` keeps the top-of-viewport photo (and the focused tile) in view across column changes, and tile badges are `Loader`s so new tile rows are cheap (the Debug watchdog caught 16–20 ms delegate creation during resize). No new SQL index and no migration 004: the existing covering grid index serves the skeleton (10 ms) and ordered stream, and all reads are off the GUI thread. Change-tracking triggers were rejected because the sidecar counts writes with `total_changes`, which includes trigger writes (`sync/tests/test_server.py` asserts exact counts).
  - **Verified:** 300k bench (offscreen, load 1.13→0.91, vs F0.1 baseline): cold start to first grid frame 855 → **148 ms** (runs 152/144/148; master measured 919 ms at load 1.85→1.02 in the same session), layout recompute p50/max 84/90 → **1.9/3.2 ms**, resize to frame 86 → 8.6 ms, RSS after startup 356 → 152 MB, steady 553 → **276 MB** (RssAnon 498 → 221 MB), viewer open 18.2 ms, idle 1 wakeup per window, `--compare` PASS. Debug `bin/bench --require-watchdog`: 0 stalls (cold start 154 ms, layout max 5.7 ms). New tests: `photoRowModelColumnChangeIsIncrementalAt300k` (≤ 10 ms Release, 50 ms Debug/sanitizer, no reset, row structure checked against the definition), `photoRowModelIncrementalUpdatesMatchFullRebuild` (under `QAbstractItemModelTester`; top insert at row 0, append, in-day growth, flag change, removals, mixed; every intermediate state valid; equals a fresh model), `catalogLoaderSkeletonFirstThenDeltaAndVerify` (real temp DB with sidecar-style upserts), `backendAppliesCatalogBatchesIncrementally` (mock sidecar emitting `catalog_batch`; selection, focus and viewer stay on their photos) and UI `resizeKeepsAnchorFocusAndSelection`. Against master the model and UI tests fail (7 resets, 51 ms column change, insert at row 35 instead of 0, anchor and focused tiles scrolled out of view); mutations (no count-check fallback, Delta instead of Verify on idle, transition boundary moved, selection not remapped) each fail a test.
  - **Not covered:** until the remaining rows stream in (the first part arrives 16–20 ms after the request and all 297,513 rows by 410–430 ms at 300k, measured with a scratch harness at load 0.5), actions on a not-yet-loaded tile (open, select) are no-ops, though navigation, counts and the scrubber are already final. In-place updates (favorite flips, hides) from iCloud show at the next sync-idle verify, not per batch. The thumbnail viewport prioritisation still calls `CacheManager::lookupPath` on the GUI thread (F0.8c area).
- Measure thumbnail disk use at 300k and report it in the Diagnostics dialog. Per Q14, all thumbnails stay on disk permanently by default. Add an optional `cache.thumbnail_cap_gb` setting: when set, the newest years stay permanent and older thumbnails are re-downloaded as you scroll to them.
- **Part b, sync sidecar (branch `feat/F0.8b-sync-scale`). Built:** `bin/sync-scale` (`sync/tests/scale_harness.py` + `fake_cloudkit.py`): the real sidecar against a deterministic fake CloudKit zone of 300k assets, opt-in. Fixes: crawl pages overlap the stored frontier and rewind over remote deletions instead of skipping assets; the crawl ends on the last page, not the stale start count; crawl de-duplication is bounded. `changes/zone` is applied in 500-asset steps and 500-row tombstone transactions, checkpoints page tokens, and keeps progress on errors. Bulk writes pace themselves so UI writers aren't starved. The download queue is a heap with priority upgrade, newest-first background order, immediate cancellation and a 100-item resolve window. `catalog_batch` is coalesced (backward compatible, architecture.md §6). The Python migration runner retries the WAL switch, which fixed a 6% `bin/qa pr` flake on master. No schema change and no protocol change for the UI.
- **Part b. Verified** (`bin/sync-scale`, 300k assets, i7-13700F, load 0.5–1.2 during every run; "before" is `master` 6abbf31 through `CHITRA_SYNC_SRC`):

  | Sidecar at 300k | before | after |
  |---|---|---|
  | Crawl: wall / peak RSS growth / `catalog_batch` events | 6.9 s / +29 MB / 1,501 | 5.3 s / +3 MB / 7 |
  | Resume after 4 SIGKILLs with 1% remote churn between runs | 1,312 (seed 7) and 650 (seed 23) of 294,046 assets lost | 0 lost, 0 extra (5 seeds, plus 5% churn) |
  | 80k-record delta: peak RSS growth / UI write wait max / events | +116 MB / 129 ms / 212 | +2 MB / 8 ms / 3 |
  | 150k permanent deletes: UI write wait p99 / max; deletes reported | 329 / 829 ms; 300,000 (double) | 8 / 8 ms; 150,000 |
  | Deleted `CPLMaster` records | 1,000 take 15.6 s and block UI writes for 15.6 s (≈39 min for 150k) | 150k in 29 s, UI write wait max 79 ms |
  | On-screen thumbnails behind a 3,000-item backlog: latency / backlog served first / lookup RPCs | 10.9 s / 2,992 / 2,913 | 85 ms / 207 / 21 |
  | Background order (newest-first pairs) / per-key state left after drain | 0.48 / 5,945 entries | 0.89 (8 workers) / 0 |

  Sidecar write transactions hold the lock for at most 2 ms (crawl), 7 ms (delta) and 12 ms (tombstones). Mass delete takes 10.5 s instead of 5.1 s because of the pacing. `sync/tests/test_sync_scale.py` (15 tests, ~5 s, part of `bin/qa pr`) covers interrupted and SIGKILLed crawls with churn, photos added mid-crawl, large, interrupted and mass-delete deltas, preemption, newest-first order and cancellation. All 16 single-point mutations of the fixes were caught, and 4 tests fail outright against `master` (the other 5 need APIs master lacks). The SIGKILL and deleted-master tests are correctness guards that also pass on `master`. `./bin/qa pr` and `./bin/qa sanitizer` pass. **Open (part b):** a delta that fails before its first record still falls back to the crawl and resets the token, so deletions since then are missed (pre-existing; reconcile with F2.14). Changed assets are looked up again (2,613 RPCs for an 80k delta) because pyicloud's `iter_changes` drops the record bodies. The sidecar has no whole-library thumbnail backfill (only the newest 80 plus what the UI asks for), so that needs a decision. The C++ `SchemaMigrations` WAL switch has the same race as the Python runner.
- **Part c (footprint), branch `feat/F0.8c-footprint`.** **Built:** `memory::tuneAllocator()` fixes glibc's mmap threshold at 64 KiB before any thread starts (freed decoded images had fragmented per-thread arenas, ~147 MB held). The decoded-thumbnail `QCache` budget follows the grid's live tiles × tile size (`Backend::setThumbnailViewport`, about three viewports, 8–128 MiB, old tile sizes dropped). Viewer images get their own 48 MiB cache, emptied on viewer close. A hidden or minimized window drops both and runs `malloc_trim` on the I/O pool. `Theme::colors()` returns a map rebuilt only on palette change. `ThumbnailCap` and the Diagnostics lines cover thumbnail disk use, files and a 300k projection, with optional `cache/thumbnail_cap_gb` in `settings.ini` (unset = unlimited; F0.4 moves it to `config.toml`). The cap keeps newest capture days first, always the newest year, and evicts the oldest down to 90%, off the GUI thread, touching only `tier='thumb'` rows under `thumbs/`. Evicted thumbnails refetch through the unchanged `fetch_assets`; offline they keep the empty tile, with no retry loop. Cache totals are no longer summed on the GUI thread per `asset_ready` (~20 ms at 300k). `ICloudSource` accepts requests while the sidecar starts. The bench probe adds `steady_breakdown` (smaps buckets, malloc arenas, decoded-image bytes) and `after_hidden`.
  **Verified:** 300k A/B, master vs branch, 3 alternating runs each, load 0.5–1.0: steady RSS 549 → 356 MB (anon 494 → 301), startup RSS 357 → 348. Cold start, fling, layout and idle (0.004%, 1 wakeup) are unchanged within noise. Viewer next p50 is +1 ms (15.0 → 16.1). About 247 MB of what remains is per-asset `LightAsset`/row data for F0.8a. Real iCloud thumbnails average 100 KB (10.5k-file sample), so **~30 GB at 300k**, not Q14's 6–12 GB. Regression tests for eviction order, cap, refetch, offline placeholder, theme cache, viewport budget and allocator each fail under an injected fault. `bin/qa pr`, `sanitizer` and `release` pass. Diagnostics screenshots inspected in dark, light, Danish and RTL.
  **Not done:** `QtNetwork` can't be dropped. On this Qt build `libQt6Qml` and `libQt6Quick` themselves need `libQt6Network`, so a Network-free Qt Quick program still maps curl, krb5 and libproxy (~2.3 MB RSS, startup modules unchanged at 29 Qt + 68 system). The F0.1 finding above was wrong. The Debug 300k `--require-watchdog` run shows 6 stalls of ~140 ms in `layout` (`PhotoRowModel::setColumns`, F0.8a), the same as on master. At 1k it's 0 stalls.

---

### P1 — "I can live in it" (table stakes)

#### F1.1 Viewer: zoom & pan — **M** `[ ]`
- Fit, 100% (`1`), zoom in/out (`+`/`-`, `Ctrl+scroll`, touchpad pinch), double-click to toggle fit and 100%, and drag or arrow keys to pan while zoomed.
- At zoom levels above display resolution, fetch the original (or a full-resolution derivative) progressively and keep the display image visible underneath.
- Large images (> 50 MP, such as 48 MP ProRAW) use tiled decoding so RAM stays bounded.

#### F1.2 Viewer: neighbor prefetch & instant stepping — **S** `[ ]`
- Prefetch display images for ±2 neighbors in the current sort order, then cancel when the user jumps away. Hold the step latency budget (≤ 50 ms).

#### F1.3 Video & Live Photo playback (in-app) — **M** `[ ]` ✅ Q4
- iCloud videos play inside the viewer with play/pause (`Space`), seek (`←`/`→` while playing, or `,`/`.` frame step), mute (`M`), and loop for short clips. Live Photos play their motion clip on press-and-hold or `Shift+Space`.
- **No hand-off to an external player** (owner decision). Uses Qt Multimedia (FFmpeg backend), which becomes a package dependency. It's loaded only via `Loader` when a video or Live Photo is opened and unloaded on viewer close, so startup and idle cost stay at zero (verify with `bin/bench --startup-modules`).
- The sidecar downloads the video derivative into the Tier 2 cache, and playback starts before the download completes where possible.
- Covers the iPhone video types: HEVC/H.264, slo-mo and time-lapse (played as rendered by iCloud).
- Grid hover-scrub preview is **out of scope** (too costly).

#### F1.4 Info panel (metadata drawer) — **S/M** `[ ]`
- `I` toggles a right-side drawer showing date/time with timezone, filename, dimensions, file size, camera, lens, aperture/shutter/ISO/focal length, duration (video), Personal or Shared Library, album membership, caption, and GPS coordinates (with a copy action).
- Read what CloudKit provides without downloading the original. Read camera EXIF from the original only when it's already cached (always true in Download Originals mode). Cache the parsed fields in an `asset_meta` table so the second open is instant and search (F1.7) can use them.

#### F1.5 Justified (aspect-ratio) grid + grid zoom levels — **M** `[ ]`
- A second layout mode in `PhotoRowModel`: justified rows that keep each photo's aspect ratio. Toggle with `G`; the choice persists.
- Grid density zoom with `Ctrl+=`/`Ctrl+-` and `Ctrl+scroll`: 3–4 sizes, including a dense "year overview" size.
- Row recompute for 300k assets stays ≤ 10 ms on resize. Precompute and cache the row breaks per width bucket.

#### F1.6 Grouping & sort options — **S** `[ ]`
- Group by day, month or year. Sort by capture date (default) or date added to iCloud. "Date added" makes it easy to find photos that were just saved or shared to you but taken long ago.

#### F1.7 Search — **M/L** `[ ]`
- `/` focuses a single search field with a tokenized query language plus chips:
  - free text matching filename, caption and album name;
  - `2023`, `jun 2021`, `2021-06-01..2021-06-30`;
  - `is:video` `is:live` `is:fav` `is:screenshot` `is:selfie` `is:portrait` `is:raw` `is:edited` `is:hidden`;
  - `in:<album>`, `camera:<model>` (where known), `library:personal|shared`.
- Backed by indexed SQL plus in-RAM filtering of the `LightAsset` list. Budget: ≤ 50 ms per keystroke at 300k.
- Results render in the same grid component (no second grid implementation).
- Intelligent search (people, places, things) is **not** part of this item; it belongs to the Intelligence release.

#### F1.8 Media Types & Utilities (sidebar) — **S/M** `[ ]`
- Match the Media Types section of Photos on a Mac: Videos, Selfies, Live Photos, Portrait, Panoramas, Time-lapse, Slo-mo, Bursts, Screenshots, Screen Recordings, Animated, RAW and Spatial. Hide empty ones.
- Utilities: Recently Saved/Added, Hidden (F2.3), Recently Deleted (F2.4), Duplicates (F2.9).
- Built from CloudKit's asset subtype fields. **Verify which subtypes the web API exposes** and drop any it doesn't; don't guess with heuristics.
- Users can save any search as a pinned collection, stored in `config.toml` (Q6).

#### F1.10 Right-click context menu + selection action bar — **S** `[ ]`
- **Right-click** on a tile or in the viewer opens a context menu: Open with…, Copy, Export…, Set as wallpaper, Favorite (P2), Hide (P2), Add to album (P4), Delete (P2). The `Menu` key or `Shift+F10` opens it from the keyboard.
- With one or more photos selected, a compact action bar shows the same actions. Both are built from one action list, and actions are disabled based on capabilities (F0.6).

#### F1.11 Export presets & privacy — **S/M** `[ ]`
- Presets: Original (unmodified), Current (with edits), Full-quality JPEG, Web (2048 px long edge, q85) and Small (1024 px). Each has an optional **strip location** / **strip all metadata** toggle. Custom presets live in the TOML.
- HEIC→JPEG conversion on export, so you can send a photo to anyone.
- Filename template (`{date}_{seq}`, `{original}`) for batch exports.

#### F1.12 Open with… / Set as Omarchy wallpaper — **S** `[ ]`
- "Open with" uses `xdg-desktop-portal` OpenURI or the app-chooser portal (falling back to `gio`/`xdg-open`). It downloads the image first if it isn't cached, then hands over a temporary file. Remember the last-used app per action (for example GIMP, darktable).
- "Set as wallpaper" (`W`, with confirmation) integrates with Omarchy's background mechanism. **The agent must verify the current Omarchy background command and directory layout** (use the `omarchy` skill) instead of hard-coding paths.

#### F1.13 CLI for scripting — **S** `[ ]`
- `chitra latest [-n 5] [--copy | --export <dir>]` grabs your newest iPhone photos, for example from a Hyprland keybind. Also `chitra search "<query>" [--json]`, `chitra export <query> --preset web --to <dir>`, and later `chitra upload <files>` (F3.7).
- The CLI reads the catalog read-only and talks to a running instance over D-Bus when it needs the sidecar.

#### F1.16 iCloud format coverage — **S/M** `[ ]`
- Make sure every type an iPhone puts into iCloud displays and exports correctly: HEIC/HEIF, JPEG, PNG (screenshots), animated GIF, ProRAW DNG (view the JPEG derivative and export the DNG), Portrait (show the rendered version), Spatial photos (show the 2D version), Live Photos and the F1.3 video types.
- Files saved to iCloud from elsewhere (for example WebP or PDFs saved from Safari) display if possible, and otherwise show a clean placeholder with Export still working.

#### F1.17 Keyboard & accessibility polish — **S** `[ ]`
- `g g`/`G` (top/bottom), `[`/`]` (prev/next month), `Ctrl+A` (select all in view), `F` (favorite, P2), `Del` (delete, P2), and `Ctrl+Z` to undo the last favorite, hide or delete.
- Shortcuts are configurable via TOML. Focus rings meet contrast requirements, and screen-reader names are set on tiles and buttons.

#### F1.18 Slideshow — **S** `[ ]`
- `Shift+S` starts a fullscreen slideshow of the current view, search or album, with a configurable interval and a simple crossfade. It inhibits idle via the portal while running and has no music or Ken Burns effects.

#### F1.19 Library switcher: Both / Personal / Shared — **S** `[ ]`
- Like Photos on a Mac: show both libraries (default), only the Personal Library, or only the iCloud Shared Library. v0.1 already syncs both (`PrimarySync` + `SharedSync-*`).
- Optional small badge on tiles that are in the Shared Library. Applies to every view, search and collection.

---

### P2 — Photos-on-Mac parity (organize & keep)

#### F2.1 iCloud albums (read) — **M** `[ ]`
- `CPLAlbum` + `CPLContainerRelation` sync into `albums` and `album_assets` tables (folders supported), shown as a "My Albums" sidebar tree with cover thumbnails. Album changes from other devices arrive through the normal incremental sync.

#### F2.3 Favorites & hide, synced with iCloud — **M** `[ ]` ✅ Q1
- `F` toggles favorite. Hide gets a shortcut that doesn't collide with `H J K L` navigation (for example `Ctrl+H`), and is also in the right-click menu.
- Writes go to the `CPLAsset` record through a new sidecar command (for example `set_flags {asset_ids, favorite?, hidden?}`). The UI updates optimistically and rolls back with an error toast on failure. On a CloudKit record-change conflict, refetch and retry once. The next `changes/zone` sync must agree with the local state, so flags never flicker.
- Hidden items are excluded from every view except the Hidden collection. Opening Hidden can optionally require the system login password via polkit, which is off by default (Q10); no custom password.
- **Kill switch:** an `icloud.writes = true|false` config option, plus the `canFavorite`/`canHide` capabilities (F0.6). If Apple's API breaks, a release can flip the default or the sidecar can refuse writes, and the UI hides the actions cleanly.
- This item builds the shared iCloud write path (command, optimistic update, rollback, conflict retry, tests with a mocked CloudKit `records/modify`). F2.4 and F3.7 reuse it.

#### F2.4 Delete & Recently Deleted, synced with iCloud — **M** `[ ]` ✅ Q1
- `Del` deletes the focused photo or selection, with a 5-second undo toast and a confirmation above N items. The photo moves to iCloud's **Recently Deleted**, and the iPhone sees the change.
- **Photos deleted on other devices** show up in Chitra's Recently Deleted after the next sync, with their thumbnails still visible.
- Recently Deleted (in Utilities) shows days remaining and offers **Restore**, which also syncs to iCloud.
- When iCloud permanently removes an item (after about 30 days, or when it's emptied on another device), Chitra removes its catalog row and every cached file for it.
- Chitra never deletes permanently itself; emptying Recently Deleted happens from an Apple device or icloud.com.
- **Verify** how the web API represents Recently Deleted and permanent removal, and record the findings in `architecture.md`.

#### F2.14 Sync safety guards — **M** `[ ]`
**Why:** The §1a promise is that local data survives anything except a real iCloud deletion. A sync bug or API change that reports every photo as deleted must not destroy a Download Originals library.
- **Mass-delete guard:** if a single sync would mark more than max(500, 5%) of the library as deleted or permanently removed, stop applying deletions and show a banner: "iCloud reports N deletions. Review / Apply / Ignore for now".
- Signing out, expired sessions, auth failures, a missing zone or an expired sync token **never** delete catalog rows or cached files. A forced full re-crawl reconciles against existing data instead of starting from empty.
- Removing a library from a machine is only possible through an explicit "Remove library from this machine" action in Preferences, with a confirmation that shows the size.
- Tests simulate each failure mode and check that nothing is lost.

#### F2.6 Storage modes: Optimize Storage / Download Originals — **M** `[ ]` ✅ Q16
- A per-machine setting in Preferences:
  - **Optimize Storage** (default, current behavior): thumbnails are kept, and display images and originals go into the bounded LRU cache.
  - **Download Originals:** every original (plus edited and Live Photo video versions) is downloaded and never evicted. Default location is `~/.local/share/chitra/originals/` (never `~/.cache`), and the user can choose another, such as an external disk. If the chosen location isn't mounted, Chitra falls back to Optimize Storage behavior, says so, and never treats the missing files as deleted (Q16).
- Shows the required disk space before starting, and stops with a clear message when the disk is nearly full.
- Downloads are resumable and newest-first. They run while Chitra is open and always yield to on-screen requests. An optional `chitra download` CLI lets a user run them from a systemd timer, so there's no resident daemon.
- Status bar progress ("Downloading originals: 12,340 / 60,112").
- Supersedes the earlier "local mirror" idea.

#### F2.13 Export Library (escape hatch) — **M** `[ ]`
**Why:** If Apple cuts off web access, your photos should leave Chitra as plain, well-organized files.
- Exports the whole library, an album or a date range to a folder as plain files (`YYYY/YYYY-MM-DD/<original name>`), with edited versions next to the originals. A JSON sidecar per photo keeps iCloud metadata (favorite, hidden, albums, caption, location, Personal or Shared).
- Works fully offline from local data (complete in Download Originals mode). Re-running it exports only new items, and it never deletes anything from the destination.
- Also available as `chitra export-library <dir>`.

#### F2.7 Keep downloaded (Optimize Storage only) — **S** `[ ]`
- Pin an album or selection so its display images or originals are kept out of LRU eviction, for travel or offline use. The cache UI shows pinned size.

#### F2.8 Burst stacks — **S/M** `[ ]`
- Bursts collapse into one tile with a count badge; `E` expands them. Uses iCloud's burst IDs.

#### F2.9 Duplicates — **M** `[ ]`
- Exact duplicates come from iCloud master checksums. Near-duplicates come from perceptual hashes of thumbnails, computed in a background worker.
- A review UI shows each group side by side, suggests which copy to keep (highest resolution, has edits, is favorite), and deletes the rest through F2.4, so the result syncs to the iPhone.

#### F2.10 Library health & storage report — **S** `[ ]`
- Extend the Diagnostics dialog (`D`) into a Library page: counts by type and library, disk usage per tier, Download Originals progress, largest videos, photos missing thumbnails, sync errors, and pending writes and uploads. Every row is actionable.

---

### P3 — Adding photos (low priority)

#### F3.7 Upload to iCloud Photos — **M/L** `[ ]` ✅ Q1
- Three entry points: drag files onto the Chitra window, run `chitra upload <files…>`, or choose **"Add to iCloud Photos"** in the file manager. For the last one, ship a separate hidden desktop entry (`NoDisplay=true`, image and video MIME types) so Chitra appears in the file manager's "Open with" list **without becoming the default image viewer**.
- Uploads go into the Personal Library and keep the original bytes and metadata. Files that already exist in iCloud (same checksum) are skipped.
- Uploads go through a persistent, resumable queue in the sidecar, with progress in the status bar. They reuse the F2.3 write path and kill switch (`canUpload`), and uploaded photos show up in the timeline after the next sync.
- **Verify** the web upload path (`pyicloud`'s upload support or the endpoint icloud.com uses) with a live probe before building the UI, and record the findings in `architecture.md`.

---

### P4 — Delight

#### F4.1 "On this day" — **S** `[ ]`
- A single cheap SQL query shows a dismissible strip at the top of the library ("3 years ago today"), with no generated videos or music.

#### F4.7 Shared albums (iCloud Shared Albums) — **M** `[ ]`
- Read-only view of Shared Albums you own or subscribe to. This uses a different Apple backend from the main library, so it costs extra work.

#### F4.9 Album editing, synced with iCloud — **M** `[ ]` ✅ Q15
- Create, rename and delete albums, and add or remove photos ("Add to album" in the right-click menu). Reuses the F2.3 write path and kill switch.
- **Don't start until F2.3 and F2.4 have been in daily use for a few weeks without write-path bugs** (owner decision).

---

### Future: Intelligence release (I-series) — **XL**, needs its own design doc

> **Decision (Q9):** intelligent search is wanted and will ship as **one dedicated, major release**, not piecemeal. The goal is Google Photos-class search: people (faces), places, things and scenes, text in photos, and combinations ("Mom at the beach in 2019").
> **Agents must not start this work** until the owner approves a design doc at `docs/intelligence.md`. That doc should cover:
> - model choices and sizes, and the out-of-process indexing sidecar;
> - scheduling (idle and on AC power) and storage for embeddings, at 300k assets;
> - privacy (fully on-device) and how all of it meets §2 (zero cost when not indexing, no change to startup);
> - **how it fits the "no Chitra-only data" rule.** Search indexes are caches and fine, but **names you give to people** would exist only in Chitra unless iCloud's web API exposes Apple's People data. The design must say whether to read Apple's data, accept this one exception, or leave people unnamed.

Inputs to that design:
- **F4.2 Places:** offline reverse geocoding (for example GeoNames cities500, a few MB, loaded only when needed), a Places browser (country → city) and `place:` search.
- **F4.3 Map view:** a clustered photo map, lazy-loaded. Network map tiles are off by default, with a configurable tile server (Q7).
- **F4.4 Things & scenes:** CLIP-class embeddings computed from thumbnails, for free-text queries like "dog on a beach".
- **F4.5 People:** face detection and clustering, a naming UI, and `person:` search.
- **F4.8 Text in photos (OCR):** search signs, receipts and screenshots by the words in them.

---

## 6. Parked & dropped

**Parked** items may come back later and need an owner decision first. **Dropped** items won't be built. Agents must build neither.

| ID | Item | Status | Reason |
|---|---|---|---|
| — | **Local folder support** (browsing, watching, multiple roots) | Parked | Chitra is an iCloud client for now. Local folders need their own design: identity, metadata storage, deletes. Existing code is kept behind a flag (F0.7) |
| F1.14 | Screenshots / XDG Pictures as a source | Parked | Depends on local folder support |
| F1.15 | Multiple local folders, recursive & watched | Parked | Depends on local folder support |
| F2.2 | Ratings, tags and Chitra-only albums | Parked (local only) | iCloud has no ratings or tags, and there's no Chitra-only data for iCloud photos. Might return as a **local-folders-only** feature |
| F2.11 | Date/time & location fixes | Parked | Planned for local files only; for iCloud it would need write-back that hasn't been approved |
| F3.6 | Cross-source dedup | Parked | Only matters with more than one source |
| F3.9 | Google Photos sync | Parked | **Blocker:** since March 2025 Google's Photos Library API only exposes media the app uploaded itself, and the Picker API only handles one-off selections. Revisit if Google's policy changes |
| F3.2–F3.5, F3.8 | Immich, rclone clouds, Takeout import, WebDAV, Android | Parked | Not wanted for now |
| F4.6 | Light editing (rotate, crop) | Parked | Edits must sync to iCloud, which would mean writing Apple's edit format through an unofficial API. Not feasible now. Use Open with… |
| F1.9 | Chitra as the system image viewer | **Dropped** | Owner decision (Q8): `imv` or another viewer stays the default |
| F2.5 | Import from cameras, SD cards and phones | **Dropped** | No non-iPhone photos; the iPhone syncs through iCloud. Getting files in is handled by upload (F3.7) |
| F3.1 | Unified multi-source timeline | **Dropped** | Replaced by the library switcher (F1.19) |

---

## 7. Explicit non-goals (to prevent bloat)

These are **out of scope**. Agents should push back if asked to build them without the owner explicitly overriding this list.
- Chitra-only metadata for iCloud photos (albums, tags, ratings, captions or edits that don't sync to iCloud).
- Being the system's default image viewer.
- A photo editor of any kind, including a RAW development pipeline. Use Open with….
- Social features, comments, likes, or a web UI or server mode.
- A resident background daemon or periodic polling; sync happens on focus, on explicit action, or through a user-scheduled CLI.
- Generated movies, music slideshows, or generative AI edits.
- Electron, WebView or a browser engine anywhere in the process.
- Syncing anything between Chitra machines other than through iCloud.
- Printing services and photo-book ordering.

---

## 8. Open questions for the owner

Answered questions keep their decision text so agents can see why the backlog changed.

**Q1. Write-back to iCloud?** ✅ **Decided:** Yes, for **favorite, hide, delete (to Recently Deleted, with restore) and upload**. If Apple's API breaks, disable it in a release or fix forward. All writes go behind the `icloud.writes` switch and capability flags. Album editing is a separate question (Q15).

**Q2. Which clouds?** ✅ **Decided:** iCloud only. Google Photos was of interest but is blocked by Google's API policy (parked as F3.9). No rclone, Takeout or Immich.

**Q3. Where do Chitra-only albums, tags and ratings live?** ✅ **Decided:** Nowhere. There's no Chitra-only data for iCloud photos (§1a rule 2). Ratings and tags might return later as a feature for local folders only (F2.2, parked).

**Q4. Video playback?** ✅ **Decided:** In-app for videos and Live Photos, with no external player (F1.3).

**Q5. Library model?** ✅ **Decided:** iCloud is the home, and local data is a cache, like Photos on a Mac. This was the owner leaning towards A or C, combined as follows: model A, plus C's survival benefit through a **Download Originals** storage mode (F2.6), **sync safety guards** (F2.14) and **Export Library** (F2.13), with no separate backup folder. Deletes follow iCloud into Recently Deleted. Multiple machines are independent iCloud clients. Scale target is 300k+. Full rules are in §1a.

**Q6. How should saved searches and export presets be stored?** ✅
*Recommendation:* In `config.toml`. They're settings rather than photo metadata, so they don't conflict with the "everything in iCloud" rule, and the dotfile carries them between machines.
✅ **Decided (2026-12-09):** Recommendation accepted.

**Q7. Is it OK for the map view to fetch map tiles from the network?** ✅ (Part of the Intelligence release design.)
*Recommendation:* Yes, but off by default with a configurable tile server. The offline Places browser covers most needs without any network calls.
✅ **Decided (2026-12-09):** Recommendation accepted.

**Q8. Should Chitra be the system image viewer?** ✅ **Decided:** No. F1.9 is dropped. Upload from the file manager uses a hidden "Add to iCloud Photos" entry that never becomes the default (F3.7).

**Q9. Local intelligence?** ✅ **Decided:** One big future release with Google Photos-class search. Design doc first.

**Q10. Lock for the Hidden collection?** ✅
*Recommendation:* An optional lock via a polkit or system auth prompt instead of a custom password, matching how Photos on a Mac locks Hidden behind your login password.
✅ **Decided (2026-12-09):** Recommendation accepted.

**Q11. Editing?** ✅ **Resolved by Q3:** edits would have to sync to iCloud, which isn't feasible, so editing is parked (F4.6).

**Q12. Scale target?** ✅ **Decided:** 300k+ assets. The bench and all budgets use 300k.

**Q13. Positioning?** ✅ **Decided:** "iCloud Photos for Linux".

**Q14. Thumbnail disk use at 300k.** ✅ v0.1 keeps every grid thumbnail on disk permanently, which is roughly 1–2 GB per 50k photos, so about **6–12 GB at 300k** (F0.8 will measure the real number; F0.8c measured ~100 KB per real thumbnail, so **~5 GB per 50k and ~30 GB at 300k**). Options:
- **(a)** keep all thumbnails permanently, so scrolling is always instant, even offline;
- **(b)** cap thumbnail disk use, keeping recent years permanently and re-downloading older ones as you scroll to them.
*Recommendation:* **(a) by default** (instant scrolling is the product), with an optional cap in Preferences for small disks.
✅ **Decided (2026-12-09):** Recommendation accepted.

**Q15. Album editing synced with iCloud (create, rename, delete, add/remove photos)?** ✅ Photos on a Mac does this, and it fits the "everything in iCloud" rule, but it's another write path through the unofficial API.
*Recommendation:* Yes, after F2.3 and F2.4 have run reliably for a few weeks.
✅ **Decided (2026-12-09):** Recommendation accepted.

**Q16. Where should Download Originals store files?** ✅
*Recommendation:* Default to `~/.local/share/chitra/originals/`, not `~/.cache`, because cache cleaners may wipe `~/.cache` and these files are your safety copy. You can pick another location, such as an external disk. If that location isn't mounted, Chitra keeps working in Optimize Storage behavior and says so, and never treats the missing files as deleted.
✅ **Decided (2026-12-09):** Recommendation accepted.

**Q17. Should Chitra download every thumbnail in the background?** ❓ Raised by F0.8b. Today the sidecar fetches thumbnails for the newest 80 photos plus whatever is on screen, so older years show placeholders when offline until visited. A whole-library backfill makes offline scrolling complete but costs ~5 GB per 50k photos (~30 GB at 300k, measured by F0.8c) and must respect the optional thumbnail cap (Q14).
*Recommendation:* Backfill newest-first in the background while Chitra is open and on AC power, stopping at the cap if one is set. Revisit Q14's "keep everything by default" given the measured ~30 GB.
Decision: _____

---

## 9. Suggested sequencing for the next ~10 weeks

1. **Week 1–2:** F0.1 → F0.3 → F0.2 → F0.7 → F0.6 → F0.5 → F0.4 → F0.8
2. **Week 3–4:** F1.1, F1.2, F1.3, F1.4, F1.5, F1.10, F1.19 (the daily-driver viewer)
3. **Week 5–6:** F1.7, F1.8, F1.11, F1.12, F1.16, F1.6
4. **Week 7–8:** F2.14 → F2.3 → F2.4 (sync safety first, then the iCloud write path), F2.1
5. **Week 9–10:** F2.6, F2.13, F2.10, F2.7, F2.9, F2.8

**After that:** F3.7 upload, then P4. Small leftovers (F1.13, F1.17, F1.18, F4.1) are good filler between larger items. The Intelligence release is scheduled separately once its design doc is approved.
