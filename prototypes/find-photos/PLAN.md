# Filter and sort exploration

Refs #120, #13, #14, #15. This is a standalone web design study, not a Chitra web client or native implementation. No personal catalog, iCloud access, production dependencies, saved albums or photo writes.

## Priorities and decisions

1. P1: find photos, videos and favorites; combine with current album and a capture-date range; recover clearly from no results.
2. P1: explicitly distinguish date captured from date added, with ascending/descending order.
3. P2: screenshots, Live Photos, library scope, video duration and not-in-album refinement. Metadata availability must be audited before native implementation; the demo fixture supplies it.

Question tracked in #120: Which primary interaction should ship, and which parts should be combined? Recommendation: visual Lens dock plus a keyboard Recipe bar; evaluate Time ribbon as an optional date-range tool. Do not record an owner decision until feedback arrives.

| Outcome | Fixture/state | Automated check | Visual/input evidence |
| --- | --- | --- | --- |
| Filters narrow real assets and compose with album/library scope | Fixed fictional mixed-media library, known IDs | Node tests assert exact identity, AND semantics and counts | Browser clicks in all three concepts |
| Sorting distinguishes captured/added and reverses deterministically | Old capture uploaded recently, tied dates | Node test exact ordered IDs | Sort control and metadata in viewer |
| Date ribbon changes inclusive capture-date range | Multi-year fixture, date boundary records | Boundary and empty-result tests | Range handles, month shortcuts, narrow layout |
| Structured query matches filters and rejects unsupported terms | Media/favorite/year/album tokens | Query parser and unknown token tests | Keyboard query submission and error recovery |
| No-match state preserves criteria and can recover | Deliberately conflicting filters | Empty result and reset checks | Clear-filters button; album scope remains explicit |
| Light/dark and keyboard operation remain usable | Same fictional library | Browser inspection | Three concept screenshots; narrow layout check |

Native QA profiles are N/A: no C++, QML, sidecar, schema or app resources change. Standalone checks cover the prototype only; no native performance claims. Photo imagery is bundled public stock imagery with fictional metadata, never the owner's photos. Demo clips use still thumbnails and do not play video. Saved-search persistence and intelligence are not implemented.
