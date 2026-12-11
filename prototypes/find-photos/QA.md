# Prototype verification — 2026-12-11

| Check | Result | Evidence |
| --- | --- | --- |
| Model behavior | PASS | `node --test prototypes/find-photos/model.test.mjs`: 9 tests; exact identities/orders, AND combinations, captured/added chronology, deterministic ties, inclusive date boundaries, empty results, duration, album/screenshots exclusions, structured query errors, full state round-trip |
| JavaScript syntax | PASS | `node --check` on `dist/app.js` and `dist/model.js` |
| Static serving | PASS | Python HTTP check: all 22 files return 200 and exact source bytes |
| HTML resource integrity | PASS | HTMLParser: unique IDs, all local src/href paths exist |
| Whitespace | PASS | `git diff --check` |
| Browser render/mouse/keyboard, focus, light/dark, narrow layout | NOT_RUN | CUA inventory reports `The browser access host is unavailable`; no browsers available. No browser or screenshot validation claimed |
| Native build/full suite/container/release/performance/desktop/live | N/A | Standalone prototype files only; no C++, QML, sidecar, app resources or schema changes |

The initial model run had three incorrect fixture-order expectations. They were corrected by checking the fixture's capture dates (October 2025 precedes October 2025's earlier day, followed by June/February); filter behavior was unchanged. Both run logs remain in `/tmp/chitra-prototype-tests.log` and `/tmp/chitra-prototype-tests-fixed.log`. No app bug was being fixed.

Browser interaction and visual acceptance remain unverified. Source inspection and model tests do not substitute for those checks. No screenshots were captured or reviewed. Native metadata availability and performance at 300k assets require separate implementation work.
