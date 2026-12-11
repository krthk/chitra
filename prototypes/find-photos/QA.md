# Prototype verification — round two, 2026-12-11

| Check | Result | Evidence |
| --- | --- | --- |
| Metadata filtering/sorting | PASS | 7 model tests: exact IDs/order, AND composition, capture/added chronology, deterministic ties, inclusive boundaries, empty results, duration, exclusions |
| Scripted assistant states | PASS | 8 tests: metadata plans, scope-preserving follow-up, ambiguity, no visual claim without evidence, consent, candidate bounds/ID allowlist, no-match candidates, unavailable/unsupported requests, old capture/added sort |
| JavaScript syntax | PASS | `node --check` on app, assistant and model |
| Static serving and HTML resource integrity | PASS | 23 static files: exact served bytes, unique IDs and all local resource references exist |
| Whitespace | PASS | `git diff --check` |
| Browser rendering/input/focus, light/dark, narrow layout | NOT_RUN | CUA previously reported `The browser access host is unavailable`; no recovery evidence, so browser checks were not retried. No current screenshot captured/reviewed |
| Real metadata interpretation spike | PASS (one fictional request) | Configured Claude CLI, no built-in/MCP tools, exact structured plan, exit 0; no photo records/images. See AGENT-SEARCH.md for both attempts and limits |
| Web-to-agent integration, vision and image transmission | NOT_RUN | Webpage remains scripted; no web provider calls or image uploads |
| Native build/full suite/container/release/performance/desktop/live | N/A for this edit | Standalone prototype/docs only, no native source changes; see prior native CI failure below |

Command: `node --test prototypes/find-photos/model.test.mjs prototypes/find-photos/assistant.test.mjs`. Both new test attempts are retained in `/tmp/chitra-prototype-v2-tests.log` and `/tmp/chitra-prototype-v2-tests-fixed.log`. The first exposed no summer still in the regular media/month fixture pattern; one known still was moved to July and its identity pinned. A second expectation incorrectly ordered an old-photo result by capture instead of added date; it was corrected after checking both dates. The fixed run passes 15 tests.

## Prior PR CI failure — unresolved

Run https://github.com/krthk/chitra/actions/runs/48835147448 at 3965c0e: `pr` FAIL, sanitizer and both bench profiles PASS. `QaUiTests::delayedGridThumbnailKeepsPlaceholderThenShowsCorrectPixels()` observed pixel `#24262c` for `icloud|old-0`, failing `colorMatch(pixel)`. UI totals: 50 passed, 1 failed, 1 skipped. Core journeys: 8/9, installed-smoke NOT_RUN after the test failure. Native source/tests are unchanged by this branch; that does not explain the failure. No retry or infrastructure-cause claim. Tracked in #124; original log `/tmp/chitra-prototype-ci-failure.log`.

The Sites connector supplied a platform screenshot (`/tmp/chitra-site-platform.png`), but inspection showed the old three-concept page. It is a stale round-one preview, not visual evidence for round two.

No native gate is claimed green. Browser/source checks do not establish actual rendered layout, focus, provider integration, sandbox guarantees or 300k performance. PR remains draft for design feedback.
