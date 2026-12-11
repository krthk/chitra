# Choose checks while planning

Use this table for the affected behavior, rather than clicking every control.
Record observable expectations and evidence in the feature plan/PR. Existing
coverage is in `tests/chitra_tests.cpp`, `tests/qa_ui_tests.cpp` and `sync/tests/`.

| Change | Required targeted evidence |
|---|---|
| Rows, filtering, navigation, scrubber | Known asset identity/order; empty, single and multi-month catalogs; resize; selection/focus preservation; model insert/reset contracts via `QAbstractItemModelTester` |
| QML controls/layout | Actual window mouse/key input, visible/hit-testable targets, narrow/wide layouts, dark/light, translated/RTL layout, keyboard focus; open and inspect screenshots. A Qt Quick Controls type new to `Main.qml` (or anything outside a `Loader`) can add startup modules: run `bin/bench --startup-modules` (a minute) before the gate. A Material `CheckBox` loaded every image-format plugin plus Qt Widgets |
| Content that arrives after the first frame (worker reads, async images) | Check the frames in between, not just the settled state: switch between items that were not read ahead and assert on rendered pixels that nothing collapses or blanks (see `infoDrawerSwitchesPhotosWithoutFlicker`). Image fixtures must include decoded dimensions/orientation that differ from catalog metadata; verify fit and centering after derived QML bindings settle (see `viewerRefitsAfterContentSizeProbe`) |
| Map zoom / tile transitions | Hold replacement image delivery and assert intermediate pixels plus outgoing delegate identity; exercise rapid wheel input/reversal, recovery when tiles arrive, bounded retained levels, viewport resize, horizontal world wrapping, and north/south viewport bounds after pan/zoom/resize |
| Custom controls | Accessible name/role/action/state, keyboard-only operation and focus order; screen-reader check when semantics change. `objectName` is not accessibility |
| Sync/auth | Fake network/protocol boundary; expired session, 2FA states, sidecar exit, timeout/reconnect, partial catalog, interrupted crawl/resume, tombstones; no endless busy state |
| Database/persistence | Old-schema migration, interrupted transaction/restart, repeated/resumed updates; synthetic DB fixtures and no writes to real storage |
| Images/cache/concurrency | Missing/corrupt media, cancelled work, bounded queues, cache eviction and memory behavior; sanitizer build; image readiness and actual fixture pixels |
| Video/Live Photo playback | A clip whose aspect ratio differs from its still; still before, during and after playback; missing clip or playback error. Offscreen rendering draws no video frames, so confirm what is drawn on a real or headless Wayland session |
| Clipboard/export | Clipboard bytes or decoded pixels; exported bytes, duplicate names, cancel, write failure; real second-application paste/drag for desktop integration changes |
| Portal/D-Bus | App behavior with injected picker, request/response/cancel/error contract against a private bus or mock backend; real portal smoke on supported desktop |
| Packaging/startup | Staged CLI/GUI, resource and sidecar lookup, installed package in a disposable prefix/VM, upgrade of existing synthetic state |
| Performance-sensitive | Fixed workload and hardware/backend; before/after idle CPU/RSS, memory growth, startup/scroll latency and queue size. No screenshot capture during timed sections. `./bin/qa bench` (or `bin/bench --compare`) on a quiet machine gives the fixed 300k workload and baseline |

For failure handling, assert both the failure result and recovery. A mock must
replace the external boundary while exercising production application logic.
Use fixed dates, timezone, dimensions, scale and known fixture contents; don't
query today's personal library for expected values.

The initial automatic UI suite covers scrubber resize/jumps, selection, viewer,
clipboard pixels, navigation and overlays. Other rows above are planning
requirements when touched, not claims that comprehensive automation exists.
