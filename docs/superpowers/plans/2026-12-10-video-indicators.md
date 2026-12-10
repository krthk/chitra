# Video duration and media indicators implementation plan

**Goal:** Correct misleading video runtimes and restore the requested photo/video glyph distinction, with an additional LIVE badge on Live Photos.

**Architecture:** Keep duration normalization at the sidecar boundary and existing compact grid metadata. Use a tiny bundled two-glyph font in the existing tile overlay; no new modules or dependencies. Existing cached values must upgrade safely, without media downloads or touching personal storage during tests.

| Acceptance criterion | Fixture/state | Automated check | Additional evidence |
|---|---|---|---|
| Runtime uses the source's actual unit | Known CloudKit duration and video runtime; short, long, malformed and missing values | Sidecar parser and crawl/backfill tests | Synthetic millisecond-valued CloudKit duration fixtures |
| Existing wrong runtimes recover once | Synthetic old catalog, completed/interrupted backfill; local assets | Migration and resume tests; repeated open leaves correct values unchanged | No personal catalog writes |
| Photos and videos have distinct glyphs | Still photo, unknown-duration video, timed favorite video, favorite Live Photo | QML asset identity, glyph readiness/pixels, runtime and LIVE visibility | Synthetic screenshot |
| LIVE supplements the photo glyph | Same Live Photo fixture | Photo glyph and LIVE both visible; no video runtime | Synthetic screenshot |
| Indicators fit and remain legible | Narrow/wide, dark/light, Danish, RTL | Real window resize/input; bounds and no favorite overlap | Release matrix, review at most three PNGs |
| Browsing remains fast and offline | Synthetic 300k catalog | Pinned CI gate and benchmark; no startup module growth | Scorecards |

1. Reproduce the duration unit fault, add failing boundary/upgrade tests, fix parsing and repair old values with a new migration. Verify focused Python and migration suites.
2. Add failing UI checks for media glyphs and LIVE coexistence, update the overlay and translations/docs. Verify focused real QML tests and lint.
3. Run full suite, pinned CI gate, release visual matrix, and sidecar scale check sequentially. Review evidence and diff; report dirty state and any remaining gaps.

The user's requested media distinction supplies the UX direction. Glyph shape and placement follow the existing bottom-left overlay. No alternate UX or new setting is needed.

Implementation note: the bundled two-glyph font uses Qt's already-loaded text renderer and shared glyph cache. It adds 1 KiB of embedded data, no runtime dependency or new Qt module, and avoids image-loader threads and per-tile painter contexts. The generator in `tools/build_media_glyphs.py` uses developer-only fontTools; neither normal builds nor QA need it. RTL checks follow the mirrored layout.

Verification scope: run the full correctness suite and focused dark/light/Danish/RTL matrix after rebasing. The owner deferred local performance verification while another worktree runs heavy QA; record this and remaining profile gaps in the PR.
