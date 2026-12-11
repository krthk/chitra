# Sync Status Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Keep the app name readable and make sync state, recovery and pause actions clear and directly accessible.

**Architecture:** A focused SyncStatus QML component owns header presentation and the details/callout layout. It reads existing backend state and invokes existing pause/retry/auth flows; Main retains dialogs and the hidden-sidebar auth fallback. A small Canvas glyph component uses QtQuick already loaded by the app.

**Tech Stack:** C++17 / Qt Quick 6, existing Qt window-input tests and mocked Python sidecar.

**Spec:** docs/superpowers/specs/2026-12-11-sync-status-design.md

## Global Constraints

- Sidebar width 220px; status target >=32px, glyph 19px.
- No new dependencies or modules; no sync-protocol changes or polling.
- Theme foreground for explanatory text, neutral paused color, warning only for attention.
- All new strings translated in en.json and da.json; RTL safe.
- PR #103 pause persistence, checkpoint stops and quick resume remain intact.

## Review Focus

- Paused + expired/offline must retain pause after reconnect; window shortcut checks.
- Long Danish action labels and 720px windows must fit; geometry matrix.
- The same UI in RTL must keep the icon fixed at its trailing edge; geometry matrix.
- Progress changes must not announce or repaint whole state continuously; core-state-only announce binding.
- Popup keyboard focus must not swallow direct actions; real Escape/Tab/Enter tests.

### Task 1: Sync header, details and recovery

**Files:**
- Create: src/SyncStatus.qml, src/SyncIcon.qml
- Modify: src/Main.qml, src/resources.qrc, src/i18n/en.json, src/i18n/da.json
- Test: tests/qa_ui_tests.cpp, tests/journeys.json
- Document: README.md, docs/product.md, .agents/skills/chitra-qa/checklists/change-risk.md

**Interfaces:**
- Consumes existing backend authState/authHint/syncPhase/syncPaused/syncBusy/syncSynced/syncTotal and toggleSyncPaused()/retryAuth().
- Produces SyncStatus coreState/statusText presentation and authenticationRequested() signal for Main's existing dialog routing; SyncIcon kind/color/animate properties.

- [x] Add `syncHeaderNeverOverlapsBrand` with real layout/pixel bounds and observe the original overlap failure.
- [x] Add `syncStatusActionsAndDetails` through a mock protocol boundary for each core/combined state, direct actions, keyboard, screenshots and icon pixels.
- [x] Implement the component and glyphs, replace the header and keep a hidden-sidebar recovery fallback.
- [x] Run focused UI tests and existing pause backend/sidecar regressions; fix failures at the lowest layer.
- [x] Update translations, user docs, owner decision, journey coverage and the missing header-layout risk check.
- [ ] Run `bin/test`, pinned `bin/qa --container release` (includes pr), and prepare the synthetic native preview; inspect <=3 screenshot composites.
- [x] Obtain a fresh whole-branch code review and fix important findings with regressions.
- [ ] Commit all feature tests/docs; push the branch, open a screenshot-backed PR and watch CI checks.

Expected: focused and full suites pass; release scorecard passes; no unresolved important review findings; clean committed branch with open PR and green CI.
