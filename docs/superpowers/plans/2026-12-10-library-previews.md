# Library Previews Implementation Plan

> **For agentic workers:** Use superpowers:executing-plans to implement this plan task-by-task.

**Goal:** Keep the library recognizable while larger thumbnails download.
**Architecture:** Retain a derived JPEG preview tier, display it below the normal
thumbnail, and prepare missing previews in bounded batches through existing
sidecar requests. Qt owns decoding; the sidecar retains all network/auth work.
**Tech Stack:** Existing C++17, Qt 6, SQLite WAL, Python sidecar; no new dependency.
**Spec:** `docs/superpowers/specs/2026-12-10-library-previews-design.md`.

## Global Constraints

- Maximum preview edge 192 px; JPEG quality 60; at most 16 preparation requests.
- All new image/file/database work stays off the GUI thread.
- No personal storage or real account access; no persistent decoded preview array.
- Existing settings, cache key identity, bounded pools and download priorities.
- No schema change: cache_entries.tier is unconstrained text.

## Review Focus

- Shared checksum/asset identities and edits must never show another photo.
- Cancelled visible requests must not stall a preparation batch indefinitely.
- Missing/corrupt pixels must not become successful cached previews.
- Hiding, pause, auth loss and destruction must stop additional background work.
- Preview generation must precede thumbnail eviction without writing under a held
  SQLite eviction transaction or removing originals.

### Task 1: Retained preview cache and safe thumbnail eviction

**Files:** `src/types.h`, `src/cachemanager.{h,cpp}`, `src/thumbnailcap.cpp`,
`sync/src/chitra_sync/db.py`, `tests/chitra_tests.cpp`.
**Interfaces:** `CacheTier::Preview`; `CacheManager::ensurePreview(key, path)`
returns the saved JPEG path or empty on decode/write failure. Preview and working
copy bytes count toward the unified cache limit and reserve space before larger
thumbnail/original budgets are assigned.
- [x] Add failing size/color/orientation/corruption and eviction regression tests.
- [x] Implement preview generation with aspect-fit bounded decode and atomic save.
- [x] Preserve referenced decodable victim previews before eviction transactions.
- [x] Run focused cache/cap tests and commit.

### Task 2: Bounded whole-library preparation

**Files:** new `src/previewpreparation.{h,cpp}`; `src/backend.{h,cpp}`;
`src/syncbridge.{h,cpp}`; `sync/src/chitra_sync/server.py`; `tests/chitra_tests.cpp`.
**Interfaces:** `PreviewPreparation` emits `thumbnailsNeeded(sourceId, ids)`;
accepts `setEnabled(bool)`, `refresh()`, `assetReady`, `assetFailed` and cancellation.
One worker and at most 16 pending requests. Existing fetch_assets normal priority with transient preview_source tier.
- [x] Test more than one batch, cached reuse, failure/cancel, source filtering,
  suspension and restart; observe failure before implementation.
- [x] Implement indexed rowid pagination, own worker DB connection and bounded state.
- [x] Connect auth, sync completion, pause, visibility and source cancellation.
- [x] Run focused preparation/protocol tests and commit.

### Task 3: Preview pixels while normal thumbnails arrive

**Files:** `src/thumbimageprovider.cpp`, `src/Main.qml`, `tests/qa_ui_tests.cpp`.
**Interfaces:** `image://chitra/preview/<compositeKey>` is local-only and shares
the existing byte-bounded thumbnail memory cache. Normal thumbnail path is unchanged.
- [x] Add UI tests for preview pixels during delayed/offline full image loads,
  correct sharp arrival and recycled identity; establish RED.
- [x] Add the local preview request path and conditional underlay; retain cues only
  when neither image exists. No new user-facing string or control.
- [x] Run QML lint and focused UI checks; prepare optional owner preview.

### Task 4: Verification and delivery

**Files:** README, architecture, product decisions, QA evidence in this plan.
- [x] Measure JPEG sizes on synthetic patterns; document nonrepresentative limits.
- [ ] Full suite, release matrix (includes pr), pinned sanitizer, sync-scale,
  startup modules/bench evidence. Investigate failures at the lowest tier.
- [x] Fresh whole-branch review; fix important findings and repeat affected checks.
- [ ] Record commands, scorecards, screenshots and remaining gaps; commit, push,
  open PR for #105 and watch CI. Do not merge or install.

## Evidence

### Approved performance correction

The owner approved the 180ms grace period. Reuse the existing loading timer and
placeholder loaders so cached tiles avoid both preview images and preview SQL.
The delay also applies when animations are suppressed and after download errors.

