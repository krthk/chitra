---
name: chitra-qa
description: Use when planning, implementing, reviewing, or verifying Chitra desktop application features, bug fixes, refactors, or releases.
---

# Chitra QA

Use the existing Qt/Python test suites for repeatable checks. Use exploration to
find additional failures, then preserve confirmed bugs as executable regressions.

## During planning

Read [change-risk routing](checklists/change-risk.md). For each changed behavior,
name a user-observable outcome, the state/fixture that exercises it, the automated
check, and any desktop/live evidence required. Identify failure/recovery paths.
Reuse the existing harness before adding an automation framework or test API.

## During implementation

- Add tests at the lowest useful layer: model/database/sidecar first, real QML
  interaction for input, layout or focus behavior. Test helpers stay in tests.
- UI tests send window-level events. Find controls by stable identity; ensure
  delegates exist and are inside the viewport. Directly invoking a handler does
  not establish clickability. Use bounded condition waits for layout/image work.
- Derive expectations from known fixtures. A March jump must show known March
  assets and image pixels in the viewport; the handler assigning a month label
  is insufficient. Test resize, scrolling away, and jumping again.
- Prove regressions detect a fault using the pre-fix revision or an isolated
  deliberate mutation. Preserve the developer's changes; never mutate a live
  catalog or silently include someone else's fixes in your commit.

## Optional owner preview

Offer one early for interaction, layout, input-feel or desktop behaviour changes,
as [AGENTS.md](../../../AGENTS.md#plan--implement--verify--ship--hand-off) says; it
never gates the PR. Commands and what to hand over are in
[the workflow](../../../docs/qa.md#optional-interactive-preview).

## Before handoff

For application changes, run `./bin/test`, push, and babysit the PR until it lands:
[Plan → implement → verify → ship → hand off](../../../AGENTS.md#plan--implement--verify--ship--hand-off)
has the steps and
[Finish and converge](../../../AGENTS.md#finish-and-converge) the rules for review
feedback, landing and stopping. To debug a CI-only failure, reproduce it with
`./bin/qa --container <profile>` (podman or docker; the first run builds the image
from `ci/`), not as a routine second gate.

Read `build/qa/<run>/scorecard.md` first. If everything passes, stop there; open
`results.json`, logs or `ctest.xml` only for a failure, and search or tail them
instead of printing whole files. Redirect long build/test output to a file.

For a Qt test that fails only now and then, run it many times on a starved core
against an ASan/UBSan build: `python3 scripts/qa_hunt.py --build <dir> Class::function`
([flake hunt](../../../docs/qa.md#flake-hunt)). CI does this on a PR for the test
functions it changes. A window test that passes only when it is quicker than the app fails every
time in the [paced run](../../../docs/qa.md#paced-run), in seconds and with a normal build: try
that first.

Screenshots are evidence for visual review, not automatically approved layouts.
Take PR screenshots of visible UI changes as
[step 4](../../../AGENTS.md#plan--implement--verify--ship--hand-off) says, keeping
solid-color `chitra_ui_tests` PNGs for pixel assertions and debugging. Open at most
3, only when the change affects what is drawn, checked for clipping, overlap, focus
and contrast (more only to investigate a visible defect or when the release
checklist requires it), and report which ones: the rest are not visually reviewed.

Report the acceptance criteria covered, command/result, commit and dirty state,
artifact location, and remaining failures or NOT_RUN checks. Fix, verify the
focused regression, then rerun the gate after source changes. A failure blocks a
passing QA claim, and missing tools or skipped checks are gaps: investigate and
report them as [the testing rules](../../../AGENTS.md#testing-pyramid-what-to-run-when)
say. Documentation-only work needs content/link review instead of application tests.

## Release and deeper checks

Run `./bin/qa release` for the full theme/language/RTL matrix, 25k-item uneven-date
scale fixture, and `scorecard.md`, then follow
[release checks](checklists/release.md). Run `./bin/qa desktop` on a live Wayland
session to verify hardware GPU rendering and native Wayland UI/smoke behavior on
an isolated synthetic catalog. Run `./bin/qa sanitizer` for C++ ownership,
thread/lifetime, image-decoding or model changes (CI runs it on every PR); this separate build checks ASan
and UBSan, with leak detection explicitly disabled for framework allocations.
For opt-in cached iCloud verification (never run automatically, never prompts for
a password), run `./bin/qa live-probe`. `./bin/qa live-probe --uploads` also writes to
the owner's library (synthetic files, cleaned up afterwards): run it only when the owner asks.

The automatic offline gate isolates HOME/XDG storage, runs software/offscreen
rendering, checks the staged executable against a known fixture, and never signs
in. It cannot certify hardware performance, Wayland integration, screen-reader
usability, or live iCloud. Record additional checks as PASS, FAIL, NOT_RUN, or
N/A with justification. No real account, root, desktop change or release
publication is implied by QA.
