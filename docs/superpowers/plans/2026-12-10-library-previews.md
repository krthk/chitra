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
returns the saved JPEG path or empty on decode/write failure. Preview bytes do not
participate in either existing budget.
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
- [ ] Measure JPEG sizes on synthetic patterns; document nonrepresentative limits.
- [ ] Full suite, release matrix (includes pr), pinned sanitizer, sync-scale,
  startup modules/bench evidence. Investigate failures at the lowest tier.
- [ ] Fresh whole-branch review; fix important findings and repeat affected checks.
- [ ] Record commands, scorecards, screenshots and remaining gaps; commit, push,
  open PR for #105 and watch CI. Do not merge or install.

## Evidence

Pending implementation. The owner explicitly authorized implementation of the
recommendation; the documents record that authorization, without another approval
round. Execute inline and obtain a fresh whole-branch review before delivery.
