# Choose checks while planning

Use this table for the affected behavior, rather than clicking every control.
Record observable expectations and evidence in the feature plan/PR. Existing
coverage is in `tests/chitra_tests.cpp`, `tests/qa_ui_tests.cpp` and `sync/tests/`.

| Change | Required targeted evidence |
|---|---|
| Rows, filtering, navigation, scrubber | Known asset identity/order; empty, single and multi-month catalogs; resize; selection/focus preservation; model insert/reset contracts via `QAbstractItemModelTester` |
| QML controls/layout | Actual window mouse/key input, visible/hit-testable targets, narrow/wide layouts, dark/light, translated/RTL layout, keyboard focus; open and inspect screenshots. A Qt Quick Controls type new to `Main.qml` (or anything outside a `Loader`) can add startup modules: run `bin/bench --startup-modules` (a minute) before the gate. A Material `CheckBox` loaded every image-format plugin plus Qt Widgets For changing status text in fixed headers, assert the allocated brand width contains its painted text, controls do not intersect it, and the status target stays fixed across states (see `syncHeaderNeverOverlapsBrand`). A label being present does not prove it fits |
| Dropdowns and popups drawn outside their parent | Parent them to the view (or use `Popup`): Qt 6.12 caches whether children stay inside an item and can skip clicks and hover on those that don't, depending on when the pointer first crossed the window. Click every entry and assert what it did, not that the popup closed: a press that falls through closes it too. Bring the pointer in only after layout settles (see `mapPlaceSearchResultsNavigate`) |
| Showing a name, title, message or EXIF value from outside the app | `textFormat: Text.PlainText`. Qt's default format renders HTML-looking text and fetches its `<img>`; Shared Album titles come from other people. Extend `untrustedNamesStayPlainText` with the new place |
| Content that arrives after the first frame (worker reads, async images) | Check the frames in between, not just the settled state: switch between items that were not read ahead and assert on rendered pixels that nothing collapses or blanks (see `infoDrawerSwitchesPhotosWithoutFlicker`). Image fixtures must include decoded dimensions/orientation that differ from catalog metadata; verify fit and centering after derived QML bindings settle (see `viewerRefitsAfterContentSizeProbe`) |
| Grid/timeline/Places filmstrip scrolling (wheel, touchpad) | Replay each device's real event shape: a Wayland wheel notch (angleDelta 120 plus a ~15 px pixelDelta, no phase) and touchpad updates (ScrollUpdate then ScrollEnd with no ScrollBegin, angleDelta 12 x the unrounded distance, rounded pixelDelta, spaced ~8 ms in real time). Assert distance, per-frame bounds, the coast after a flick and that a slow touch stops it; mouse and touchpad paths must not change each other. Exercise both axes, including a Places cluster with more photos than fit in the strip (a two-photo cluster never scrolls). Assert that strip input leaves map zoom unchanged and opens the clicked asset with fixture pixels. Offer the owner a preview on the real trackpad: feel can't be asserted |
| Viewer zoom / pan / detail regions | Check every frame of a gesture, not only where it settles: fast wheel in at a corner and straight back out, asserting each frame keeps the photo within bounds and closes in on centre (see `viewerFastZoomStaysInBoundsAndGlidesHome`). Synchronous input applies many notches before one frame renders, so check after each event too. A decoded region must sit on whole pixels of the file it is cut from, or it shifts against the base image when it appears. HEIC regions need grid fixtures that are not a whole number of tiles, under every rotation and mirror, compared with a full decode (see `regionDecoderReadsHeifGridTiles`): real iPhone grids are padded, and PNG or JPEG fixtures never exercise that path |
| Map zoom / tile transitions | Hold replacement image delivery and assert intermediate pixels plus outgoing delegate identity; exercise rapid wheel input/reversal, touchpad pinch (native zoom gestures, anchored at the fingers), recovery when tiles arrive, bounded retained levels, viewport resize, horizontal world wrapping, and north/south viewport bounds after pan/zoom/resize |
| Custom controls | Accessible name/role/action/state, keyboard-only operation and focus order; screen-reader check when semantics change. `objectName` is not accessibility |
| Sync/auth | Fake network/protocol boundary; expired session, 2FA states, sidecar exit, timeout/reconnect, partial catalog, interrupted crawl/resume, tombstones; no endless busy state. Sign-in, resume and sign-out run the real `PyiCloudService` on a fake transport (`sync/tests/fake_apple.py`): hand-written service doubles hid files rewritten after sign-out and swallowed connection errors. Include a request still in flight when the session changes, and signing in to another account than the library's |
| iCloud writes | Mock CloudKit lookup/modify with real record identity, zone and change tag; mutate only requested fields; switch/session/source gates; one conflict retry; no retry on ambiguous transport failure; optimistic feedback and rollback after navigation, auth loss or sidecar exit; stale sync must not undo a confirmed write; verify persisted state and explicit retry recovery |
| Database/persistence | Old-schema migration, interrupted transaction/restart, repeated/resumed updates; synthetic DB fixtures and no writes to real storage |
| Images/cache/concurrency | Missing/corrupt media, cancelled work, bounded queues, cache eviction and memory behavior; sanitizer build; image readiness and actual fixture pixels. Every image provider needs a test that deletes responses while workers post to them (see `mapTileResponsesCanBeDeletedWhileTilesFinish`); check that it fails with the locking removed, as a race test easily misses its window |
| Video/Live Photo playback | A clip whose aspect ratio differs from its still; still before, during and after playback; missing clip or playback error. Offscreen rendering draws no video frames, so confirm what is drawn on a real or headless Wayland session |
| Clipboard/export/drag | Clipboard bytes or decoded pixels; a handed-out file edited in place leaves the cache alone, checked on tmpfs (a btrfs reflink hides a shared inode); exported bytes, duplicate names, cancel, write failure; real second-application paste/drag for desktop integration changes |
| Portal/D-Bus | App behavior with injected picker, request/response/cancel/error contract against a private bus or mock backend; real portal smoke on supported desktop |
| Packaging/startup | Staged CLI/GUI, resource and sidecar lookup, installed package in a disposable prefix/VM, upgrade of existing synthetic state |
| Performance-sensitive | Fixed workload and hardware/backend; before/after idle CPU/RSS, memory growth, startup/scroll latency and queue size. No screenshot capture during timed sections. `./bin/qa bench` compares the fixed 300k workload with the PR's base on one machine; a deliberate regression needs a `Perf-Accepted` line |

For failure handling, assert both the failure result and recovery. A mock must
replace the external boundary while exercising production application logic.
Use fixed dates, timezone, dimensions, scale and known fixture contents; don't
query today's personal library for expected values.

The initial automatic UI suite covers scrubber resize/jumps, selection, viewer,
clipboard pixels, navigation and overlays. Other rows above are planning
requirements when touched, not claims that comprehensive automation exists.

Layered preview/image tests must distinguish the retained preview from the sharp
image and wait for the specific replacement before asserting its pixels. A QML
Loader also has source/status properties; those alone never establish image
readiness. Include the no-preview state so a transparent fallback or loaded
placeholder cannot accidentally satisfy the image oracle.
