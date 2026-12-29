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

For interaction, visual design, mouse/keyboard feel or native desktop behavior,
offer a runnable synthetic preview once focused checks pass, early enough for the
owner to shape the feature. Use `./bin/qa try --prepare-only` (65k scale library
with CC0 photos) or `./bin/qa try --showcase --prepare-only` (100-item CC0 library
with playable videos, Live Photos, synthetic EXIF and a healthy mock sidecar), or
omit `--prepare-only` to open it when requested. For clean before/after PR
screenshots in dark and light themes, use `./bin/qa shot --view ... --theme both`
(see [the QA guide](../../../docs/qa.md#deterministic-pr-and-documentation-screenshots-binqa-shot)).

Give the owner the launcher, branch/commit and dirty state, fixture summary and a
few concrete things to try. Keep working independently while feedback is pending.
The trial is optional: record tried/pending/N/A, and do not hold completion, a PR
or landing it for a reply unless the owner explicitly asks to hold off on merging.
It does not replace automated tests or authorize installing the checkout over the
personal app. See [the workflow](../../../docs/qa.md#optional-interactive-preview).

## Before handoff

For application changes, run `./bin/test`, push, and let CI run `pr`, `sanitizer`,
`bench-runtime` and `bench-static` on the PR. Babysit the PR once published:
watch CI (`gh pr checks <pr> --watch`), monitor PR comments
(`gh pr view <pr> --json reviews,comments` and
`gh api --paginate repos/{owner}/{repo}/pulls/<pr>/comments`), fix CI failures,
and address review comments; all four required gates must pass before a merge. Follow
[Finish and converge](../../../AGENTS.md#finish-and-converge) for review feedback,
branch updates, and the stopping rule. Batch necessary fixes and reuse verification
evidence that remains valid; do not repeat checks solely because handoff is next.
Required checks must still pass on the final head. Each QA job uploads a scorecard
and checks for unexpected `QSKIP`s in the pinned container. To debug a CI-only failure,
reproduce it with `./bin/qa --container <profile>` (podman or docker; the first run builds
the image from `ci/`). Don't run it as a routine second gate:
several agents share the development machine. Once CI is green, PR comments are
adequately addressed, and no owner-only blocker (such as `perf-approved` or an
open `needs-decision` issue) remains, land the PR with `bin/land <pr>` by
default without waiting for further input (never by pushing to `master`), unless
the owner asked to hold off on merging or a workflow-specific policy restricts
auto-merging (such as the usage-recording agent in `docs/product.md` Q64)—in
which case still monitor and address PR comments, just don't land it yet.

Read `build/qa/<run>/scorecard.md` first. If everything passes, stop there; open
`results.json`, logs or `ctest.xml` only for a failure, and search or tail them
instead of printing whole files. Redirect long build/test output to a file.

For a Qt test that fails only now and then, run it many times on a starved core
against an ASan/UBSan build: `python3 scripts/qa_hunt.py --build <dir> Class::function`
([flake hunt](../../../docs/qa.md#flake-hunt)). CI does this on a PR for the test
functions it changes.

Screenshots are evidence for visual review, not automatically approved layouts.
For PR screenshots of visible UI changes, default to the CC0 showcase pack via
`./bin/qa shot --view ... --theme both` (or the `showcase-*.png` captured
automatically by `./bin/qa pr` and `./bin/qa release`), reserving solid-color
`chitra_ui_tests` PNGs for automated pixel assertions and debugging. Never attach
screenshots of a real photo library.
A failure blocks a passing QA claim; missing tools or skipped checks are gaps.
Open PNGs only when the change affects what is drawn: at most 3, covering the
changed screens, checked for clipping, overlap, focus and contrast. Open more
only to investigate a visible defect or when the release checklist requires it.
Report which ones you opened; the rest are not visually reviewed.

Report the acceptance criteria covered, command/result, commit and dirty state,
artifact location, and remaining failures or NOT_RUN checks. Fix, verify the
focused regression, then rerun the gate after source changes. Never erase a
failure by retrying without investigation: report what the check observed
("terminated by SIGTERM", "timed out during setup"), claim an infrastructure cause
only with supporting evidence, and rerun once only after a documented transient
cause or a corrective action, keeping both attempts. Small documentation-only work needs
content/link review instead of application tests.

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
