## Behavior

Why this change is needed, the user-visible effect, and its acceptance criteria.
Focus on the reasoning, not a restatement of the diff.

## Screenshots

Required when the change adds or alters anything visible. Show what's new, with
before/after for changes to existing UI, in dark and light themes where relevant.
Use the synthetic QA fixture (`build/qa/<run>/*.png`) or a disposable test catalog,
never a real photo library. Write "N/A (no visual change)" otherwise.

## Verification

- Relevant fixture/state, regression test, and failure/recovery case:
- Local gate (`./bin/qa --container pr`) result and scorecard path, plus extra profiles run for this change type (or documentation-only rationale). CI's `pr`, `sanitizer`, `bench-runtime` and `bench-static` jobs gate the merge:
- Optional owner preview: launcher/source/fixture, what to try, and tried/pending/N/A (pending is not a merge gate):
- Commit tested and whether the tree was dirty:
- UI screenshots opened/reviewed, if applicable:
- Desktop, accessibility, performance, packaging or live-account checks: PASS / FAIL / NOT_RUN / N/A with evidence/reason:

<!-- A bench regression you accept on purpose needs one line per metric, here in the body
(re-run the bench job after editing): Perf-Accepted: <metric> +N%, <reason>
Past the fail threshold it also needs the owner's perf-approved label. -->

For release preparation, complete the [release checklist](../.agents/skills/chitra-qa/checklists/release.md).
