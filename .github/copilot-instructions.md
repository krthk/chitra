# Copilot Code Review Instructions for Chitra

Chitra is a native C++17 / Qt 6 Quick iCloud Photos desktop app for Linux
(Omarchy / Hyprland / Wayland) with an out-of-process Python sidecar
(`chitra-sync`) handling all iCloud auth and network traffic.

## What to prioritize

Focus review comments on **material correctness, concurrency, data safety,
compatibility, performance, and test-oracle gaps**:

- **Concurrency, lifecycle, and cancellation:** races across sync threads,
  download workers, index workers, and QML/C++ signals; session replacement
  during in-flight requests; `_sync_cancel` / stop / pause handling; object
  lifetime or semaphore/mutex cleanup on early return or test assertion failure.
- **Linux/platform correctness:** monotonic vs. suspend-aware clocks
  (`CLOCK_BOOTTIME` when durations should advance across suspend); timezone
  handling (`local_day` vs. UTC or machine TZ); Wayland/offscreen fallbacks;
  Qt 6.4+ minimum version (`CMakeLists.txt` supports Qt 6.4+, so flag Qt 6.5+
  APIs or QML properties that lack a version guard).
- **Data & catalog safety:** schema migrations must never lose photos,
  sign-ins, or pending work; `share/migrations/LATEST` and symlinks in
  `sync/src/chitra_sync/migrations/` must match `share/migrations/NNN_*.sql`;
  deletions must flow through `record_deletions()` / `settle_deletions()`.
- **Performance invariants:** no blocking file/network I/O, decoding, or SQLite
  writes on the GUI thread; no polling / idle wakeups; lazy-loaded optional
  subsystems; keep `GridAsset` compact (extra metadata lives in SQLite).
- **Security & privacy:** untrusted external strings (Shared Album titles, EXIF,
  filenames) must use `textFormat: Text.PlainText`; never log Apple IDs, tokens,
  download URLs, or personal paths.
- **Test-oracle strength:** flag tests that would still pass if the feature or
  bugfix were broken, rely only on labels instead of asset identity/pixels, or
  depend on thread-scheduling timing without synchronization.

## Intentional choices — do not flag as bugs

- **Alpha software, fix forward:** no backward-compatibility shims or legacy
  code paths are kept for `config.toml`, CLI flags, or the sidecar socket
  protocol. Only persisted user catalogs and caches require migration.
- **Offline / no-index fallbacks:** degraded behavior when offline, signed out,
  or before an index exists is intentional unless it loses data or wedges state.
- **UI copy rules:** straight apostrophes (`'`) are banned in user-visible
  strings in favor of curly quotes/apostrophes (`’`, `“`, `”`); developer terms
  (`sidecar`, `catalog`, `geotagged`) stay out of UI strings.
- **Style & already-explained trade-offs:** skip formatting nits, minor naming
  preferences, and suggestions that re-litigate trade-offs explicitly explained
  in comments or the PR description.