| Outcome | Fixture/state | Automated check | Additional evidence |
|---|---|---|---|
| Cached grid and compressed heroes avoid preview objects | Known green cached assets | `cachedThumbnailsDoNotInstantiatePreviews`, correct asset pixels | 300k base/head object and SQL counts |
| Preview appears after a sustained miss without restarting sharp work | Held download, dark/light | Existing delayed preview pixel tests; delayed flag and stable request URL | Synthetic waiting/ready screenshots |
| Offline/corrupt paths retain pixels and recover | Missing/corrupt sharp file, saved blue preview | Existing offline, corrupt/recovery and Years tests | Pinned release and sanitizer |
| No added work on cached browsing | Fixed 300k workload | Corrected benchmark, unchanged startup modules and idle budgets | CI timing gate; host timing advisory |

### Earlier verification and diagnosed failures

The original implementation passed functional checks but was held back by the
performance findings below. The approved grace-period correction is now under
verification; these earlier failures remain recorded rather than erased.

| Check | Result | Evidence |
|---|---|---|
| Full host suite after review | PASS, 7/7 suites | `build/test-after-review.log` |
| Final app-source pinned release matrix, including PR checks | PASS at clean `4fe851d` | `build/qa/20261211T095522.201527Z-release/scorecard.md` |
| Final app-source pinned ASan/UBSan | PASS at clean `4fe851d` | `build/qa/20261211T095744.463576Z-sanitizer/scorecard.md` |
| 300k sidecar scale workload | PASS, crawl/resume/delta/mass-delete/backfill | `build/preview-sync-scale.json` |
| Fresh branch review | Three Important findings fixed with RED/GREEN regressions | `/tmp/chitra-preview-review-red.log`, `/tmp/chitra-preview-review-green.log` |
| Synthetic visual review | PASS: exactly three crops reviewed, dark/light waiting and dark sharp arrival | Final release directory: `review-dark-waiting.png`, `review-light-waiting.png`, `review-dark-ready.png` |
| First pinned benchmark | FAIL: base stopped at 2,000/297,513 rows before instrumentation | `build/qa/20261211T100230.813379Z-bench/scorecard.md` |
| Focused benchmark scheduler correction | PASS: same base and 300k fixture completed in 10s with fair scheduling; runner regression RED then GREEN, 55 tests | `build/preview-callgrind-fair.log`, `build/preview-bench-scheduler-{red,green}.log` |
| Corrected pinned benchmark | FAIL: extra object/SQL work and binary growth; source-stability also failed when diagnostic font-cache files were removed during the run | `build/qa/20261211T132114.130553Z-bench/scorecard.md` |

The corrected comparison measured browsing objects 21,949 → 25,725 (+17.2%) and
browsing SQL 7,100 → 18,066 (+154.5%). Layout SQL increased 538 → 1,483 (+175.7%).
The extra preview Image is instantiated and queried while cached sharp images
are still loading. Startup modules stayed 29 Qt / 68 system; idle CPU was
0.003% unfocused and 0.001% hidden. Median first grid was 178 → 170ms; steady RSS
168 → 170MiB (+1.1%). The loaded ELF grew 67,756 bytes (+0.6%); on-disk executable
growth was 78,688 bytes, with no new dependencies. Host timing is advisory and
does not excuse the deterministic work-count failures.

Per the performance guardrail, the owner was asked to choose a 180ms grace period
before instantiating the preview layer, or a redesigned request path preserving
immediate previews without duplicate work. The owner approved the grace period;
the correction reuses existing cue loaders and the existing grid loading timer.

At 192×144, synthetic gradient/checker/noise JPEGs were 1,895/10,863/5,273 bytes.
These establish encoding behavior, not real-photo quality or a library average.
The independent review fixed timer starvation, a shared-fingerprint race, and
acceptance of truncated JPEG headers. Missing/corrupt preview-row recovery and
notification churn also gained regressions.

Optional native preview offered: `build/qa/try-wou4sg15/launch`, copied clean build
`f48f331`, 25k primary synthetic assets plus shared items (27,700 saved previews),
with old full thumbnails removed. Trial pending; this snapshot precedes the final
request-stability and independent-writer fixes. No personal app was installed.

NOT_RUN: native Wayland/GPU, screen-reader use, live Apple/CDN timing, real-library
preview quality/storage mean. All automated network boundaries were mocked and
all catalogs synthetic. No real-account access, root operation, installation,
publication or merge occurred.
