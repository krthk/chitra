# Chitra QA workflow implementation plan

**Goal:** Make repeatable application QA part of feature planning, implementation,
and release preparation for every agent working in this repository.

**Design:** Extend the existing Qt/Python suites instead of building a remote
control protocol. Provide one offline QA command, machine-readable results and
screenshots, CI enforcement, and a repository skill discovered through root agent
instructions. Real desktop, accessibility, performance, and live-account checks
remain explicitly recorded additional evidence, never implied by headless PASS.
The user approved this approach in the conversation.

**Constraints:** Preserve pre-existing application changes. Commit only QA work.
No root, real accounts, downloads, or desktop setting changes in automatic QA.

## Tasks

- [x] Add a tested Python QA runner, `bin/qa`, isolated storage, bounded commands,
  lint/build/test/install checks, logs, JUnit and an honest scorecard.
- [x] Extend Qt tests with a synthetic multi-year catalog and mouse-driven
  scrubber/selection/viewer/nav scenarios. Assert visible asset identity and
  image readiness independently of the month highlight. Attach the Qt model
  contract tester. Check resize and translated/light variants.
- [x] Prove the scrubber test rejects a no-op jump while its label still changes,
  restoring the original file byte-for-byte afterward.
- [x] Add a concise QA skill, planning/implementation/handoff instructions,
  change-risk routing, release/desktop checklists, and README entry points.
- [x] Integrate the same gate into PR and release CI, preserve artifacts even on
  failure, and add a separate sanitizer job.
- [x] Validate the complete workflow and skill, independently review changes,
  fix material findings, and commit QA files only.

## Review focus

False PASS after a failed command; stale evidence; fixture independence from
real storage/accounts; model reset/insert correctness; viewport assertions that
cannot be satisfied by changing a label; reporting unexecuted desktop checks;
testing the actual commit (including dirty state) and staged executable.

## Execution notes

Baseline: `dbus-run-session -- ./bin/test` passed both CTest suites (4.97 s).
Working in place: tests must cover the existing uncommitted scrubber fixes; all
new implementation lives in QA/test/config files. No existing application edits
will be staged. No extra approval needed for the already-authorized workflow.

## Verification and review record

- Runner tests pass, including nonzero/missing/timeout failures, source identity,
  and a linter failure printed after the allowed metadata warning. That lint
  regression failed before the correction and passed afterward.
- `bin/qa release`: all four CTest suites passed; all 24 fixture PNGs reviewed.
  Representative RTL layout uses English fallback for untranslated app strings;
  no claim of complete Arabic translation or screen-reader verification.
- `bin/qa sanitizer --jobs 4`: all four CTest suites and staged smoke passed.
- Negative control in a temporary source copy: replacing the month jump with
  row 0 while retaining label updates fails the March viewport assertion.
- Independent skill forward-test and final code review completed. Corrected
  lint tool-failure masking and unignored output/source-manifest interaction.
- **Known integration dependency:** tests against committed application source
  at `c1bb407` fail the new March viewport regression. The working tree passes
  with pre-existing uncommitted scrubber fixes in Main.qml, backend.cpp/.h and
  photorowmodel.cpp. Preserve those fixes without including them in the QA-only
  commit. They must land separately for a clean checkout/CI to pass. This gate
  deliberately exposes the old defect; it is not waived or marked expected.
- Remaining scope: real Wayland/GPU, screen reader, portal/cross-app clipboard,
  live iCloud, performance budgets, and packaged upgrade checks require separate
  evidence as documented. No releases or external changes were performed.
