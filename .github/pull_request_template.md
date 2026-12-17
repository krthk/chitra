## Behavior

Why this change is needed, the user-visible effect, and its acceptance criteria.
Focus on the reasoning, not a restatement of the diff.

## Screenshots

Required when the change adds or alters anything visible. Show what's new, with
before/after for changes to existing UI, in dark and light themes where relevant.
Default to the curated CC0 showcase pack via `./bin/qa shot --view grid --theme both`
(or other `--view` / `--auth` presets, or the `showcase-*.png` artifacts produced
automatically by `./bin/qa pr` / `release`; see `docs/qa.md`) rather than solid-color
test-oracle squares. Never use a real photo library. Write "N/A (no visual change)"
otherwise.

## Verification

- What you tested (and any regression test added):
- New user-facing strings translated across all `src/i18n/*.json` catalogs (`python3 scripts/i18n.py check`): yes / N/A
- `./bin/test` result (CI's `pr`, `sanitizer`, `bench-runtime` and `bench-static` jobs gate the merge):
- UI screenshots opened/reviewed (if visual):

<!-- Maintainer / agent handoff fields (optional for external contributors):
- Optional owner preview: launcher/source/fixture, what to try, and tried/pending/N/A
- Commit tested and whether the tree was dirty:
- Desktop, accessibility, performance, packaging or live-account checks: PASS / FAIL / NOT_RUN / N/A
- Perf-Accepted: <metric> +N%, <reason> (re-run bench after editing; past fail threshold also needs perf-approved label)
-->

For release preparation, complete the [release checklist](https://github.com/krthk/chitra/blob/master/.agents/skills/chitra-qa/checklists/release.md).
