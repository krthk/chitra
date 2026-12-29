# Chitra — Architecture & MVP (v0.1) Design Document

**Status:** Implemented (v0.1 MVP)  
**Repository:** `chitra`  
**Target Platform:** Linux desktop (Omarchy / Arch / Hyprland / Wayland)  
**Target Scale:** 50,000+ photos & videos across `PrimarySync` + `SharedSync-*`, optimized for quickly viewing and grabbing recent iPhone photos

---

## 1. Product Goal & Design Principles

Chitra is a lightweight, native Apple Photos viewer for Linux. Its primary daily job is letting you open the app in under half a second, immediately see photos you just took on your iPhone, browse a 50,000+ item library smoothly, and drag/copy/export photos into Linux apps.

### Core Architectural Principles
1. **Native UI, isolated sync:** C++ / Qt Quick owns 100% of rendering, SQLite reads, image decoding, color management, and desktop integration. Unofficial Apple web auth & CloudKit sync live in an isolated out-of-process sidecar (`chitra-sync`).
2. **Optimize Storage model:** Sync metadata + small JPEG thumbnails newest-first into a local cache (~1–2 GB for 50k items). Fetch full-resolution originals on demand inside a bounded LRU cache.
3. **Never block the GUI thread:** All network I/O, disk hashing, thumbnail decoding, and SQLite writes happen off the GUI thread (in `chitra-sync` or a bounded `QThreadPool`).
4. **Offline first:** The UI renders directly from local SQLite + disk cache, so Chitra stays useful read-only with no network or if Apple temporarily breaks web auth.
5. **Guarded iCloud writes:** Favorite/unfavorite updates `CPLAsset.isFavorite` and single-item delete moves a photo or video to iCloud Recently Deleted via `CPLAsset.isDeleted = 1` (never permanently expunged); files dropped, pasted or imported upload through a persistent sidecar queue and show at once as placeholders that the image provider draws from the files themselves (`UploadController`, [sync-protocol.md](sync-protocol.md#uploads-v8)), into the Library or a user album; user albums can be created and deleted; hide and other album edits remain unavailable. Every write sits behind the `icloud.writes` switch and the sidecar's capability flags ([sync-protocol.md](sync-protocol.md#capabilities-v2)).
6. **Event-driven, Omarchy-native:** Refresh on window focus and manual `R` (no background timer polling; what is running when the window closes is finished, then no process is left), live Omarchy theme/rounding/language following, `xdg-desktop-portal` file pickers and app chooser, keyboard-first navigation.

### Verified Live Probe Findings (M0)
Running `chitra probe` and `chitra probe --recheck` against a real iCloud account confirmed end-to-end CloudKit access and surfaced four concrete protocol details baked into M1–M3:
1. **Unattended cached sessions & PCS work cleanly:** SRP-6a + 2FA + `trust_session()` succeeded and `--recheck` reused the trusted session with `pcsEnabled=true` and `pcsServiceIdentitiesIncluded=true` (no ADP wall when web access is enabled).
2. **Both `PrimarySync` and `SharedSync-*` are load-bearing:** Users with an iCloud Shared Library can have the majority of their 50,000+ items in `SharedSync-*` alongside their personal `PrimarySync` zone. Chitra merges all non-deleted private & shared-library zones into unified `All Photos` and `Favorites` views; the [library switcher](#library-switcher-both-personal-shared) can show one library alone.
3. **Bypass `CheckIndexingState` during zone discovery:** Apple's `CheckIndexingState` can return `FAILED` on `PrimarySync` for an unrelated album-relation index (`CPLContainerRelationNotHiddenOrDeletedByAddedDate`) while asset queries and `syncToken`s work normally. `chitra-sync` discovers zones via `zones_list()` and opens each `PhotoLibrary` with `check_indexing=False`. The account's own `PrimarySync` is opened as pyicloud opens it, without the `ownerRecordName` that `zones_list()` reports (pyicloud reads an owner as someone else's zone and refuses to create albums there); shared-library zones keep their owner. The catalog keys zones by name only, so this changes no stored state.
4. **CloudKit sort order & thumbnail sizing:** In `CPLAssetAndMasterByAssetDateWithoutHiddenOrDeleted`, rank `0` is **newest** — crawling with `DirectionEnum.ASCENDING` from `offset=0` yields newest-first (whereas `pyicloud`'s default `all.photos` walks oldest-first). Apple's `thumb` JPEG derivative is ~80–150 KB (`PhotoAsset.download("thumb")` returns raw `bytes`), so `chitra-sync` eagerly pre-fetches the newest 80 thumbnails and fetches normal older thumbnails on demand. Whole-library preparation also downloads this resource into a temporary working tier, derives retained 192-pixel previews in Qt, then removes those working copies.

---

## 2. Key Architectural Decisions & Trade-Offs

| Decision | Choice | Rejected Alternative(s) | Rationale |
|---|---|---|---|
| **UI Stack** | **C++ / Qt Quick (CMake)** | Tauri (Rust + WebKitGTK), GTK4 | Sub-0.3s startup, GPU Scene Graph, zero IPC copy for 50k thumbnails, low RAM, native live Omarchy theme/rounding/language/launcher integration. Avoids WebKitGTK Wayland compositing overhead. |
| **iCloud Sync Runtime** | **Python sidecar (`chitra-sync` on `pyicloud` 2026+)** | In-process C++ SRP/CloudKit; Rust sidecar on day 1 | Apple changes `idmsa.apple.com` SRP/headers ~yearly. Sync is 95%+ network-bound, so Python has negligible speed cost while inheriting community auth fixes quickly. Clean JSON-lines socket + SQLite WAL boundary makes a future Rust swap drop-in. |
| **Grid Virtualization** | **C++ flattened row model (`QAbstractListModel`) + QML `ListView` (`reuseItems: true`)** | QML `GridView`; `QSqlQueryModel` | `GridView` does not support date section headers; `QSqlQueryModel` stutters on `fetchMore`. Loading ~50k lightweight structs `(id, local_day, flags)` takes ~2 MB RAM and recomputes rows in <1 ms on resize. |
| **Disk Caching** | **Retained previews + thumbnails + LRU images under one disk-sized limit** | Unified LRU cache | A unified LRU causes scrolling to evict just-opened originals and vice versa. One user-facing limit (`cachelimit.h`, Q20) splits instead: thumbnails may take 75% and keep the newest (always the newest year), removing the oldest first, which re-download when shown (`ThumbnailCap`); Tier 2 LRU gets the rest. Auto is 10% of the cache disk, lowered (never below 2 GB) when other files leave less than 10% free. Measured in F0.8c: real iCloud thumbnails average ~100 KB, so ~5 GB per 50k and ~30 GB at 300k, which fits on most disks. |
| **HEIC & Color Handling** | **Apple edited JPEG derivatives first; `kimageformats`/`libheif` in-process; Display P3 → sRGB via `QColorSpace`** | Spawning `ffmpeg` per image | Apple serves edited JPEG derivatives directly for viewer/clipboard; "Export Original" is a raw byte copy. `ffmpeg` subprocesses add spawn latency and drop ICC/Display P3 profiles. |
| **CloudKit Sync Strategy** | **Capture `syncToken` before newest-first crawl, then `changes/zone` incremental sync + tombstones** | Periodic `records/query` polling | `startRank` pagination drifts when new photos arrive and cannot detect deletions. `changes/zone` handles additions, edits, favorites, and tombstones cleanly (with stale-token full resync fallback). |
| **Refresh Trigger** | **Window activation (focus) + manual `R`** | Periodic timer polling | Matches "I just took a photo on my phone and opened Chitra", avoids rate-limiting Apple auth, and follows Omarchy's event-driven rule. |
| **Sidebar Scope (v0.1)** | **`All Photos` + `Favorites` + iCloud source** | Full user iCloud Albums (`CPLContainerRelation`) in v0.1 | User albums require separate per-album relation queries and nested folder trees; deferring to v0.2 accelerates shipping the core recent-photos workflow. |

---

## 3. High-Level System Architecture & Process Boundaries

Chitra is split across the **UI process** and the **sidecar**, communicating over two strict contracts:
1. **Control plane:** newline-delimited JSON (`JSONL`) between `SyncBridge` (C++) and `chitra-sync` (Python), over the Unix socket of the library's one sidecar server (#617). `SyncBridge` connects to it itself, and runs the short `chitra-sync start` to start the server when nobody listens there (#661).
2. **Data plane:** shared **SQLite database in WAL mode** (bulk writer: `chitra-sync`; the C++ UI reads and makes short writes off the GUI thread) + atomic files in the two-tier disk cache.

**Single instance (F0.5).** A third contract keeps one UI process per catalog: the first `chitra` owns a session-bus name and exports the freedesktop.org `Application` interface (`Activate`, `Open`) at the matching path (`SingleInstance`). A later launch calls `Open(uris, platform_data)` (or `Activate` without arguments), carrying `XDG_ACTIVATION_TOKEN` as `activation-token`, and exits before it builds a window or opens the catalog. The running instance raises its window with that token and emits `openRequested(uris)`: a `chitra:show/<percent-encoded source|id>` URI opens that photo in the viewer (`chitra show`, #18; a first launch with that argument does the same), and other URIs wait for the file-manager entry (#238). The same object also exports `org.chitra.Library`, with `ProposeAlbum(title, ids, platform_data) -> json` for `chitra propose album` (see [Album proposals](#album-proposals)). Any program on the bus can call these, so they check `CatalogDb::mayLeaveApp` themselves: a hidden, deleted (also one still held) or unknown photo is never shown or proposed for them. A proposal stays on screen for the user to answer. Commands that need a file or a link from iCloud don't ask the app: they [share its sidecar](#downloads-for-the-commands-500-619). The account's own catalog (`~/.local/share/chitra` under the login's home from the password database, not `$HOME`) takes the plain name `org.chitra.Chitra`, so a file manager can later activate Chitra by name (#238). Any other data directory (a sandboxed `XDG_DATA_HOME` or `HOME`, a QA run, a bench, a test) takes `org.chitra.Chitra.i<hash of the data directory>`, so it never reaches the installed app. No session bus, or a name holder that does not answer, means the app simply starts alone.

```mermaid
flowchart LR
    subgraph UIProc["Process 1: chitra (C++ / Qt Quick — Wayland)"]
        QML["QML Window (Main.qml, Sidebar, Grid, Viewer, Scrubber)"]
        Backend["Backend QObject (State & Actions)"]
        RowModel["PhotoRowModel (Flattened Header + Tile Rows)"]
        ImgProv["ThumbImageProvider (QQuickAsyncImageProvider + QCache)"]
        CacheMgr["CacheManager (Thumb Lookup + Originals LRU)"]
        SyncBridge["SyncBridge (socket JSONL client)"]
        Theme["Theme & Translator (Omarchy Live)"]
        Portal["PortalFilePicker, PortalRequest (xdg-desktop-portal)"]

        QML --> Backend
        QML --> RowModel
        QML --> ImgProv
        QML --> Theme
        Backend --> RowModel
        Backend --> CacheMgr
        Backend --> SyncBridge
        Backend --> Portal
        ImgProv --> CacheMgr
    end

    subgraph Storage["Local Storage Boundary (~/.local/share & ~/.cache/chitra)"]
        DB[("SQLite WAL DB (catalog.db)")]
        ThumbDir["Tier 1: Pinned Sharded Thumbnails (thumbs/ab/cd/...)"]
        OrigDir["Tier 2: Bounded LRU Originals (originals/...)"]
        Session["0700 Session Folder (cookies, tokens, Apple ID)"]
    end

    subgraph SyncProc["chitra-sync (Python Sidecar)"]
        Starter["start: starts the server when none listens (starter.py)"]
        CLI["Server: clients and JSONL dispatch (hub.py)"]
        Auth["Apple SRP-6a + 2FA + PCS/ADP Handler"]
        CKSync["CloudKit Sync Engine (PrimarySync + SharedSync)"]
        Downloader["Concurrent Asset Downloader"]

        Starter -- "starts" --> CLI
        CLI --> Auth
        CLI --> CKSync
        CLI --> Downloader
    end

    subgraph Apple["Apple iCloud Services (HTTPS)"]
        IDMSA["idmsa.apple.com (SRP-6a / 2FA)"]
        CK["ckdatabasews (CPLAsset / CPLMaster / changes)"]
        CDN["cvws.icloud-content.com (Signed Asset CDN)"]
    end

    RowModel -- "Read-only SQL" --> DB
    CacheMgr -- "Read/Write + LRU evict" --> ThumbDir
    CacheMgr -- "Read/Write + LRU evict" --> OrigDir
    SyncBridge <-- "Control Plane: JSONL over a Unix socket" --> CLI
    SyncBridge -. "runs when nobody listens" .-> Starter
    CKSync -- "Write SQL (WAL batches)" --> DB
    Downloader -- "Atomic rename" --> ThumbDir
    Downloader -- "Atomic rename" --> OrigDir
    Auth <--> Session
    Auth <--> IDMSA
    CKSync <--> CK
    Downloader <--> CDN
```

### Why This Process Boundary Matters
- **Zero UI stalls:** If Apple rate-limits, times out on 2FA/PCS, or `chitra-sync` crashes, the Qt Quick window stays responsive at 60/120fps and keeps browsing cached photos.
- **Drop-in replaceability:** Any executable implementing the JSONL contract and writing to `catalog.db` + cache dirs can replace `chitra-sync` (e.g., a future Rust binary) with zero C++/QML changes.
- **Redacted diagnostics:** Secrets (passwords, session cookies, signed URLs) never cross into QML and are scrubbed before hitting any log sink.
- **The same boundary without a window (#500):** `chitra export`, `chitra index --fetch` and `chitra mcp` start `chitra-sync` for one request, also while the app is closed. Whoever needs it connects to the one server of the library, which ends with its last client, once it has no work left ([details](#downloads-for-the-commands-500-619)).
- **Demo mode stays outside it (#178):** `chitra --demo` is a separate `chitra` process with no sidecar at all. It copies the sample library (`share/chitra/demo`, built by `tools/demo/build_demo.py`) into a temporary folder, gives Backend that folder as its data and cache directories, and points `XDG_CACHE_HOME` there so Qt's own caches stay out of `~/.cache/chitra` too. With no sidecar there are no capabilities, so no iCloud writes. It takes no part in single instance (no bus name claimed or forwarded to), so it never stands in for the real library's window; if the demo can't start, it prints the error to stderr and exits non-zero without touching the real library or single instance. Quitting removes the folder; **Sign in to iCloud** quits and starts normal `chitra --sign-in` with the environment from before the demo. Entering or leaving the demo starts the next process only after this one's window, Backend, sidecar and bus name are gone, so the successor claims the name and never shares the catalog with a sidecar that is still stopping.

---

## 4. C++ & QML Component Interfaces

All business logic, I/O, and caching live in C++. QML owns layout, transitions, shortcuts, and drag-and-drop gestures.

```mermaid
classDiagram
    class ICloudSource {
        -QProcess chitra-sync
        +signIn(appleId, password) void
        +submit2FA(code) void
        +refresh() void
        +requestAsset(assetId, tier, highPriority) void
        +catalogChanged() signal
        +assetReady(sourceId, assetId, tier, localPath) signal
        +authRequired(state, hint) signal
        +syncProgress(sourceId, synced, total, phase) signal
    }

    class Backend {
        +Q_PROPERTY activeView
        +Q_PROPERTY activeSource
        +Q_PROPERTY syncState
        +Q_PROPERTY selectedAssetIds
        +Q_PROPERTY viewerAssetId
        +Q_PROPERTY totalCount
        +Q_PROPERTY newPhotoCount
        +openAsset(assetId) void
        +closeViewer() void
        +nextAsset() void
        +prevAsset() void
        +refreshNow() void
        +copyToClipboard(assetId) void
        +exportAssets(assetIds) void
        +toggleSelection(assetId) void
        +jumpToYearMonth(year, month) int
    }

    class PhotoRowModel {
        -SnapshotPtr snapshot
        -QVector~int~ firstRowOfDay
        -int columns
        +setColumns(cols) void
        +resetSnapshot(snapshot) void
        +applyUpdate(snapshot, dayRuns, reset) void
        +fillLoaded(from, chunk) void
        +rowCount() int
        +data(index, role) QVariant
        +rowForDate(year, month) int
    }

    class CatalogLoader {
        -CatalogDb ownConnection
        -QThreadPool one worker
        +startFullLoad(generation, filter) void
        +startUpdate(generation, filter, base, verify) void
        +waitAndDeliver(timeoutMs) bool
    }

    class ThumbImageProvider {
        -CacheManager* cache
        -QThreadPool decodePool
        -QCache~QString, QImage~ memCache
        +requestImageResponse(id, requestedSize) QQuickImageResponse*
    }

    class CacheManager {
        -QString thumbRoot
        -QString origRoot
        -qint64 origBudgetBytes
        +thumbnailPath(assetId) QString
        +displayImagePath(assetId) QString
        +originalPath(assetId) QString
        +recordAccess(assetId, tier) void
        +evictOriginalsIfNeeded() void
    }

    class CatalogDb {
        +loadDayCounts(filter) QVector~DayCount~
        +streamGridAssets(filter, afterRowid, sink) bool
        +loadLightAssets(filter) QVector~LightAsset~
        +getAssetDetail(assetId) AssetDetail
        +yearMonthBuckets(filter) QVector~DateBucket~
    }

    Backend --> ICloudSource
    Backend --> PhotoRowModel
    Backend --> CacheManager
    Backend --> CatalogDb
    Backend --> CatalogLoader
    CatalogLoader --> CatalogDb
    ThumbImageProvider --> CacheManager
    Backend --> InfoPanel
    InfoPanel --> CatalogDb
    InfoPanel --> CacheManager
```

### Key C++ Performance Contracts (50,000+ Scale)
- **`GridAsset` in RAM (F0.8, #523, #537):** the grid's in-memory index is a `CatalogSnapshot`: `GridAsset`s in grid order (`local_day DESC, capture DESC, asset_id DESC`) and their text, a `GridText`. It is immutable once loaded. A `GridAsset` is 32 trivially copyable bytes: capture and added time, day, width, height, flags, a video's runtime, the capture's UTC offset in quarter hours, and where its text is. A side over 65,535 pixels is scaled down with the other one. The text (asset id, filename, thumbnail checksum) sits in UTF-8 arenas of about 4 MB, each its own mapping, so closing a view gives the memory back; the source id is a one-byte index into the few sources. Snapshots share arenas: a merge copies the 32-byte records and adds the new photos' text behind the last arena (copying at most that one), and a verify pass writes new ones, so no arena keeps text that nothing uses. Startup adds one arena per chunk. `GridPhoto` is a `GridAsset` with its text at hand, valid while the snapshot is; `LightAsset` is the detail type the actions (open, export, drag) build on demand from it. The edited and original checksums stay out of grid RAM: video open, clipboard copy, export, Open with, drag-out, viewer probes/read-ahead and the Info panel read them via `CatalogDb::getAsset` / `loadAssetExtras` on worker threads. The hero picker's two facts about the filename are flags, computed in the query. There is no per-photo key hash: lookups by key go through `(local_day, capture)` binary search. A snapshot whose last reference the GUI thread drops is freed on a worker (`makeSnapshot`).
- **Snapshot loading off the GUI thread (F0.8):** `CatalogLoader` owns its own read-only `CatalogDb` connection on a one-thread pool. A full load runs in one read transaction: it first posts the day skeleton (`GROUP BY local_day` on the covering grid index, ~10 ms at 300k), the counts and the newest 2,000 photos, then streams the rest in 25,000-row chunks that only fill already-placed slots. Rows, counts, the scrubber and keyboard navigation are therefore final from the first frame; at startup `Backend` waits only for that first part before `engine.load` (at 300k the first part arrives 16–20 ms after the request, the remaining rows by 410–430 ms; first grid frame 148 ms in the bench), so the window shows real thumbnails without a blank or jumping grid. After `catalog_batch`, the loader reads only `rowid > snapshot.maxRowid` (sidecar upserts add rows; in-place updates keep their rowid) and merges; if the visible count from the database disagrees with the merge (a tombstone), or when a sync goes idle (also at a second `idle`, if a batch came since the first), it does a verify pass that reads everything and compares day by day, unless the catalog's [revision](#catalog-revision-migration-026) says that nothing was written since it last did. Either way the GUI receives a new snapshot plus the list of changed day runs, never 300k rows to diff. Superseded loads are dropped by generation number. Each read also brings the sidebar sources with their counts. The album list (live counts and newest activity per album) comes from a second one-thread pool with its own connection (`CatalogLoader::startAlbumsRead`): once after the startup wait, on `albums_updated`, and when a sync goes idle (from memory while the revision stands still), not on every `catalog_batch`; re-sorting or collapsing a folder uses the list in memory. The GUI thread never queries albums or sources.
- **Album queries walk memberships:** every album query (list, grid, day counts, count) joins `album_assets` first and looks each photo up by primary key, pinned with `CROSS JOIN`. Without `ANALYZE` statistics SQLite otherwise walked the whole library index once per album: at 300k photos with 27 albums that was 4–5 s per album list (then on the GUI thread on every sort change, album switch and sync batch) and a 9 s cold start. `albumQueriesScaleWithAlbumSizeNotLibrarySize` keeps it that way. The search's album filter, and its town filter when no dates or camera narrow the search already, start from the few rows the same way (`Catalog::resolve`), and `Catalog::names` finds the cameras in one pass over `asset_details`, looking up a photo only for a camera it hasn't found yet; `searchReadsWhatItFindsNotTheLibrary` bounds their work (#819).
- **Writes never stall image loads:** the image loader looks photos and cached files up on a read-only catalog connection of its own, with prepared statements it keeps, so it never waits for the connection the GUI thread, the pools and local writes share behind one mutex (`imageLookupsRunBesideCatalogWrites`). chitra-sync holds the write lock in its transactions, and writes on the shared connection that can be skipped or retried don't wait for it: the background cache-eviction pass waits at most 100 ms and runs again after the next download (`imageLoadsNeverWaitForSyncWriteLock`). A cached file that is used (shown in the viewer, copied, played) is only noted by the thread that uses it; `m_ioPool` writes its last use on a connection of its own, and eviction spares it until then (`cachedFilesInUseAreRecordedOffTheGuiThread`).
- **Flattened `PhotoRowModel`:** rows are a header per day plus `ceil(dayCount / columns)` tile rows, derived from per-day first-row offsets (`O(days)` to recompute; row lookup is a binary search), never materialized per row. A column change is `O(days)` with inserts or removes at the tail and `dataChanged` for the rest, never a model reset. The timeline's year buckets are built only when the photos or the language change, since nothing in them depends on the columns. A catalog update turns each changed day run into `beginInsertRows`/`beginRemoveRows` at that day's rows plus `dataChanged`; during the signals the model answers `rowCount()`/`data()` from a consistent mix of the old and new snapshots, so `QAbstractItemModelTester` holds. The QML grid captures the photo at the top of the viewport (and the focused tile, if visible) before a column change and restores it afterwards; inserts above the viewport keep visible rows in place. A tile reads its photo from a small `GridTile` value and passes each field on through a typed property, so a refresh that brings the same values re-evaluates nothing it draws. A day header builds no tiles, and an arriving thumbnail wakes only the tile that shows its photo (`ThumbWatchers`).
- **`AlbumsModel`:** the sidebar's two album lists. A sort, a changed count or a toggled folder becomes moves, inserts, removes and updates of the rows concerned, so album rows keep their items and covers. Only a reorder of hundreds of albums resets the list.
- **App state never waits for the disk:** `SettingsStore` reads `settings.ini` once and answers from memory; what the UI changes is on screen at once and saved on `m_ioPool` 250 ms after the last change, in order and in one write, or by `~Backend` on quit. The passes that already run off the GUI thread (the cache limit, the image index) keep their own keys in the same file.
- **QML `ListView`:** Uses `reuseItems: true`, fixed row heights, `Image { cache: false; asynchronous: true }` requesting quantized physical decode buckets (`96..512` px) via the thumbnail URL's `px` query while a zoom gesture or its animation runs and exact on-screen physical pixel sizes (`32..512` px, Q39) once settled (committed together with column reassignments so tiles issue one load per resize/zoom step, and keeping the current texture visible until the exact replacement arrives so tiles never flash blank), and suppresses new decode requests while scroll velocity exceeds a fast-fling threshold. Every row builds its tiles from one shared slot model (`PhotoRowModel::tileSlots`), so a column change creates or destroys only the tiles that differ instead of rebuilding each row; while the change hands the live tiles other photos, each keeps its pixels until the replacement thumbnail arrives (`LoadingThumbnail.holdOnKeyChange`). Tile and compressed-view card sizes adapt dynamically to viewport width, monitor resolution, and DPR (`gridlayout.*`); Days and All Photos remember independent relative zoom factors in `settings.ini` (`ui/days_tile_zoom`, `ui/all_tile_zoom`).
- **Library previews (#105):** `PreviewPreparation` uses one worker and its own catalog connections, scanning asset rowids in bounded batches. It reuses cached thumbnails or interrupted working copies, then requests at most 16 missing `preview_source` images through the existing sidecar thumbnail queue at background priority. A library item whose record lists no thumbnail or medium image is not asked for until a sync brings one (#638). Qt saves aspect-fit 192px JPEGs (quality 60, EXIF orientation and sRGB), and removes only successfully converted working copies. Preview bytes are reserved within the unified cache limit, and preparation leaves one thumbnail worker available for foreground work. Pause, hiding, a full retained-preview budget and auth loss suspend further batches; failures retry only on later refreshes. Once a whole pass had nothing to ask for, the next ones end at once until the [revision](#catalog-revision-migration-026) moves; a removed preview moves it too. The grid reads the local-only `image://chitra/preview/<key>` underlay while normal thumbnails load, sharing the byte-bounded thumbnail memory cache. Thumbnail-cap eviction preserves recognizable pixels before taking its deletion transaction. No new dependency, startup module, per-asset RAM field or timer.
- **`ThumbImageProvider`:** Backed by a bounded `QThreadPool` (e.g. `max(2, cores/2)` threads), strictly honors `QQuickImageResponse::cancel()` when recycled tiles scroll offscreen, converts Display P3 → sRGB via `QColorSpace`, and stores decoded tiles in a byte-bounded `QCache<QString, QImage>`. Since F0.8c the grid reports its live tile count and tile size (`Backend::setThumbnailViewport`) and the thumbnail cache holds about three viewports of decoded tiles (8–128 MiB); viewer images use a separate 96 MiB cache (48 MiB per image, keeping full-size 4K 16:9 and 4:3 photos — Q53) emptied when the viewer closes, and a hidden window drops both. **Neighbour read-ahead (F1.2):** 100 ms after the viewer's photo last changed (longer than a held arrow key repeats), `Backend` hands the provider the display URLs of the two neighbours in the order the viewer steps through (grid sort, album or filter; videos skipped), the one the user last stepped towards first, from the rows already in memory. A Places list isn't read ahead: it keeps copies of its photos, and their URLs, from when it opened. The provider reads them one at a time, each as its own task at the lowest pool priority, so the photo on screen always finds a free thread. One on disk is decoded into that same 96 MiB cache under the key the viewer's own request will use, so a step lands on a decoded image; it is kept only if the viewer is still on the same photo at the same size and it fits beside the photo on screen (counted as the biggest image the cache takes while it still loads) and, for the second neighbour, the first, so it never evicts them (with very large images, only the one ahead is kept). One not on disk is only `fetch_assets` `display` at `normal` priority, dropped if the pair has changed by the time it is sent: the read-ahead never cancels anything, and the sidecar keeps at most two of these waiting or running. `Backend::dropViewerReadAhead()` drops the pair on every step, reload, close and hide, and only a step of the user's reads ahead again; a generation number, checked under the lock that also guards the cache insert, makes a read already under way keep nothing. Zoomed stills add `image://chitra/region/<key>?s=display|original&x&y&w&h` (normalized, oriented): the provider decodes only that rectangle at screen resolution (HEIC tiles via libheif, JPEG clip, other formats refused above 24 MP) and does not keep those frames in the cache; QML frees the replaced detail buffer, so one screen-sized frame stays decoded. libheif is not linked: `regiondecoder.cpp` opens `libheif.so.1` on the first HEIC zoom (warmed on the I/O pool when the original is requested), so startup never maps it or its codecs. The zoomed HEIC stays parsed with its decoded tiles at a power-of-two level (≤ 64 MiB) so pans decode only new tiles; both are dropped when the photo changes or the viewer closes. An unedited iCloud photo whose zoom exceeds the display derivative queues one `fetch_assets` original through `Backend::requestViewerOriginal()` (the region provider never downloads); edited photos never do. `main()` fixes glibc's mmap threshold at 64 KiB (`memory::tuneAllocator`) so freed images return to the OS instead of fragmenting thread arenas.
- **Places tile transitions:** `MapController` retains at most one outgoing tile level in the stable `MapTileModel`, under the current level. The QML view retires it only when all visible replacement images are ready; rapid input reuses that fallback rather than accumulating levels. Retained imagery stays aligned as the camera moves. The minimum camera zoom fits the larger viewport dimension, so the view spans at most one world horizontally and always fits within its vertical extent. Camera latitude is clamped using the viewport height after pan, zoom, fit and resize; longitude still wraps. Closing Places releases both levels.
- **How Places opens (#866):** the box around all located photos comes from `idx_assets_geo` alone, well before the photos are read, and the map is fitted to it. Nothing is drawn until then, so no tile of another view is. Moving the map while the photos are read is kept.
- **Places pins (#854):** photos are grouped in a world-anchored grid that depends on the zoom only. It is built for the view and some way around it, so most pans reuse it; a zoom, or a pan past its edge, goes through the photos once to rebuild it. Positions are kept as 32-bit fractions of the world, which makes that pass, and the count of photos in view on every step, cheap enough for a whole library. A pin is a row of the stable `MapPinModel`, known by its cover photo: while that photo leads a pin on screen, the pin keeps its item and its loaded thumbnail and only moves. Thumbnails are asked for when the set of covers changes, once iCloud connects and when a sync ends, always as the whole list, because a new lookup replaces one still running. A pin's picture has an address that changes with every load of the photos, so an edited photo's new thumbnail replaces the old one in place.
- **Info panel reads on demand (F1.4):** `InfoPanel` (QML `backend.info`) describes the viewer photo, or with the drawer open the focused photo or a multi-selection. What `LightAsset` already holds (dates, size, flags) is shown at once; latitude/longitude and album titles (two indexed lookups via `CatalogDb::loadAssetExtras`), the place name (the shared `Basemap`'s reverse geocoder: its label index costs ~4.8 MB RSS once, then ~8 µs a lookup) and camera/exposure EXIF are read on a one-thread pool. EXIF comes from the cached **thumbnail** JPEG, where Apple keeps Make/Model/Lens/exposure tags (`ExifReader`: a bounds-checked JPEG APP1 reader, ~20 µs a file, no dependency), with the display JPEG as fallback; nothing is downloaded and nothing is stored, so there is no schema change. A 64-entry LRU plus read-ahead of the subject's neighbours means a viewer step finds its details already read, in the same call, so the header never shows a frame of stale or missing text. Nothing runs in the grid while the drawer is closed, or in Places.

---

## 5. Data Model & Two-Tier Cache Schema

SQLite runs with `PRAGMA journal_mode = WAL;`, `PRAGMA synchronous = NORMAL;`, `PRAGMA busy_timeout = 5000;`, and `PRAGMA foreign_keys = ON;`.

```mermaid
erDiagram
    SOURCES ||--o{ SYNC_ZONES : "owns"
    SOURCES ||--o{ ASSETS : "provides"
    SOURCES ||--o{ ALBUMS : "provides"
    MASTERS ||--o{ ASSETS : "referenced by"
    ASSETS ||--o{ CACHE_ENTRIES : "cached as"
    ASSETS ||--o| ASSET_DETAILS : "described by"
    PEOPLE ||--o{ FACE_CROPS : "shown in"
    ASSETS ||--o{ ASSET_FACES : "shows"
    ASSETS ||--o| ASSET_TOWNS : "named after"
    ALBUMS ||--o{ ALBUM_ADDS_WAITING : "awaits"
    ALBUMS ||--o{ UPLOAD_QUEUE : "receives"
    ALBUMS ||--o{ SHARED_POSTS_WAITING : "awaits"

    SOURCES {
        text source_id PK "icloud, icloud_shared or upload"
        text kind "icloud | icloud_shared | upload"
        text label "Display name"
        text config_json "Redacted Apple ID (icloud only)"
        text account_id "Digest of the iCloud account that owns the library"
        int last_opened_epoch_ms "Added time of the newest photo seen in All Photos; later ones are marked new"
    }

    SYNC_ZONES {
        text source_id PK
        text zone_name PK "PrimarySync | SharedSync-..."
        text sync_token "CloudKit changes/zone cursor"
        int total_remote_count "From index-count lookup"
        int initial_crawl_done "0 or 1"
        int last_sync_epoch_ms
    }

    ALBUMS {
        text source_id PK
        text album_id PK "CloudKit CPLAlbum recordName, or the Shared Album's id"
        text kind "album | folder | shared"
        text title
        text sync_tag "The record's change tag; a Shared Album's ctag once its members are read"
        int members_pending "1 while a user album's members are to be read (018)"
        int can_post "1 for a Shared Album the user may post to, set by each listing (021)"
    }

    MASTERS {
        text source_id PK
        text master_id PK "CloudKit CPLMaster recordName"
        text filename "Decoded from filenameEnc"
        text item_type "image | video"
        int width
        int height
        text original_checksum
        text thumb_checksum
        text medium_checksum
        text resources_json "Resource metadata (NO expiring URLs)"
        int is_deleted
    }

    ASSETS {
        text source_id PK
        text asset_id PK "CloudKit CPLAsset recordName, or u<id> for a queued upload"
        text zone_name "PrimarySync | SharedSync-..."
        text master_id FK "Joins MASTERS.master_id"
        int capture_epoch_ms "UTC capture timestamp"
        int tz_offset_sec "Capture timezone offset"
        int local_day "YYYYMMDD in capture-local time"
        int added_epoch_ms "Compared with last_opened_epoch_ms to mark new photos"
        int is_favorite "0 or 1"
        int is_hidden "0 or 1"
        int is_deleted "0 or 1 (in Recently Deleted, or gone from iCloud)"
        int in_recently_deleted "1 while iCloud still holds the deleted photo (016)"
        int expunge_epoch_ms "The record's dateExpunged as sent, 0 = not sent (016)"
        int is_live_photo "0 or 1"
        int has_adjustments "1 if edited derivative preferred"
        text edited_checksum "Checksum of adjusted JPEG derivative"
        real latitude "NULL when unknown"
        real longitude "NULL when unknown"
        int duration_ms "Video runtime, 0 = unknown"
        int media_kinds "Bitmask of media types (008)"
    }

    ASSET_DETAILS {
        text source_id PK
        text asset_id PK "Camera, keywords and usage columns: Asset details, below (017)"
    }

    PEOPLE {
        text source_id PK
        text person_id PK "CloudKit CPLPerson recordName: People, below (019)"
        text full_name "Empty for most people"
        text display_name
        text merge_target "The person this one was merged into, or empty"
    }

    FACE_CROPS {
        text source_id PK
        text crop_id PK "CloudKit CPLFaceCrop recordName (019)"
        text person_id "May arrive before the person does"
        text checksum
        int cached "1 while the file is in faces/"
    }

    ASSET_FACES {
        text source_id PK
        text asset_id PK "The photo: Faces confirmed in Apple Photos, below (020)"
        int n PK "Its place among the record's faces of people, from 0"
        text person_id "CPLPerson recordName; may since be merged into another"
        real center_x "0..1 from the left"
        real center_y "0..1 from the top"
        real size "iCloud's number, a share of the picture"
        text not_person_id "Whom somebody said it is not, or empty"
    }

    ASSET_TOWNS {
        int asset_row PK "assets.rowid: Towns, below (023); derived, filled by the app"
        real latitude "Where it was named; counts only while the photo is there"
        real longitude
        text town "The city of Basemap::nearestPlaceName, or empty"
    }

    PENDING_DELETIONS {
        text source_id PK
        text asset_id PK "A live photo iCloud reports deleted (015)"
        int held "0 = a sync is still counting, 1 = waits for the user"
    }

    CACHE_ENTRIES {
        text cache_key PK "checksum or asset_id:tier"
        text tier "preview | preview_source | thumb | display | original | video"
        text rel_path "Sharded relative path on disk"
        int size_bytes
        int last_access_epoch_ms "Used by originals LRU evictor"
    }

    UPLOAD_QUEUE {
        int upload_id PK "Its placeholder is the upload asset u<upload_id> (011)"
        text path "The file on this computer"
        text album_id "A user album to add the photo to, or NULL"
        text post_album_id "A Shared Album to post the photo to once uploaded, or NULL (025)"
        text state "held | queued | failed"
        text error_code
        int created_ms
    }

    ALBUM_ADDS_WAITING {
        text album_id PK "A user album (022)"
        text asset_id PK "A Shared Library photo without its Personal-zone record yet"
        int queued_epoch_ms
    }

    CATALOG_REVISION {
        int revision "One row. Moved by triggers: Catalog revision, below (026)"
    }

    SHARED_POSTS_WAITING {
        text album_id PK "A Shared Album (025)"
        text asset_id PK "An uploaded photo whose post waits; gone right before the post is sent"
        int queued_epoch_ms
    }
```

### Catalog revision (migration 026)

When a sync goes idle the app reads the grid, the counts, the album list, the open map and the photos
without a preview again, because a changed row keeps its rowid and a write may come from any process,
announced or not. Most syncs bring nothing, so each of those reads first asks `CatalogDb::revision()`, in
the same read transaction, and keeps what it has while the number is the one its last complete read saw. A
read in which any statement failed (`CatalogDb::readFailed()`) or that was superseded isn't remembered, so
the next one repairs what it left out, and a write that lands during one moves the number past it. After a
start each has to read once.

Triggers move the number with each row inserted, changed or deleted in `assets`, `masters`, `albums`,
`album_assets`, `sources`, `people`, `face_crops` and `pending_deletions`, and with two kinds of
`cache_entries`: each removed `preview`, and each new `thumb` stored under an iCloud photo's own name, which
is one whose record listed no picture to make a preview of. No writer has to remember it, and what every
sync and download writes (`sync_zones`, other cache entries) leaves it alone, which `PRAGMA data_version`
would not. An upsert that finds the same values writes no row, so it doesn't count. When one of these reads
starts to use another table, that table needs its three triggers in a new migration;
`everyTableTheAppShowsMovesTheRevision` fails until it has them. It also fails for a table that `src/`
names and that has neither those triggers nor a place on its list of tables these reads never use, and for a
migration that rebuilds a table and so drops its triggers. `whatAnUnmovedRevisionKeepsIsWhatAFreshReadShows`
makes random writes to every column of every table and checks that what these reads give doesn't change
while the number stands still. `total_changes` counts what triggers write
too: the sidecar counts its rows with `_rows_written()`. SQLite guards each statement that fires a trigger
with a savepoint, which one asset and its indexes spill to a temporary file, so what writes these tables in
bulk puts many rows into a statement (`_insert_rows()`).

### Media types (migration 008)

`assets.media_kinds` holds one bit per sidebar media type. The sidecar derives it from
the CPLAsset and CPLMaster records it already downloads, so it costs no extra requests.
The encodings come from a read-only probe of iCloud's own smart albums: each album's
members carry the value below. Bits are never renumbered; new ones go on top.

| Bit | Media type | Source |
|---|---|---|
| `1 << 0` | Videos | master `itemType` is a movie |
| `1 << 1` | Live Photos | the Live Photo detection sync already does |
| `1 << 2` | Portrait | `adjustmentRenderType & 0x2` (iCloud's `DEPTH` smart album; see below) |
| `1 << 3` | Panoramas | `assetSubtypeV2` (or `assetSubtype`) = 1 |
| `1 << 4` | Time-lapse | `assetSubtypeV2` = 101 |
| `1 << 5` | Slo-mo | `assetSubtypeV2` = 100 |
| `1 << 6` | Bursts | `burstFlags` is non-zero |
| `1 << 7` | Screenshots | `assetSubtypeV2` = 3 |
| `1 << 8` | Animated | master `itemType` = `com.compuserve.gif` (GIFs) |

Portrait has no subtype or documented field. In probes of two libraries, every sampled
member of the `DEPTH` smart album had bit `0x2` of `adjustmentRenderType` set and no
non-member did, so sync uses that bit (owner decision Q28). If Apple changes it, the
Portrait row shows the wrong photos until sync follows.

iCloud's Animated album also holds Live Photos with a Loop or Bounce effect; no record
field marks those exactly, so Chitra's Animated shows GIFs only. Selfies are not
offered: iCloud accepts a `SELFIE` smart album key but never returns members, so the
classification doesn't reach the web.

Migration 008 sets the video and Live Photo bits from columns the catalog already has.
Zones synced before it get the rest from a one-off, resumable `records/lookup` pass
over their assets (plus the masters of `.gif` files), tracked in
`sync_zones.media_kinds_backfilled` / `media_kinds_backfill_rowid`; the pass keeps the
video and Live Photo bits. Fresh crawls store every bit directly and skip it.

This pass, then the one for [asset details](#asset-details-migration-017), run last in a
sync, after `idle`, and give way: a sync requested meanwhile is queued, the pass stops at its
next batch with the cursor saved, and goes on at the end of that sync. The iCloud menu shows them
(`background_progress`), but they never count as a sync. The [people](#people-and-face-crops-migration-019)
and [faces](#faces-confirmed-in-apple-photos-migration-020) passes come after them. Both ask only for the
fields they read. pyicloud rejects a whole response over one value it can't parse, so an
unrelated field could otherwise fail the same batch at every sync. Media types show in the
sidebar, so their pass still sends `catalog_batch`. The UI reads those like any other batch,
and the whole view once at the `idle` a pass always stops with, also when it gives way.

Only zones whose crawl is done are backfilled. The checkpoints that `sync_zones` keeps next to
the real zones (`PrimarySync:AlbumMembers`, `PrimarySync:AlbumRelations` and its `…Seen`, `SharedStream:v2`)
have no assets, so those from before 008 or 017 keep the flag at 0; nothing reads it.

### Asset details (migration 017)

`asset_details` holds what iCloud's records say about a photo and nothing on screen needs
at load: camera, lens and exposure, altitude and direction (the binary plist in CPLMaster
`mediaMetaDataEnc`), keywords, burst flags, and view, play and share counts and dates
(CPLAsset; the counts only in the Personal library). Every field is optional: one that is
missing or malformed is stored as the column's default and never fails the sync. Assets
that share a master each get a row. Shared Albums have none of these fields and no rows.

Sync writes the row in the transaction that writes the asset. A change to details alone is
not counted in `catalog_batch`, so the UI doesn't reload for it. A deleted photo keeps its
row, as it keeps its `assets` row; removing the library removes both. An upload's row comes
with the next delta, because pyicloud reads uploads back without these fields. `LightAsset`
doesn't carry them.

Zones synced before 017 get their rows from a resumable `records/lookup` pass like the one
for media types, after it, tracked in `sync_zones.details_backfilled` /
`details_backfill_rowid`. It asks for each asset and its master in one request. An asset is
passed over if its record or its master doesn't come back (deleted, or an error
that a retry won't fix), so what a delta stored is never replaced by defaults.

The UI reads the bits only in SQL: a media-type view (`Backend::activeView` keys in
`kMediaKindViews`, `src/catalogsnapshot.h`) is a `CatalogFilter.mediaKinds` load like
Favorites, and the sidebar counts come from one pass on the loader thread
(`CatalogDb::countMediaKinds`). `LightAsset` doesn't carry them. Recently Added
(`recent`: `added_epoch_ms` since the start of the day 30 days ago) and Edited
(`edited`: `has_adjustments`) are filtered views the same way. All three cover the
whole library, like their counts, so opening one drops an active source. The backend
owns Recently Added's cutoff and moves it on when the day has changed by the time the
window is focused, `R` is pressed or the row is picked (no timer). Their sidebar counts,
and the new-photos count, read partial indexes from migration 009 with `INDEXED BY`,
because SQLite's planner otherwise picks the `is_deleted`/`is_hidden` sort index and
scans every row.

### People and face crops (migration 019)

`people` and `face_crops` hold the people iCloud Photos knows and the reference picture(s) it
keeps of each: a 256x256 JPEG, at most 64 KB. Most people have no name. iCloud doesn't say
which photos a person is in. Both record types (`CPLPerson`, `CPLFaceCrop`) exist only in the
Personal Library's zone, and no index lists them: they come from `changes/zone`, which can be
asked for them alone (`desiredRecordTypes`). The app keeps only the few people with a name in RAM
(`CatalogCounts.people`, read with the sidebar's counts); face pictures are decoded when
[People](#people-in-the-app-466) shows them. A merge is stored as
sent (`merge_target`) and resolved by the reader, so a split in iCloud undoes it.

**Reading.** One pass does the first reading and every later update. It runs late in a sync,
after `idle` (only the faces' comes after it), stores each page with the position after it (`sync_zones.people_sync_token`, apart
from the photos' own token), and gives way like the passes above. `people_backfilled` is 0 while
there is something to read or download. The photo delta receives these records too, but
pyicloud passes on only their names, so the delta sets the flag back to 0 before its token
moves past them, also for a deletion of someone or something stored here. A crawl does the same, because it sees no changes. A sync in which no person
changed sends nothing extra; a page that changes someone who has a name, or was merged
into someone who has, counts as a catalog change (`catalog_batch`), and so do the new pictures of such people, once a page.
Most people have no name and the app shows none of those, so it isn't told of them: it would read all its counts each time.

**Files.** Crops are downloaded in the same pass, four at once at most, from the URL in each record,
or after a `records/lookup` if that expired. The workers only ask, each time with a copy of the
account's session that is never saved; the sync's own thread writes the files and the catalog, and
nothing once the session is replaced or signed out. A pause keeps the crops already under way. The
file's name comes from the crop's id, so a new version replaces the old one. Crops have no
`cache_entries` row: they don't count toward the cache limit and are never evicted, since they are
small and matching needs all of them. If the user deletes the `faces/` folder, the next sync
downloads them again. A crop iCloud has no file for (HTTP 4xx, except throttling and timeouts) is
passed over until something about people changes. After three other failures the pass stops until the
next sync, which tries those crops last. After one throttle (a 429, or a 503 that says how long to
wait) it asks for nothing more, and no people pass starts for as long as iCloud asked (30 s if it
doesn't say, 5 minutes at most).

**Deleting.** A crop goes, file first, when iCloud reports it or its person deleted, or when the
library is removed or replaced. Nothing else deletes people: not a failed or refused request,
signing out, an answer without them, or a position iCloud no longer accepts (the pass then reads
from the start and only adds and updates, so a deletion missed meanwhile stays).

### Faces confirmed in Apple Photos (migration 020)

`asset_faces` holds the faces somebody confirmed or corrected in Apple Photos (#695): who is in
the photo and where, and whom a corrected face is not. Few photos have any, and they are read on
demand. Pets' faces are left out. They come from the `faces` field (ENCRYPTED_BYTES, a protobuf
message) of the photo's `CPLAsset` in the Personal Library's zone; `records.py` reads it
(`_confirmed_faces`), and bytes that aren't such a message hold no faces for that photo. iCloud
counts the centre's y from the bottom; the table counts from the top. A Shared Library photo has
its faces in the record of the same name that iCloud keeps of it in `PrimarySync` (the photo delta
passes it over: it has no master), so they are stored under the Shared Library photo's
`asset_id`. Shared Library zones aren't read for faces: two records of one name would each replace
the other's rows.

**Reading.** A pass like the people's: last in a sync, after `idle`, from `changes/zone` with
only `CPLAsset` records and only the `faces` field, each page stored with the position after it
(`sync_zones.faces_sync_token`), and giving way like the passes above. It is the
`faces` phase of `background_progress`, after `people`: the app looks at new pictures of people
when the people pass ends, and the first faces pass can take long. Each record in a page
replaces its photo's rows, so a record without the field takes them away. `faces_backfilled` is 0 while there is something to read: migration 020 and a crawl
leave it so, and a photo delta that changes or deletes a photo in `PrimarySync` sets it back to
0 before its token moves on. The first reading goes through every photo record, which takes many
minutes for a large library; later ones go only through what changed. A position iCloud refuses is dropped and the next pass reads from the start, which
replaces rows and deletes none it isn't told of. The app is told once a pass, if any photo's
faces changed (`catalog_batch`).

**Deleting.** A live photo's deletion is left to the photo's: when it is gone for good (deleted,
and not in Recently Deleted as the last listing of its zone's Recently Deleted said; a photo
deleted before migration 016 waits for one), its faces go when the deletions are settled or the user
applies the ones the mass-delete guard held, so the guard holds them too. The app hears of
those rows, but a sync's answer (`sync_ended`) doesn't count them as changes. A pass stores no
faces for a photo already gone for good, though the Personal zone's record of a Shared Library
photo may outlive it. A deletion in the faces' feed takes a record's faces at once if no photo
that is live or in Recently Deleted has its name: faces can come before their photo does, so rows without a photo are
otherwise kept. Removing or replacing the library deletes them all.

### Library switcher (Both, Personal, Shared)

`CatalogFilter.library` narrows any grid view to one of the account's two libraries, so a
new view gets it by loading through the filter. Shared means `zone_name` starts with
`SharedSync`; everything else is Personal, including a waiting upload's placeholder,
which has no zone yet. Shared Albums (`icloud_shared`) belong to neither library:
`viewLibrary()` exempts their views, and their sidebar counts never change.

Both runs the queries as they were. The other two would have to look up every photo's
row to learn its zone, so migration 014 adds a partial index of only the visible Shared
Library photos, carrying the columns the counts need. Shared is counted from it, and
Personal is always everything less Shared. Accounts without a Shared Library have an
empty index.

The switcher exists only while the catalog has a visible Shared Library photo
(`CatalogDb::hasSharedLibrary`, one index probe per load). Without one,
`effectiveLibrary()` reads the choice as Both, so nobody is left with an empty grid and
no control to change it. The choice is app state (`ui/library` in `settings.ini`), goes
back to Both when another account takes over the library, and applies on the loader's own
connection so the first frame is already filtered. The thumbnail disk projection stays
on the whole library (`CatalogCounts.wholeLibrary`), because that is what gets cached.

### Command-line reads (#18)

`chitra search|info|albums|people|stats` run in the `chitra` binary before any GUI object exists
(`cli::isCliInvocation`): no window, sidecar or network. `query::Catalog`
(`src/catalogquery.*`) returns JSON and `src/clicatalog.cpp` parses and prints. The
catalog is opened with `query::Catalog::open(…, Upgrade::WhenAlone)`
(`CatalogDb::upgradeAndOpenReadOnly`), which never creates it, upgrades an older one when nothing else uses
the library ([who migrates](#schema-migrations-f03), #704) and refuses a newer one. It reads on a
read-only connection. (SQLite may leave an empty `-wal` and a `-shm` beside a WAL database that no one else has open.) Hidden and deleted photos are excluded in
every query. Filters that no index covers (camera, lens) scan the visible assets once,
looking each one's details up by primary key.
`--no-location` keeps only photos that lack a latitude or a longitude, so it can't be used with `--place` or `--near`.
`search` orders by capture day and time, newest first; `--oldest` (`oldest` in MCP) is the
exact reverse, from the same index, and with `--person` replaces the surest-first order.
`stats --by month|day` lists its groups in date order; the other groupings by count.
`--by state` and `--by country` ask `Regions` (below), `--by place` asks `Basemap::nearestPlaceName`, as the `place` of
`search` does; each is an SQL function called for every photo (`chitra_state()`, `chitra_country()`, `chitra_place()`).
`--by person` and `--person` [read the index](#reading-the-index-559-560).

`--place` may be repeated, and a photo in any of the places matches, as places typed together in the search field
do (#697). A name that is a town of `asset_towns` (#744, below), whole, ignoring case and accents, matches the photos
named after it, as the field's town chip does, unless it names a country or state with a photo in it
(`Catalog::townsCalled`, #788); otherwise `Catalog::resolvePlace` reads it.
`--place` with a country or state matches its outline: `Regions` (`src/regions.*`) reads
the embedded `share/regions/world.crg` on first use (about 15 ms and 8 MB; the GUI only
for the search field in Places, off its main thread, until Places closes), and is called
from SQL as `chitra_in_region()` after a bounding-box prefilter on `idx_assets_geo`, so totals and pages come from the same query. A country is the union of
its states. A point outside every outline belongs to the nearest one within 15 km:
simplified coastlines and GPS drift put beaches and piers in the sea.

Names match whole, or else by their beginning (`matchesPlace` in `src/placedata.h`), unlike
the map's own search field, which lists every place that contains the letters while you type
(`Basemap::searchPlaces`). `MapController::searchPlaces` adds the state and country each result
is in, and lists a town that the map data has twice (Natural Earth and GeoNames, or GeoNames
alone) once. A name that is no country, state or city label is looked up in
`Places` (`src/places.*`), which reads the embedded `share/places/world.cpl` on first use
(about 10 ms and 2.6 MB; the GUI never does): parks, islands, lakes and other features by
outline, tested in SQL as `chitra_in_feature()`, and other names of cities, at the position
of the map's label. Features can overlap and have no 15 km margin; the build tool widens them.

`chitra index` and `chitra search --text` (`src/cliindex.cpp`) run the
[image index worker](#image-index-435-445) with the app's data and cache folders: `uv` from
`PATH`, and the script beside the binary's `share/chitra`, in the source tree or under
`/usr/share`. `CHITRA_INDEX_WORKER` replaces that whole command prefix (split like
`QProcess::splitCommand`), which is how `tests/test_cli_index.py` runs without uv or the
model. The worker gets its own session, so Ctrl+C reaches only `chitra`, which passes one
SIGTERM on and waits; if `chitra` itself is killed, the kernel sends that SIGTERM.
`chitra index` exits with the worker's code, or 1 when the worker could not start or ended
without its JSON.

`src/indexworker.*` holds how the worker is found and started, for the command line and for
[the search field](#search-in-the-app-465).

A search by content, and how many photos each person is in, is answered [in this process](#reading-the-index-559-560);
only a description needs the worker, for its vector (`embed`).

`chitra export` and `chitra show` (`src/cliexport.cpp`) read the catalog the same way.
`export` copies files that `CacheManager` resolves inside the cache. The rest it
[downloads](#downloads-for-the-commands-500-619), eight asked for at a time, and copies each
as it arrives, before the cache limit can evict it. It never starts the app. An `original` is
only exported from a cache entry under the original's checksum: when iCloud lists no
original, the sidecar caches the next best version under the photo's own key instead.

### Downloads for the commands (#500, #619)

`export`, `index --fetch` and the MCP server's `get` connect to the library's sidecar as guests
(`src/clifetch.cpp`, on the same `ICloudSource` as the app, which runs `chitra-sync start` when none
listens) for the length of one request, whether or not the app runs, and never ask the app. The command still never talks to Apple. That makes it
a *guest* of the library's sidecar, which
resumes the saved session for it, downloads and looks up links, and refuses it every other
command but [a sync](#reads-that-sync-621): a guest can't sign in, send a code or write to iCloud, and what the app's start
picks up (held uploads, a library removal, held deletions, stale partial downloads) waits for the
app. Resuming asks iCloud only whether the session is still valid: the first download or link that
needs the libraries opens them, and the only thing recorded in the catalog for a guest is the
files it cached. An answer that needs the user ends the whole
request with one reason that names the fix; nothing is tried again.

**Not on every file system.** The sidecar needs file locks and sockets in the data directory.
Elsewhere neither the app nor a command syncs or downloads (#661): the app shows its photos read-only
and says the library's drive can't sync it, a command says the folder can't be shared, and the
index ends its downloads as `not_shareable`. SQLite's WAL mode, which the catalog needs, wants
local locking anyway; until #661 the app served itself there, a second path for a rare setup.

### Reads that sync (#621)

A command that answers from the catalog, and so each such tool of the MCP server, looks at when the last sync was
(`freshness()` in `src/clisync.cpp`): one row of `sync_zones`. Within `kSyncEverySec` (5 minutes) that is all it costs. After
that, it starts `chitra-sync sync` detached and answers from what is there. That short process asks the library's server for a sync,
starts one if there is none, and ends. Nothing waits for the sync, which
the server finishes by itself, albums included, and then ends. Nothing is resident, and nothing starts it but a read.

- **At most one, and not again at once.** The sidecar has the last word: it counts the app's syncs too, and makes one of two that
  are asked for at once ([protocol](sync-protocol.md#a-guests-sync-v20)). To save a process, a read first asks the socket whether a sync
  runs, or sees that a server is being started. The server notes in `sync-attempt` why a sync came to nothing, and reads start none
  for the same 5 minutes after that.
- **`chitra sync`** waits as a guest, like the downloads above, and tries whatever that note says. If its timeout runs out before the
  session was resumed, it leaves the request behind as a read does. While no server runs,
  it sees by itself that the last sync was recent: starting one would have Apple check the session for nothing.
- **A refused session is asked once.** The sidecar leaves `sign-in-needed`, and while that is there neither a read nor
  `chitra sync` starts anything, nor does a download for a command (`Fetcher::start`). Only a sign-in in the app, or a session that works again there, removes it. The same goes for a pause, a removal and `CHITRA_OFFLINE`.
- **The index** catches up as after the window: once the sync it waited for has ended, `chitra sync` starts `index-after-close`
  under the same conditions (`startAfterSync()`), unless the app is open, which looks for itself. A sync that a read started, or that
  outlived `--timeout`, is followed the same way (#759, Q73): the command starts `index-after-close --after-sync` if the settings allow
  a run, and waits for nothing: whether the app is open is asked of the server only after the sync. That process takes the lock, waits for the `chitra-sync sync` it was given to
  end, and then as a guest for the sync's `sync_ended`, if one reads the photos' changes or is to, as `status`'s `sync.reading`
  says: also one queued behind a pass, or owed until the session opens (`cli::waitForSync()`). Its `sync_start`
  has an `unless_within` that makes every earlier sync recent, so it joins one and starts none, and it starts no server
  either. Then, if the last sync is recent, it runs as after `chitra sync`; else it ends. While it waits it reports the phase `sync`,
  which `chitra status` shows as waiting, not indexing, and `indexafterclose::stop()` ends it as any run. A sync without the app
  downloads no thumbnails, so a photo that arrived this way has no image here. The index's `Thumbnails` step downloads them
  (#650): `larger thumb` lists every photo without a thumbnail or larger image, with a preview or none, within the
  thumbnail share of the cache limit, and the build that follows each batch looks at them for everything, their description too.
- **`not_indexed`** costs a search by description or likeness next to nothing: each build leaves in the index's
  `meta` how many photos it lacks (`lacking`) and the catalog's highest rowid (`newest`), and only the photos above that are
  counted. The index's `lacking` table holds the IDs behind the number, so that a photo is added or taken off once, whatever
  happened to it since. A `build --photo` keeps all this right for the photos it names and those that are new. For the
  others it is an estimate between builds of all: a photo hidden or deleted meanwhile still counts, one unhidden, restored or
  edited doesn't.
  It counts vectors, so `--ocr` and people leave it out: text and faces are looked at after those.

**One sidecar per library (#617).** One server process serves the app and every command, over
the socket `chitra-sync.sock` beside the catalog. Each client connects to it itself (`ICloudSource`
in `syncbridge.cpp`, #661), and when nobody welcomes it runs the short `chitra-sync start`
(`starter.py`), which starts the server in a session of its own so that it outlives its starter,
and exits once it listens. So no Python process runs per client. The server holds a lock on `chitra-sync.lock` from before it opens the
catalog until its process is gone; the kernel releases it even after a crash. A server on its way
out takes no more clients, and a `start` that comes then waits for the lock without polling, and
stops waiting when whoever started it closes its stdin. The server ends when it has neither a
client nor work it may do without one. The clients' commands run one at a time (`hub.py`), and an answer goes to the client that
asked. A download two clients want is done once and answered to both, and one of them giving up or
leaving doesn't cancel it for the other. The app gets its whole start also on a server that a
command started. When it leaves, its video and downloads stop, whether or not a command stays. [sync-protocol.md](sync-protocol.md#one-server-several-clients)
has the details.

**Work after the window has closed (#620).** With `icloud.work_after_close` on, a running sync with its
passes, the released uploads and posts to a Shared Album (#632) go on when the app leaves. `SyncServer.works_alone()` is the one
place that says whether anything is left to do without a client. A sync that a command asked for is, until it has read the albums, whatever the setting says (#660); without the app,
its passes then go on too if the command read the setting as on (`work_after_close` of `sync_start`, #707; a
settings file it can't read counts as off), so a pass that a command's sync interrupted, or that the window left owed,
ends without the window. That keeps the server for the sync only (`_guest_passes_go_on`): uploads that the window left
waiting go on only by its own setting (`_app_work_goes_on`). The hub asks it when a client has gone and
whenever a sync, the upload queue or a `shared_album_add` ends, so nothing polls. Paused, signed out, or with a library removal
under way, everything stops as the app leaves. A refused session ends the work, whatever request was refused: nothing signs in or asks again
without the app. A sync without the app queues no thumbnails, and an upload doesn't seed the
cache, because the app keeps the cache limit. The sidecar then removes a pasted image it has uploaded, and
keeps an upload that missed its album as failed. While nobody is connected the log, and any `error` event, goes to
`chitra-sync.log` beside the catalog (redacted like all of it, 0600, 256 KiB and one older file).

`chitra status` and `chitra stop` (`clistatus.cpp`) ask the server over its socket without becoming a
client (`syncserver.cpp`), so they never start one; without a server, `status` answers from the
catalog and from `sign-in-needed`, a file beside it that says a sign-in is due. `stop`
waits on a pidfd until the process, and with it the lock, is gone.

The server compares the build id of the sidecar's files on disk (the version, and a checksum of their names,
sizes and times, about 30 µs) with the one it started with, whenever a client or a sync request comes. So a
server that was left running by an update ends instead of welcoming the next client, whose `start` starts one
of the new build, which goes on from what the catalog says.

Before each request the command checks `mayLeaveApp`: a hidden, deleted (also one still held) or
unknown photo is neither downloaded nor linked to. Its downloads (`priority: "export"`) wait behind
everything the window waits for, and leave it a viewer worker while the app is connected. At most four
run at once, however many commands ask, and each `records/lookup` covers up to 25 of them (#826); so that
those fill up, a command has 28 requests out at a time.

The sidecar records downloads as it does for the app, so a file counts as last used when it was
downloaded, and copying it doesn't count again. It tells the app of each file it downloads for a
command, which shows it and applies the cache limit as after a download of its own. While no app
runs, the command does that with the app's own pass (`src/cachepass.cpp`), 3 s after a download
and at the end. That pass spares the files `get` answers with, which the client reads next, and
is left to the app while `config.toml` can't be read. A command without a session bus can't see
the app and makes its pass even beside one: that is safe, because a pass only removes what is
over the limit, the files used longest ago first. The catalog connection the command reads photos
with stays read-only.

What it needs to be signed in is the session folder in the data directory. The desktop keyring
is asked only for the Apple Account of a sign-in made by a version that kept it there, and only
until the app has started once since.

### MCP server (#434)

`chitra mcp` (`src/climcp.cpp`) is a Model Context Protocol server on stdin and stdout,
one JSON-RPC message per line, headless like the other commands, single-threaded and gone
when stdin closes. It speaks the handshake-based protocol (2025-11-25, 2025-06-18); newer
clients find no `server/discover` and fall back to `initialize`. A tool is a command (`propose_album` is
`propose album`): its
arguments are turned into a command line, `cli::capture` runs it, and its `--json` output
is the result, so the rules above (hidden photos, limits of what is read or started) hold
without a second implementation. A new tool is a line in `kTools` with its parameters.
`chitra mcp --read-only` (#597) serves only the tools whose `readOnlyHint` is true: the others are left out of
`tools/list`, and calling one gets the answer an unknown tool gets. Resources can only be read, so they stay. So does
`get`, which can download into the cache but opens no window and writes nowhere else.
Because calls run one at a time, a long `export` download or an unanswered proposal delays
later requests. Codex
passes servers a bare environment, so the server derives `XDG_RUNTIME_DIR` (for the
session bus) and the Wayland socket when they are missing.

**Photo files as resources (#486).** A client that can't read this computer's folders gets
files through the protocol. The server advertises `resources`, with one template,
`chitra://asset/{id}/{size}` (the id percent-encoded; `thumb`, `preview`, `medium` or
`original`, as `export` names them). `resources/list` is empty, because a library is too
large to list. The `get` tool is the one tool that is not a command line. It shares
`export`'s first step (`cli::fetchFiles`: the cache lookup, the hidden and deleted
exclusion, the downloads and their timeout) and, where `export`
copies each file, returns a `resource_link` to it, and for `thumb` and `preview` the first
20 pictures inline as `image` blocks (none over 1 MiB). A link carries the file's name as a third path
segment, because clients name the file they save after the URI's last segment; a read
ignores it. `get` lists the files only when its downloads are over, in the order asked for,
and looks each photo up once more then: the wait can take minutes, and one hidden or deleted meanwhile is reported as
not found, with no link and no picture.

`resources/read` looks the photo up again (`Catalog::find`), so one hidden or deleted since
`get` is refused like an unknown id (`-32002`), and answers with the cached file as one
base64 `blob`. It never downloads: the server handles one request at a time, so a file that
isn't cached fails at once with "call get first" instead of holding up every later request.
One read is one JSON-RPC message with no ranges, so a file over the read limit is refused, by
`get` (`too_large`, with its size) and by a read. The limit is 50 MiB, the largest blob the
client this was built against (Hermes Agent) accepts. Whoever starts the server can lower it
(#504): `chitra mcp --max-read-mb`, else `CHITRA_MCP_MAX_READ_MB`, in MiB from 1 to 50. The
server can't know what its client accepts and MCP gives a client no way to say, yet a read
that fails at the client leaves the agent with a link it can never read and no other route:
over HTTP, Hermes refuses a response over 10 MiB, which base64 makes a file of about 7.5 MiB.
With the limit lowered, those files are sorted into `too_large` here, where an iCloud link can
be offered (below). The `get` and template descriptions state the limit in force. It is a flag
and a variable, not a `config.toml` setting, because it belongs to one server and its client:
the server behind a bridge gets less while an agent on this computer keeps 50 MiB.

The catalog does not record a file's size, so `get` learns that a photo's original is too
large only once it is in the cache; for a video it asks iCloud first (below). The base64 is written into the reply as it is sent, not held as a
JSON value.

**Links to files too large to send (#490).** For an original over the read limit, `too_large`
carries the signed link iCloud itself issues, for the agent to download from directly: `url`, `expires`
when known, and the `name` to save it under, or `no_link` with the reason. `get` checks
`mayLeaveApp` and has [the sidecar](#downloads-for-the-commands-500-619) look the
link up ([`asset_link`](sync-protocol.md#links-to-originals-v15)). An uncached video asked for
as `original` is looked up before any download, and one over the limit is never downloaded to
this computer. Any other file gets its link once it is found too large.

This is the one place an Apple URL leaves the sidecar. A remote agent has no other way to a
large video: one message can't carry it, and Chitra opens no port to serve it from. The link is
a key to that one file for anyone who has it, and it ends up in the agent's conversation. Its
lifetime is iCloud's (15 minutes observed, and refused with HTTP 410 once past); Chitra can't shorten it or tie the link to whoever
asked. So every link is looked up afresh, only when `get` is asked for that file, and is never
logged or stored. Links are the last thing `get` fetches: one it already holds when the same
call goes on to download other files is looked up again afterwards, because those downloads
take minutes. A sidecar that gives no answer is not asked for the rest. A photo hidden or deleted
while any of that goes on gets no link: `get` looks every such photo up once more before it replies. That closes
the wait, not the link: one already handed out works until it expires. There is no `resource_link` for it, because a client would try to read that
through the server. Files that fit in a message, the other sizes, Shared Albums, `export` and
the command line get no links.

### Album proposals

`chitra propose album` (`src/clipropose.cpp`, #436) lets a script or an AI agent suggest an
album without being able to write one. It calls `org.chitra.Library.ProposeAlbum(s title,
as ids, a{sv} platform_data) -> s` on the running app, starting it first if needed, and waits
for as long as the user takes, or for `--timeout` seconds; the app carries on either way. The
`propose_album` MCP tool waits 240 s by default, because agents give up on a call after minutes. The reply is the JSON object `--json` prints, and it is sent when the
proposal ends: created, cancelled, failed or refused.

`AlbumProposal` (`src/albumproposal.*`) holds the one proposal in memory; nothing is stored. It
checks the ids on the I/O pool (`CatalogDb::albumCandidates`), then opens
`AlbumProposalSheet.qml` through a `Loader`. Only the sheet's Create button leads to a write:
`album_create`, then one `album_add` with exactly the photos shown. No method on the bus can
confirm. The title comes from another program, so it is limited to 255 characters without
control characters or line breaks and shown as plain text, in four lines at most. A second proposal is refused while one is open.
Without `canAlbums` nothing is sent: the proposal is refused with the reason, or, while the
app is still connecting, the sheet shows with Create turned off. If the connection fails
(`libraries_failed`) or is lost while it asks, the proposal ends as `not_connected`, because
the sheet covers what could reconnect. Quitting answers an open
proposal as cancelled. The two writes are separate, so an app that quits between them can
leave the album empty.

### Adding to albums

`AlbumPicker` (`src/albumpicker.*`, `backend.albumPicker`, #573) adds library photos to an
album the user picks, or to a new one. `open()` takes the viewer's photo, the selection or the
focused photo (not in Years or Months, which don't show it), checks the ids as a proposal does, and keeps them with the albums offered until
the sheet closes, so a sync or another selection changes neither. `AlbumPickerSheet.qml` is
loaded while it is open. Only a row in it (`album_add`) or its Create button (`album_create`,
then `album_add` if there are photos) leads to a write; the menus, `A` and the buttons only open it.

Dragging photos onto a sidebar album (#574) is the other way in: `Backend::dropDragOnAlbum` adds
what was fixed when the drag began (the selection if the pressed photo is in it, else that photo,
or the viewer's) through `AlbumPicker::addDropped`, with the same checks and no sheet. A drop on a
Shared Album the sheet would offer (#779) stops short of that: the picker stays asking with
`dropPost` set, and the sheet opens at its Post step, so Post alone sends, as below.

Files dropped from other apps on a Shared Album that takes posts, imported into one or pasted while
one is open, are uploaded first and then posted (#670, Q74): a Shared Album keeps only a screen-size
copy, so the library is what keeps the full-quality file. `UploadController` always asks first (Post,
or Cancel, which sends nothing; no Undo window), then sends one `upload` with `post_album_id`. Once
iCloud holds a photo, the sidecar keeps its post in `shared_posts_waiting` (migration 025), in the same
transaction that removes its queue row. When the queue has nothing left to send, and after each sync,
`_post_waiting` posts what waits through the same run as `shared_album_add` (`_post_run`), holding its
slot, and passes over an album while files dropped on it still upload. Each photo leaves the list right
before the request that makes its post, so none is posted twice, even after a crash; one the run never
got to, whose post failed before that request, or that the catalog doesn't have yet, waits for the next
pass. Its
`shared_album_progress` and `shared_album_added` carry `from_upload`: `AlbumPicker` shows them in the
iCloud menu (with no Stop Posting) and says how they went as for the sheet's posts, naming a file
whose post failed by the `filename` its answer gives. It adds up an album's answers until the pass marks
one `last`, and then says how many still wait to be posted, if any.

Photos of the Shared Library are taken too, if they can be (#627). Albums belong to the Personal
library alone, and iCloud keeps a `CPLAsset` of the same record name in `PrimarySync` for some
Shared Library photos (it has `linkedShareZoneName` and no media). Photos' relation for such a
member is a `CPLContainerRelation` in `PrimarySync` named `<asset>-IN-<album>`, with the fields
of a Personal photo's, so the sidecar writes the one record for both. Read on a real account,
2026-12-24. Such a member never awaits a listing (below): no listing shows it, and the relation
feed alone adds and removes it.

Other Shared Library photos, recent ones above all, have no record in `PrimarySync` yet: an Apple
device makes it some hours after the photo is taken. iCloud takes a relation to one without it, but
Apple's devices then mark it deleted, and the photo leaves the album (#684). So the sidecar looks the
photos up in `PrimarySync` before it writes and sends nothing for those without a live record. Such a
Shared Library photo waits (#686, Q67): the reply lists it in `waiting`, it is kept in
`album_adds_waiting` (migration 022), and at the end of each sync that read every photo and listed the
albums, one pass sends the waiting photos the same way, with the same guards, checked again before each
batch. One with its record by then is added; one still without waits for the next sync; one that can't be
added any more, or that iCloud refused or may have taken, waits no more and is never sent twice. Cancel,
a pause, the session's end or the app's leaving (unless its work goes on) stops the pass before its next
request; what it never sent, or iCloud still turned down as busy, keeps waiting.
Waiting keeps no process running and starts no sync: it rides along with syncs that run anyway.
`album_waiting` tells the app what waits, which the iCloud menu shows with a Cancel
(`album_waiting_cancel`) while the sidecar is connected. A Personal Library photo without a record was deleted:
`not_addable`, as before. Chitra never makes the record itself.

`AlbumWrite` (`src/albumwrite.*`) sends those commands for both the picker and the proposal, and
sorts the reply into added, waiting (a Shared Library photo that a later sync adds, #686), not added
and not confirmed. It never sends anything again: a sidecar that exits, or a create
that fails, may have changed iCloud all the same, and the message says to check. The two take
turns: while one looks up photos, asks or writes, the other is refused. When `canAlbums`
goes, the sheet stays but can't send while the app is still connecting, and closes otherwise.

With `canSharedAlbums` the sheet also lists the Shared Albums with `can_post` (#632). Choosing one
only opens a step that asks; its Post button alone leads to `postTo()`, which sends one
`shared_album_add` through `AlbumWrite`. `addTo()` refuses Shared Albums and `postTo()` the user's
own. The picker stays busy until `shared_album_added`; meanwhile `SyncStatus.qml` shows its
progress, and **Stop Posting** sends one `shared_album_cancel`. The answer still ends the run, as
iCloud may be settling the last post.

### Deleting an album

**Delete Album…** in the menu of a user album's sidebar row asks in `DeleteAlbumSheet.qml`, then
`Backend::deleteAlbum()` sends one `album_delete` (#672). Folders and Shared Albums have no menu.
The album stays in the sidebar until iCloud confirms, then leaves it, and the Library takes its
place if it was open; Back and Forward skip an album that isn't in the list. If the sidecar stops or
the user signs out before the answer, the message says to check. The sidecar keeps a stale listing from
[bringing it back](sync-protocol.md#deleting-an-album-v24).

### Removing photos from an album

`AlbumRemoval` (`src/albumremoval.*`) takes photos out of the open album (Q69). It keeps the ids, the album and its
title from the moment the user acts, so the answer is told right wherever they are by then, and sends one
`album_remove` or `shared_album_remove`, never twice. The photos stay in view until iCloud confirms.

- **The user's own albums:** no question. The notice offers Undo, which goes through `AlbumPicker::addDropped`
  with the photos that were removed, also when others of them failed. It lasts as long as its message, and files
  added meanwhile take `Ctrl+Z` over. `Del` opens the delete question, which has **Remove from Album** as
  a third button in an album.
- **Shared Albums:** the posts' `album_assets.can_remove` is read off the GUI thread first, and `RemovePostsSheet.qml` asks for
  those the user may remove. The sidecar checks the same column again.

What the sidecar writes, and how it keeps a stale listing from bringing photos back, is in the
[protocol](sync-protocol.md#removing-photos-from-an-album-v29).

### First-sync discovery order

After library discovery, initial/full or interrupted sync lists user albums and
folders and Shared Albums, commits their metadata, and emits `albums_updated`
before crawling photo zones. The existing background album reader can show the
sidebar titles even with an empty photo catalog. Discovery results are reused
for later membership sync; they do not mark membership checkpoints complete.
Photo metadata still crawls newest-first, followed by album membership and
backfills, while the bounded download workers serve thumbnails independently.
On a slow link the crawl keeps up to four page queries in flight (`CRAWL_IN_FLIGHT`)
so a round trip overlaps the previous page's write. A page is applied only at the
offset it was fetched for and only if it starts with the previous page's last asset;
a rewind drops the pages in flight. The first throttle (429) waits as long as iCloud
asks (30 s when it doesn't say) and the rest of that crawl asks one page at a time; a
second throttle stops the crawl, and the next sync continues from its checkpoint.
Failed or cancelled listings leave cached album metadata and membership intact.
Opening the libraries sends no album listing: the crawl, lookups and writes build
the All Photos album (or take the client) directly, never through pyicloud's
`lib.all`, which lists every album of the personal library first. So a listing
that fails costs only the albums: it is logged and reported as a `network` error,
the membership checkpoint stays pending for the next sync, and every zone's photos
still sync. A refused session still ends the sync.
Discovery emits the existing `albums` busy phase before network requests. A zone
delta that changes albums invalidates an early listing and triggers rediscovery
before completing membership. Discovering a user album that may have relations behind the
cross-zone relation cursor atomically invalidates that cursor, so relations skipped before the
album was known can be replayed even after interruption/restart. That reads the Personal zone's
whole feed again, hundreds of pages on a large library. Unchanged albums and renames retain the cursor.

A new album with no relation behind the cursor doesn't need that (#823). Next to the cursor,
`PrimarySync:AlbumRelationsSeen` keeps the id of every album that a relation read since the feed's
start named, whether or not the catalog had that album: JSON in its `sync_token`, about 40 bytes an
album, written in the transaction that moves the cursor. If none of the albums found is among them,
their discovery keeps the cursor and only marks the read as owed, in the same transaction. The feed is
read from its start if any album found is among them or has a row in the catalog already (deleted
there: its relations were read, then dropped), and if the ids aren't known. They are known only for
the cursor whose token they hold, so not for one stored before #823, and not after a page with an
entry iCloud returned as an error or a relation that names no album, until the next read from the start.
An album made in Chitra (`add_created_album`) is found by no listing, and iCloud has it before the catalog
does, so another device's relation of it can come first. The catalog taking it drops the position when the
album is among those seen behind it (or they aren't known), and a read under way stores no position over
that: it looks up each album it doesn't keep once, and a save after it passed over relations of an album
the catalog has taken since drops the position instead. Either way the next read starts over.

Steady incremental sync still lists user albums only when dirty or unfinished, on a
crawled catalog only after the photo-zone deltas (also when album members are still
owed, #640), and processes photo-zone deltas before listing Shared Albums. That
listing (`webgetalbumslist`) can take iCloud half a minute to answer even when
nothing changed; it comes after the sync has reported the photos read, and focus-triggered
incremental syncs (`trigger: "focus"`) skip it for 15 minutes after a clean listing while
no Shared Album write or pending post needs a refresh (manual `R` always lists them). Shared Albums retain
their change-tag skip, but a reactivated album clears its stored tag atomically so
its deleted memberships are fetched again even if the remote tag is unchanged.

An album's listing decides its members, with one exception: a photo of the Personal library that
Chitra added, until a listing has shown it once (`album_assets.awaiting_listing`, migration 013). iCloud can store
such a photo's relation and leave it out of the listing (#303). Each album sync therefore first
looks those relations up by record name, 50 per request and none when no photo is waiting, and
removes the ones iCloud says are gone (deleted, marked deleted or not found). A lookup that
fails or gives no clear answer keeps the photo and leaves the membership checkpoint pending, so
the next sync asks again.

A listing doesn't say which photo is the album's cover; its relation does (`isKeyAsset`). On an
account with a Shared Library, where the relations are read, a photo that stays in a re-read album
therefore keeps what its relation said (`replace_album_members`): the relation comes again only when it changes.

### Schema Migrations (F0.3)

The schema is defined only by the numbered SQL files in `share/migrations/NNN_name.sql`. `PRAGMA user_version` records the last one applied. Both processes run the same files with the same rules: C++ `SchemaMigrations` (`src/schemamigrations.*`, called from `CatalogDb::open`) and Python `chitra_sync.schema` (called from `SyncDatabase.__init__`).

- **Shipping the SQL:** CMake embeds `share/migrations/*.sql` into `chitra_core` as `:/migrations/*` through a glob, so the binary needs no installed data files. `sync/src/chitra_sync/migrations/` holds one relative symlink per file, and `share/migrations/LATEST` names the highest migration file so concurrent schema PRs conflict before merging. The wheel that `uv sync --no-editable` builds (CI and PKGBUILD) stores them as regular files. The release tarball copies them with `cp -rL`. A new migration needs its symlink and an updated `LATEST`. `chitra_migration_tests` and `test_schema.py` fail if the embedded files, the packaged files, `LATEST` and `share/migrations` disagree, or if the two runners produce different schemas or data.
- **Who migrates:** normally the UI. `Backend::initialize` opens the catalog before it starts `chitra-sync`, so the sidecar finds the schema current and only reads the version. The sidecar migrates when it is started on its own or races with the UI. If a step is pending and a server is still running from before an update, for an app that has closed, the UI stops it first (`CatalogDb::open`), with SIGTERM if it doesn't know the request, and an index run too; no other start looks for one. If it can't be stopped, or something else holds `chitra-sync.lock`, the migration fails with nothing changed. If the server answers that it serves an app (`syncserver::Stop::AppOpen`: an older window on another session bus, which `SingleInstance` can't see), nothing is stopped or changed either (Q72, #729): `open` fails with `MigrationOutcome::Status::Busy` and "Chitra is already open with this library.", which the window shows as the `already_open` state; its Retry starts the app again (`relaunchRequested`), as nothing else was set up.
- **Commands and `chitra mcp` (#704):** a command that reads the catalog, and `chitra mcp` as it starts, upgrade it with the same runner (backup, lock, version read again under it), but only alone: `whatElseUsesTheLibrary` first looks for a window (`SingleInstance`, sidecar or not, or one the server says it serves, as on another session bus; without a session bus one can't be ruled out, so the command doesn't upgrade), a `chitra-sync` server that answers, holds `chitra-sync.lock` or is being started, and index work: a run after the window closed (`index-after-close.lock`) or a build's worker (`index.lock`, also of a `chitra index` run by hand). With any of them the command stops nothing, changes nothing and refuses with one line naming it (`MigrationOutcome::Status::Busy`). `chitra index` started by an index run therefore never upgrades. `chitra mcp` then starts anyway and each tool asks again; an upgrade that ran and failed ends it with status 1 at its start, and later answers every call with the same error, as each try would take a backup. Only the commands opt in (`query::Catalog::Upgrade::WhenAlone`); the app's own readers (search, people) use `CatalogDb::openReadOnly`, which never migrates.
- **Concurrency:** if a migration is pending, the runner switches to WAL and takes `BEGIN IMMEDIATE`, waiting up to 60 s for the lock. It then reads `user_version` again: a process that lost the race finds the work done and skips. All pending steps and the version bumps commit in that one transaction.
- **Baseline:** `007_baseline.sql` is the schema every v0.1 release shipped; migrations 001–007 were squashed into it in December 2026. A new database runs it and lands at version 7, and a v0.1 catalog, already at 7, skips it. The files after it must follow without gaps. A database at 1–6 comes from a build older than the first release: it is refused untouched, with a "could not upgrade" error that says to open it once with Chitra 0.1.1.
- **Backups:** before it changes a database that already has tables, the runner copies the last committed state, WAL included. A second connection runs `VACUUM INTO` while the migrating connection holds the write lock. The copy goes to `backups/catalog-<UTC yyyyMMdd-HHmmss-zzz>-v<from>.db` (0600, in a 0700 folder), and only the newest 3 copies are kept. A new, empty database is not backed up.
- **Failure:** the transaction rolls back, so no step is partly applied, and the backup is kept. The UI shows a persistent error naming the step and the backup, and does not start the sidecar; a command prints the same and exits 1. The sidecar's server emits `{"event":"error","code":"schema_migration_failed"}` and exits with status 3, and so does `chitra-sync start`.
- **Newer schema than this build knows (downgrade):** the runner checks the version before any write or `PRAGMA`. The database is not modified and no backup is made. The UI shows "made by a newer version of Chitra". The sidecar emits `code: "schema_too_new"` and exits with status 3.

### Two-Tier Cache Directory Layout
```text
~/.config/chitra/
└── config.toml                 # The user's settings (F0.4); travels with dotfiles

~/.local/share/chitra/
├── catalog.db                  # SQLite WAL metadata DB (never stores image blobs)
├── catalog.db-wal / -shm
├── settings.ini                # The app's own state: view, info drawer, sync pause, cache bookkeeping, recent searches
├── backups/                    # Newest 3 pre-migration copies of catalog.db (F0.3)
├── index.db, index.lock        # The image index, if the user built one; safe to delete
├── index-after-close.lock, .log  # The run that goes on without the window (#641): held while it runs; its last messages
├── sync-attempt                # Why the last sync came to nothing, if it did (#660); its time is when
├── models/                     # The models it is built with (795 MB); safe to delete
└── icloud-session/             # 0700 permissions; pyicloud session & trust cookies

~/.cache/chitra/
├── previews/                   # Retained 192px JPEGs; independent of thumbnail/original budgets
├── preview-sources/            # Temporary preparation downloads; removed after preview save
├── thumbs/                     # Tier 1: Pinned JPEG thumbnails, about 480 px (sharded by checksum)
│   └── a4/f9/a4f9...jpg        # Up to 75% of the cache limit; over it, oldest capture dates evicted first
├── display/                    # Tier 2a: Edited JPEG derivatives for fast viewer/clipboard
│   └── 8c/11/8c11...jpg        # Shares Tier 2 LRU budget (the cache limit minus thumbnails)
├── videos/                     # Tier 2b: Playable video & Live Photo clips (lazy QtMultimedia)
│   └── 5f/2a/5f2a...mp4        # Shares Tier 2 LRU budget; atomic write via temp + rename
├── posting/                    # The file being posted to a Shared Album; deleted once it is
├── faces/                      # Reference face crops (019); outside the cache limit, never evicted
└── originals/                  # Tier 2c: Untouched HEIC/JPEG/MOV originals for Export Original
    └── 3e/7b/3e7b...heic       # Shares Tier 2 LRU budget; atomic write via temp + rename
```

### Image index (#435, #445)

`share/index/chitra_index.py` (installed as `share/chitra/index/chitra_index.py`) makes the index by which
photos are found by description, by likeness, by the text in them or by who is in them (#446). It is a separate program with its own dependencies:
the app and `chitra-sync` never load or start it by themselves, and it does nothing in the
background. One command is one process (one of them, [`embed --serve`](#the-description-helper-561), is kept for a while), run as `uv run --script chitra_index.py …`; uv
installs the dependencies named in the script on first use and starts them offline after.
Only `build` may download. Everything that asks (`chitra index status`, `chitra search`, an
agent's included, and the app) runs it with uv's `--offline`, so it also answers without a
network: with the runtime not in uv's cache it fails instead. The script switches off onnxruntime's telemetry, which would
otherwise contact Microsoft. The worker is the only one that writes
`index.db` and the only place its tables are defined; the app also [reads it](#reading-the-index-559-560).

- **Model:** SigLIP 2 base, patch 16, 384 px (Apache 2.0), as fp16 ONNX from
  `onnx-community/siglip2-base-patch16-384-ONNX`, pinned to a revision and checksums. The
  first `build` downloads it (756 MB), and the face models below (39 MB); nothing uses the network after that. Once it is
  there, the build removes the folders of the models used before it (`RETIRED_MODELS`). The smaller
  int8 weights are not an option: they push expected photos out of the top results.
- **GPU:** `build` runs on an NVIDIA GPU with driver 580 or newer, and otherwise on the CPU;
  other vendors' GPUs are not supported. The script declares the CPU runtime (380 MB). When
  there is a usable GPU, `build` restarts itself on a second dependency set with CUDA
  (2.4 GB), so machines without one never download it. If that can't be installed, or CUDA
  doesn't start or fails midway, a `warning` says so and the CPU does the rest. `embed` always uses the CPU, where
  a single text is quicker than starting CUDA.
- **`index.db`:** `embeddings(source_id, asset_id, image_key, vector, rendition)`, one row per photo
  (1.7 kB each, about 510 MB at 300k), and `meta(key, value)`: format version, model,
  revision, dimension and dtype. `vector` is 768 little-endian float16 of unit length, so
  a dot product is the cosine similarity. `image_key` is a hash of the thumbnail's cache key;
  it changes when the photo is edited, and the photo is then embedded again. If the format
  version or dtype in `meta` differs, the next build starts over with an empty index. If only the model does, it
  first removes the vectors and names the new model, in one transaction, and keeps the text and faces: they
  don't depend on it, and took downloads and hours. It does so before it downloads the new model, because the
  app refuses an index of another model: text and people can then be searched while photos are embedded
  again, and also when the download fails. The catalog is opened read-only.
- **From which file:** the cached thumbnail, else the preview, whose 192 pixels are fewer than the model takes, so
  that details are found less well. `rendition` says which: `thumb`, `preview`, or null in an index from before
  that was recorded (`build` adds the column in place). A vector that isn't from a thumbnail is made again
  by the first `build` that finds one cached, after the new and edited photos; if the photo was `skipped` for
  its text, that is decided again by the new vector. `build --photo` does the same for the photos it names, so a
  thumbnail just fetched counts before the cache drops it. It reads only those photos, from the catalog and from the
  index (#822), so a batch costs the same in any library: the rows of others stay as they are, also those of a photo
  hidden or deleted since. These leave in the next `build` of all, with which every `chitra index` begins; until
  then no search finds them, as each goes by the catalog. A vector from a thumbnail stays when the thumbnail leaves the cache.
- **Text in photos:** after embedding, `build` reads text with PP-OCRv6 small (Apache 2.0)
  through `rapidocr`, whose package contains the model files (31 MB, checksums verified), so
  there is no second model download. It knows Latin scripts, Chinese and Japanese; Cyrillic,
  Korean, Arabic and Thai, among others, are not in its alphabet.
  - *Which photos:* screenshots by media kind, and photos whose vector has a cosine
    similarity of at least 0.068 to one of 14 prompts ("a receipt", "a sign with text", …).
    On test pictures that chose every document or sign with ten or more words and 13% of
    ordinary photos, but only a third of the ordinary photos with a few words somewhere (measured with the
    224 px model at 0.07; 0.068 chooses the same share with this one, #596).
  - *From which file:* the cached medium size; else, as in the viewer, the cached original of a
    photo without edits, if Pillow can open it (not HEIC or RAW); else the thumbnail. A preview
    is too small. A photo read from its thumbnail is read again by the first `build` that finds
    a larger file. One that can't be decoded, or that just left the cache, is passed over for the
    next, or for the text already read. Everything is decoded at 2048 pixels at most.
  - *Tables:* `ocr` has a row for every photo looked at. `state` is `read`, `skipped` (unlikely
    to hold text), `failed` (no image of it can be decoded) or `waiting`. A photo whose reading
    fails for another reason, such as memory running out, is tried again by the next build.
    `rule` is a hash of the model's name and revision, the prompts and the threshold: when it changes, or a skipped photo
    turns out to be a screenshot, the photo is looked at again. One that is `read` stays so, with its text,
    whatever the new rule would say. When the thumbnail's key (`image_key`) or
    that of the medium or original it was read from (`medium_key`) is no longer the photo's, it was edited:
    `build` removes its row and text before doing anything else. `ocr_text(text)` is an FTS5
    table on the same row ids, with lines in reading order. A build adds both to an older index
    without embedding anything again, and `meta` has a row `ocr` once photos have been chosen.
  - *Fetching* (`chitra index --fetch`): after the build, the command takes the
    first photos of `larger medium`, up to `--fetch-limit`, [downloads](#downloads-for-the-commands-500-619) their medium
    size as `chitra export` does, and names those that arrived in `build --photo`. The files opened
    longest ago are evicted within seconds of downloads arriving, so 50 are downloaded and read before the next 50. Medium sizes
    of a few MB fit that way, but it isn't guaranteed: a very small `limit_gb`, or previews that
    take up most of the limit, leave less room, and iCloud may have only a large original to
    offer. A file evicted before it was read changes nothing, and the photo is
    offered again by the next `--fetch`.
  - *Limits:* FTS5's `unicode61` takes a run of Chinese or Japanese as one word, so only its
    beginning can be searched for.
  - The text is whatever someone wrote in a picture. Treat it as untrusted.
- **Faces (#446):** last, `build` finds the faces in each photo with YuNet (MIT) and turns each
  into 128 numbers with SFace (Apache 2.0), both from OpenCV's model zoo, pinned and
  downloaded like the first model. Two pictures of one person give similar vectors. iCloud says who
  has a name and keeps a few reference pictures of their face ([People](#people-and-face-crops-migration-019)),
  but not which photos they are in. The end of each build [names every face](#names-679) from those pictures and the
  faces somebody confirmed in Apple Photos, so a person named, merged or given another picture needs no second look at
  any photo, only at the picture and a new naming.
  - *Which photos and files:* every photo but not videos, from the same file as text: the cached
    medium size, else a readable original of an unedited photo, else the thumbnail. A photo looked at in its thumbnail is
    looked at again once a larger file is cached.
  - *Fetching* (`chitra index --fetch-thumbnails`, never by itself): as for text, with the thumbnails of
    `larger thumb`, 1,000 at a time. Each batch starts the worker and the GPU, hence more than for text. Thumbnails have up to three quarters of the
    cache limit, less the previews. Over that, `ThumbnailCap` removes those of the oldest photos until a tenth is free: at
    the smallest automatic limit (2 GiB) up to 150 MB, room for several batches. A batch of the oldest photos can
    lose files to such a pass before it is read; the next run offers them again. Each batch is also embedded
    again, from its thumbnails. Once looked at, a photo doesn't need its thumbnail any more. The sidecar queues these downloads behind the thumbnails on screen.
  - *Small faces:* the picture is shrunk or enlarged to YuNet's 640 pixels; one longer than 800 is also
    looked at in overlapping parts at 1200, for faces the first look is too coarse for. Faces under
    16 pixels wide are dropped. In a 480-pixel thumbnail, faces of 20 pixels are nearly all found and
    recognised, about half of those of 16, none below; in a 2048-pixel medium, nine in ten of 32.
  - *Tables:* `face_photos` has a row for every photo looked at (`read`, or `failed` when no file can be
    decoded), with the columns of `ocr`; `faces(photo, n, x, y, width, height, score, vector)` has one
    per face, in pixels of an image of the size in `face_photos`: 325 bytes a face, so about 200 MB for
    500,000 faces in 300,000 photos. `face_crops(crop_id, file, model, vector)` holds the
    reference pictures of people with a name; `file` says which one was looked at, by its size and time. One that arrived
    or was replaced since counts after the next build (`faces.crops` in `status` says how many do not yet). `meta` has a row `faces` once the stage has begun. An older
    index gains all of it without redoing the rest, and an edit removes a photo's faces as it does its text.
  - *A match* (today's rule, for a face no name reaches, and for every face of an index without names): a face belongs
    to the person with the reference picture most similar to it, among everyone with a
    name (merged people are one, and people sharing a name are searched as one), if the cosine similarity is at
    least 0.46. `--min-person` moves that bar, never whom the face belongs to. SFace's authors use 0.363,
    chosen for comparing two pictures; a library compares each person with every face in it. With 60 people
    named among 13,233 press photos (LFW), one reference picture of each found 98% of a person's other photos
    and 5 of someone else at 0.42, against 99% and 18 at 0.363. Nearly all of those 5 were people without
    a name; with 150 named, a bar alone would add 1.8 of other named people to each.
    Requiring a distance to the second-best person too gained little up to 0.05. Large age gaps and profiles
    do much worse: about two thirds and 60% of such pairs reach 0.42. Relatives can pass for each other.
    The default is 0.46 rather than 0.42 because on a real library most faces between the two were too small
    or unclear to judge. When a person's best match anywhere in the index is under 0.50, `chitra search` says
    the matches are unsure. iCloud's pets (`people.detection_type` 3) are left out of matching altogether.
  - <a id="names-679"></a>*Names (#679):* one picture of a person, or several of them as a baby, is too little to go by
    on its own: with today's rule one of two siblings was given the other's baby photos.
    Somebody's own corrections in Apple Photos reach iCloud as confirmed faces (`asset_faces`, #695). So the last
    step of a `build` without `--photo`, and `name` after builds of some photos, names every face at once
    (`name_faces` in the worker, in numpy). Without a reference picture or a confirmed face it has nothing to start
    from and doesn't read the faces.
    1. Each face with a date is linked to the 10 faces most like it, 0.65 or more, among those of photos taken within
       half a year, never of its own photo. The step compares 512 faces with 8,192 of their window at a time and keeps
       10 links a face: one child's thousands of faces in a year, all alike, once made a version that kept every pair
       above a bar run the machine out of memory. Those within the float32 product's error of a face's tenth, or of
       0.65, are worked out again exactly (in float64, exact for float16 vectors in any order) and chosen by that, of
       equals the face first in time: so the links are the same whatever the pieces they were worked out in.
       Each naming keeps its links in `face_links`: one row with every dated face named, by photo and `n`, its
       date, a fingerprint of its vector, and its 10 links. The next naming works out again only the links of faces
       that are new, re-dated or read again (or of another model), and of those that had a link to one of them or to
       a face that is gone (hidden, deleted, without a date); the others keep theirs and take any new face stronger
       than their tenth. What is the same is decided by what the faces are, not by who wrote them, so no write to
       `faces` needs to know of it; another face model, size of vector or way of linking (`made`) means all of them.
       The links, and so the names and scores, are those of a naming from nothing, to the last bit.
    2. Names start at the confirmed faces (weight 1), each placed on the index's face of that photo whose centre is
       nearest, if within 0.08 of the picture, and at the 5 faces most like each reference picture (0.6 or more,
       weighted by likeness), leaving out faces confirmed as someone else or said not to be that person: the
       look-alikes somebody corrected are often the very faces most like a picture. They spread along the links (label propagation: 0.9 kept a round, 40 rounds), for as
       many people at a time as 16 M numbers hold (55 at 300,000 faces): one person's name doesn't change another's.
       A name goes one link a round, so it spreads only over the faces within 40 links of where one starts: the others
       hold none, and the step leaves them alone. A face takes a name that holds half or more of what reaches it.
    3. A face no name reaches goes by today's rule. A face somebody said is not someone ("Not Ana") is never theirs.
       A confirmed face is its person.
    4. A person is in a photo once: the surest face keeps the name (a confirmed one first, then one a name reached,
       then by the pictures), the others take their next best by the pictures, or nobody. A face a name reached that
       loses it takes another person only at 0.65 or more (as alike as a link), since it already lost the name the
       links gave it; a face no name reached, at 0.46 or more. This goes a photo at a time.

    Likeness to the pictures is worked out for pieces of faces of at most 8 M numbers, never as a matrix of every face
    by every person, so what the step holds doesn't grow with the people named.

    `face_names(photo, n, person, score)` holds the faces with a name: `person` is the `people.person_id` they went to,
    merges followed then; `score` is the likeness search reports and `--min-person` compares:
    - 1 for a confirmed face;
    - for a face that kept the name that reached it and has links, its strongest link to a face with that name, at
      least 0.65 (not its likeness to a picture, which can be higher);
    - for any other (one no name reached, a face most like a picture without a link, one that took its next best in a
      photo), its likeness to the person's nearest reference picture.

    Faces under 0.46 have no name, so a lower `--min-person` finds no more. `meta` holds `names` (the face model they are of) and `names_inputs`, a fingerprint of the named
    people and their merges, the reference pictures with their vectors, the confirmed faces, and the dates and sizes
    (by which confirmed faces are placed) of the photos with faces that a build keeps: hiding or deleting one changes
    it. The step names only the faces of those photos, read in the same transaction as the fingerprint. Faces that change when a photo is looked at again (found, gone or moved) remove its names and
    that fingerprint; the same faces, or none again, change nothing. A build names again only when
    the fingerprint differs, and `status` says `faces.names_due` then, which the app counts as work for a build of its
    own (as it does `faces.crops`), after its steps that fetch: those run with `--no-names`, as each can find more
    faces. It looks again when a sync's people pass or its faces pass ends. Measured on faces confirmed by hand in a real library, with a fifth of them hidden
    at a time: wrong names 24% → 2%, none 15% → 9%, a person twice in a photo 3.8% → 0. Windows of 3, 6 and 12
    months gave the same within a point or two; links of 0.6 named one of two siblings twice in 7% to 9% of their
    photos. For about 300,000 faces the step took 1 to 2.5 minutes of one core, a fast or a slow one of a busy desktop,
    and a build under 1 GB; the time grows with the faces in a window, and with the people named whose names spread.
    That is a naming from nothing; one after a build that added photos keeps the other faces' links, and took 7 to
    9 s of a fast core and 12 to 16 s of a slow one for 300,000 synthetic faces (`face_links` adds about a third to
    `index.db`). It
    uses one core by choice: numpy's OpenBLAS would split each small product over all of them, where its threads mostly
    wait for each other (46 CPU-minutes on 24 threads, and slower, #821), so the worker sets `OPENBLAS_NUM_THREADS=1`
    before numpy loads. The models run in ONNX Runtime, which has threads of its own: one for each core to describe
    photos, but without a GPU at most four for text and faces, whose small models gain nothing from more (#840). The
    threads of every model, also on a GPU, sleep while they wait rather than spin, which on a busy machine only took
    CPU time from the app and from each other. The
    `start` and `progress` events of naming (`stage` `names`, in steps: link pieces, then rounds) let the app stop it,
    as any stage, for the battery's sake.
  - *Privacy:* the vectors exist only in `index.db`. Only people named in iCloud can be searched for;
    nothing groups or names the faces of others.
- **What is in it:** `icloud` photos and videos that are neither hidden nor deleted and have a
  cached thumbnail or preview. Each `build` first removes those that no longer qualify. Results
  can still include a photo hidden or deleted since the last build, so callers filter them
  against the catalog.
- **Removal:** removing the library, or replacing it with another account's, deletes `index.db`
  with the cached photos. Signing out alone keeps both.
- **Interruption:** each batch is one transaction, so a build can be killed at any moment and
  the next continues. Stop it with SIGINT or SIGTERM; uv passes both on, but SIGKILL to uv
  leaves the worker running.

| Command | Prints with `--json` (`build`: `--json-progress`) |
|---|---|
| `build [--limit N] [--batch B] [--cpu] [--gentle] [--photo ID]... [--no-names]` | One event per line, `event` being `download` (`done_bytes`, `total_bytes`), `gpu_runtime_download`, `warning` (`code`, `message`), `start` (`stage`: `images`, `text` or `faces`, `total`, `provider`, `again`: how many of `total` were looked at before and now have a better image), `progress` (`stage`, `done`, `total`, `rate`, `provider`) and last `done` (`indexed`, `sharpened`, `failed`, `removed`, `skipped_no_image`, `pending`, `provider`, `seconds`). `indexed` counts new and edited photos, `sharpened` those embedded again from their thumbnail. `failed` counts unreadable images: new and edited photos stay `pending`, the others keep the vector they have. `provider` is `cuda`, `cpu`, or null when nothing needed embedding. `done.text` has the same for text: `read` and `failed` in this run, `skipped`, `waiting`, `needs_larger`, `no_image` and `thumbnail_only` in the whole index, as in `status` but only of photos chosen for their text (a photo can be in both `failed` and `waiting`), `provider`, `seconds`. `done.faces`: photos `read` and `failed` and faces `found` in this run, photos `waiting` and `needs_larger` in the whole index as in `status`, `provider`, `seconds`. `needs_thumbnail`: preview-embedded photos and videos needing a thumbnail beyond `faces.needs_larger` (#644). `done.names`: the faces `named` and those `confirmed` in Apple Photos that were placed on one, `seconds`; null when the [names](#names-679) were current, and always with `--photo` or `--no-names`: `chitra index --fetch` and `--fetch-thumbnails` build with `--no-names` and run `name` once they are done (the app's steps pass `--no-names` to them, and name in a build when no fetching is left). `--limit` applies to each stage. `--photo` (repeatable) only looks at these photos again: it embeds those in the index that have a thumbnail now and a vector not made from one, then reads the text and finds the faces where a file large enough or a better one is cached now. It indexes those of them that aren't in the index yet and have an image now (#650: the first image of a photo synced without the window is often the thumbnail downloaded for its faces); without the model, which it doesn't download, it embeds nothing. Every number in its `done` is of these photos, not of the whole index |
| `name` | The [names](#names-679), if what they are named from changed, at a lower priority as `build`: `start` and `progress` (`stage` `names`), then `done` with `names` as in `build` |
| `status` | One object: `index` (`ok`, `missing`, `mismatch`), `indexed`, `pending`, `no_image`, `sharper` (those of `indexed` that the next `build` embeds again: their thumbnail is cached now, and the vector isn't known to be from one), `needs_thumbnail` (preview-embedded photos and videos without a cached thumbnail that aren't already counted in `faces.needs_larger`, #644), `index_bytes`, `model`, `revision`, `model_downloaded`, `missing_bytes` (still to download: `model`, and `face_model` for faces), `provider`, `provider_reason`, `gpu_runtime_downloaded` (a GPU can be used and its software starts without the network), `text_model` and `text`: `read`, `skipped`, `failed`, `waiting` (not looked at yet, or by an older model), `needs_larger` (those of `waiting` chosen for their text with nothing larger than a preview cached), `no_image` (screenshots and photos already chosen for their text that have no image of any size, as `done.text` counts them; not in `waiting`) and `thumbnail_only` (those of `read` that a medium could improve; not those whose medium turned out damaged), `larger_here` (those of `thumbnail_only` with a larger image cached since: the next `build` reads it); `face_model` and `faces`: the photos `read`, `failed` and `waiting` (not looked at yet, or by an older model), `needs_larger` (those of `waiting` with no thumbnail or larger image cached, a preview or nothing: a thumbnail can always be downloaded, so faces have no `no_image`), `found`, the faces in those `read`, `crops`, the reference pictures of people with a name that a build has yet to look at, and `names_due`: whether the next `build` names the faces again; `covers_due`: whether it has [covers](#covers-843) to score, all of them again or those that a stopped build left |
| `embed --text T` | `{"model", "revision", "vector"}`: the description's vector as `embeddings` stores those of photos, in base64. It needs the model, not the index |
| `embed --serve` | The same for each line `{"text": T}` it reads from standard input, one line each, in order. [Ends by itself](#the-description-helper-561) |
| `text [SOURCE:]ID...` | `[{"source", "id", "state", "rendition", "width", "height", "text"}]` in the order asked, `rendition` being `medium`, `original` or `thumb`; null where there is nothing |
| `larger medium` | `[{"source", "id"}]`: photos whose text a medium size would help to read. First `needs_larger`, then `thumbnail_only`, each newest first. Cache it and run `build` again |
| `larger thumb` | First photos needing a thumbnail to look for faces in (`faces.needs_larger`), then preview-embedded photos and videos without a cached thumbnail (`needs_thumbnail`, #644), each newest first. A `build --photo` of those downloaded also indexes or sharpens them |

Every command takes `--data-dir` and `--cache-dir`, which default to the app's folders. A
failure ends the JSON output with `{"error": {"code", "message"}}`, or prints the message to
stderr without the flag. Exit codes: 10 `model_missing`, 11 `index_missing`, 12
`index_mismatch`, 13 `download_failed`, 14 `locked` (another build is running), 15
`catalog_unavailable`, 17
`ocr_missing` (no text has been looked for yet: run `build`), 18 `faces_missing` (nor faces), 64 `usage`, 70
`internal`, 130 `cancelled`. uv exits with 1 or 2, and no JSON, when it can't start the script.

`chitra index --fetch --json` and `--fetch-thumbnails` add their own events after the build's `done`, each with
`size`, `medium` or `thumb`: `start` (`stage`: `fetch`, `total`), `progress` (`stage`, `done`, `total`,
`failed`) after each batch and within one after each download (`medium`) or every 10 (`thumb`), and last
`fetch_done` (`outcome`, `requested`, `fetched`, `failed`, `sharpened`, `read`, `faces_read`, `faces_found`, `remaining`, `failures`:
`[{"id", "reason"}]`). Between those come the `start` and `progress` of the builds that look at each batch (`images`, `text`, `faces`), and before the last `fetch_done` those of naming the faces (`names`), which `name` does once at the end. `requested` counts downloads that ended, `read` and `faces_read` the photos read and
looked at since, and `remaining` is what `larger` would still list, had the library not changed meanwhile: those it listed, less those looked at since that need no larger image any more. With both flags `medium` comes first, and
`thumb` follows only if its `outcome` is `done`. `outcome` is `done`, `offline` (nothing can be
downloaded now, signed out included), `not_shareable` ([the library's folder can't be shared](#downloads-for-the-commands-500-619), so
nothing can download), both with a `reason`, or `timed_out` (no download ended for 5 minutes); the exit code is 0 for all of them, as the index
is built. A worker that fails or is stopped ends the output with its `error` and exit code.

`tests/test_index.py` and `tests/test_index_faces.py` cover all of this with stand-in models; `tests/test_index_batches.py` builds
seeded random libraries both whole and in batches of named photos (`--photo`) and compares every row and count. `tests/test_index_model.py`
runs the real ones over the CC0 pack, rendered text and painted portraits (`fixtures/portraits`), and says how; it is not part of the suite.

#### The description helper (#561)

Starting Python and loading the text model takes most of a search by description; the vector itself takes a twentieth
of a second. So `DescriptionHelper` (`src/descriptionhelper.*`) keeps one `embed --serve` for the next descriptions. The
search field has one, and so has `chitra mcp`. `chitra search` is over after one search and runs `embed --text`.

- **Its life:** the first description starts it, never the app's start or another kind of search. It ends when no
  description comes for 90 seconds (`SERVE_IDLE_SECONDS`), a wait in `select()` that takes no CPU time. It also ends when its input
  closes, which the kernel sees to however the app ends: a SIGKILL too, and also through `uv`, whose child it is.
  Should it hang by then, and not look, a thread that waits for the other end of its output to close ends it.
  Quitting kills it with its process group; it has nothing to lose.
- **What it does:** a description in, its vector out. The app filters and ranks.
- **One at a time:** a newer description replaces the one that waits, and is sent when the answer to the one the helper has
  arrives (unless it is the same). Leaving a search doesn't stop the helper. The last 32 answers are remembered, so
  repeating a search, or paging through one, asks nothing.
- **When it breaks:** one that had answered before and dies or prints something else is replaced once, without the user noticing: it may
  have ended for want of descriptions just then. One that never answered is an error, with the same reasons as the other commands
  have. So is one that takes longer than 60 seconds, which is killed.
- **Memory:** 0.3 GB while it lives (1.0 GB for the moment the model loads), where onnxruntime's defaults hold 1.3 GB.
  The CPU computes in 32 bits, so each run makes a 32-bit copy of the 16-bit weights; without onnxruntime's memory
  arena that is given back after the run. The model's table of 256,000 token vectors, 70% of it, stays in the mapped
  file, of which only the rows of the words asked for are read. The vectors are the same to the last bit;
  `tests/test_index_model.py` compares them.

- <a id="covers-843"></a>**Covers (#843):** which photo stands for a year, month, day, place or map tile. The
  newest one was often a receipt, a screenshot or a blur. After the faces, `build` gives each row of `face_photos` four
  more columns, from what the index holds already: no other model, file or download, and the text model isn't loaded.
  - `look` is points as a cover: how much more the photo's vector is like a set of phrases for photos worth showing ("a
    family photo", "a scenic view on a trip") than like one for those that aren't ("a receipt", "a blurry photo", "a
    photo of the floor"), in units where one standard deviation in a real library is 75. A screenshot, or a photo likely
    to hold text (`ocr.state` other than `skipped`), loses 600: more than an edit adds, as receipts are often cropped.
    One that shows somebody undressed or a medical scene loses 3,000: more than all else can add. They are still the
    cover of a group with nothing else.
  - `place` is points for showing where it was taken (a landscape, a view, a landmark), -600 to 600. Only covers of
    places count it. A country's best photo is in one of its states, so on the shelf it would be that state's cover too:
    the country takes the best of the days that none of its states' covers is from, else its best other photo, and
    keeps the repeated one only if those are poor (#867).
  - `focus_x` and `focus_y` are the point to crop around, in percent of the picture: the middle of the box round the
    faces at least 0.7 times as high as the highest. In a library's covers the crop to the middle cut through the main
    face in 12% of square tiles and 19% of wide ones, this one in 1%. NULL without faces.
  - *The phrases* are in `tools/index/cover_directions.py`, which turns them into the five directions that the model's
    class holds as text (4 kB). They belong to the model: a test fails when it changes without them.
  - *When:* `look` is NULL until a photo is scored, again when its picture is embedded or looked at for faces again, and
    for all when meta `covers` (a hash of the model, directions, constants and text rule) changes. `status` says
    `covers_due` for that, and when a stopped build left photos it could have scored; the app counts it as work for a build. 300,000 photos take a few seconds. The columns are added to
    an older index in place. Videos have no row, so no score.
  - *The app* adds `look` to what the catalog knows (`coverScore`: a favorite 500, an edit 260, a Live Photo 180, a
    busy day up to 120), so a favorite is how a user picks a cover, and iCloud keeps it. Ties go to the newest. Without
    an index, or for a photo it hasn't scored, the catalog's facts decide alone. Albums keep the cover iCloud says. The
    cards of Years and Months show several photos, spread over months or days; one with a poor score (under -200) is
    among them only when there are too few others.
  - *Cost:* the shelf's first count reads the scores in the rows of `face_photos` it goes through for people anyway. A
    table of their own took 40 ms more at 300,000 photos. Places, Years and Months read them on a pool thread when
    opened and drop them when closed.

#### Reading the index (#559, #560)

`IndexReader` (`src/indexreader.*`) answers every search by content, for the search field, `chitra search` and the MCP
`search` tool, how many photos each person is in, for People and `chitra people --photos`, and `chitra stats` by or of a person. Nothing is started
unless there is a description to turn into a vector. It reads these tables and never creates or changes one:

- `meta`: the format version, model, revision, dimension and dtype must be those this build expects
  (constants in `indexreader.cpp`, compared with the worker's by `tests/test_index.py`); a row `ocr` says
  that text was read, one `faces` that faces were looked for. The answers are the worker's `index_missing`,
  `index_mismatch`, `ocr_missing` and `faces_missing`. That, and whether the people asked for can be found, is checked before the model is loaded, and `embed`'s model against it after.
- `ocr` and `ocr_text`: the photos with all the words, each at the start of a word, or `"together"` in
  quotes, ignoring case and accents. The text around the words is read only for the photos of the page that is printed.
- `embeddings`: a photo's vector (`--like`), and the ranking by a vector. Scores compare within one search only: a good
  match of a description is around 0.1, a similar photo far higher.
- `ocr_text` again for a description (`--text`, not `--like`; #594): its words, split and folded by the table's own tokenizer, each once and
  without single letters, are looked up in the text of all photos, those of four characters or more also as the beginning of
  a word. A word weighs ln(photos / photos with it) and counts from 6, so common words never do; the photos are the rows of `embeddings`, or those of `ocr` while there are more of them (the vectors are being made again for another model). A
  photo's evidence is the sum of the weights of those in its text, and from 14 its score is the cosine + 0.01 ×
  (evidence − 14) + 0.0001, which may be more than any cosine. The least score to show applies to that. Every
  other photo keeps its cosine, and so do all while no text was read. It takes one lookup a word, which ends once the word is in too
  many photos to count; none is made when the words are too few to reach 14 together.
- `embeddings` again for a description (not `--like`; #595), so that a burst doesn't fill the first results. Two photos are of the same
  moment when they were taken at most 120 seconds apart and the cosine of their vectors is at least 0.91. Each photo
  is put in order by its score − 0.01 × the number of better ones of its moment, after what its text added. Its `score`, and the
  least score to show, stay about the photo alone, so nothing is left out for it, and the scores printed don't
  only go down. The best 300 are compared and put in order among themselves, whatever page is asked for; the others follow by
  score. A photo without a date is of no moment.
- `face_names`, when `meta` has `names` of the current face model: who is in which photo is looked up, one row a named
  face, and the score is the stored one. Someone merged since the build counts under whom they were merged into (`Catalog::people`
  gives the ids merged into each); someone named since has no faces until the next build, which the change starts by
  itself. Someone with a confirmed face but no usable reference picture can be found too.
- Else `face_crops`, `face_photos` and `faces`: who is in which photo, by the rule under *A match* above. Who has a name,
  who is merged with whom and which pictures iCloud has of them comes from `Catalog::people`, and where a picture is cached from
  `CacheManager`. A row of `face_crops` counts while the cached file is the one it was made from, or that has left the
  cache. Only faces that the current model found count. They are read in order, one photo's at a time, and
  compared with the pictures of the wanted people first: most aren't alike enough to compare with everyone's.

A name is matched whole, ignoring case, or an id. With several names after one `--person`, any of those people will
do; repeated, all of them must be in the photo, whose score is that of the least sure one. A pet is refused
(`pets_not_supported`), as is a name iCloud doesn't have (`unknown_person`) and someone without a reference picture that
shows a face (`no_face_crops`) and no named face, or whose pictures no build has looked at yet (`face_crops_unread`).

`stats --by person` reads each face's name once (`countPeople`), or without names compares each face with everyone's pictures
once, however many people have a name, by the same rule and threshold as `--person`. A photo counts for each person in it, so groups can add up to more than
`total`. One with nobody found, or not looked at yet, is in the unnamed group. Someone in no photo, or without a usable
reference picture, has no group. `stats --person` first finds those photos, as `search` does, and counts only them.

The filters come first, so a search cannot find what they leave out: a photo without a location is in no place, and a
saved picture may carry the day it was saved. The first page for a description (`--text`, in MCP `text`) therefore says so, each
as `{"total", "best_score"}` and as a line on standard error, which the MCP server passes on (#663). Photos count from
`query::kMinDescriptionScore` (0.09, also the least the search field shows), or from the least score asked for if that is higher:

- `no_location`, with a place or a point: the photos without a location that the other filters allow. `--no-location`
  (`no_location` in MCP) lists them.
- `without_place_and_dates`, with a place, a point or dates, when no result reaches that score: the photos that the filters allow
  without those.

The first costs one more ranking, of the photos without a location; the second one more, of what the other filters allow, and only
when the search found nothing at that score.

One question is one read transaction, so a build that writes meanwhile changes nothing in it.
`Catalog::search` and `Catalog::match` apply all filters, and leave out hidden and deleted photos, **before** the
ranking: only what is left is scored, so results are exact however low they rank in the library, and `total`
counts all of them, though only those to be shown are kept in memory. A newer question stops one that is still being
answered, also while it waits for the index. Up to 10,000 photos are looked up by primary key. For more, the whole table is read in
order, one vector in memory at a time, on the thread that asked. Equal scores keep the order of the index.
`CHITRA_INDEX_MODEL` ("name revision dimension") names the tests' stand-in for the model, `CHITRA_INDEX_FACE_MODEL`
("name dimension threshold") that for the face models.

### Search in the app (#465)

The search field shows what it finds as a grid view (`activeView == "search"`), with the
selection, viewer, Info and export every view has. `SearchController` is created, and
`PhotoSearchField.qml` loaded, when the field is first used.

1. While the user types, `readSearch()` reads the text on every keystroke, in memory, into chips and a
   description, and says which parts have other meanings (`SearchReading`). The bar shows it (`SearchReading.qml`),
   and Enter runs it as it is.
   The names come from `Catalog::names`: people, albums of the library, cameras of visible photos, the countries and
   states with a visible photo in them, and the towns visible photos are named after (`asset_towns`, below). A thread of its own reads them when the field gets the keyboard, and again after a
   sync batch or a change of the albums, the counts or the language: at once while the field is typed in (the line follows), else
   when it is next used. A search that no line was shown for waits for them.
2. For a description, [a helper](#the-description-helper-561) that the first one starts gives the vector. It is a
   `QProcess` of the GUI process, which only writes to it and collects its output. Text in photos and people alone start nothing.
   It is started from the GUI thread because the kernel's SIGTERM on the parent's death follows
   the thread that forked.
3. `Catalog::match`, on the search's own thread, finds the photos in [the index](#reading-the-index-559-560), and `CatalogLoader` reads them
   (`CatalogFilter.hits`, their keys in a `PhotoKeys`) as one complete first part. While the whole library in memory is
   the catalog's (`catalogSettled()`, the same rule as a date search's, and the catalog still at the
   [revision](#catalog-revision-migration-026) it was read at), a search that isn't ranked takes them from it on the
   loader's thread instead (`pickHits`, #862: 18 ms instead of 530 for 174,000 of 300,000 photos); if one of them isn't
   there, the catalog is read as before. Such a search counts as a read at that revision, so a sync that brings nothing
   doesn't read it again. Places, albums,
   kinds and cameras are `query::Filters`, as on the command line, but by id: the name was looked up while typing; a
   town by its name (`Filters::towns`). Every chip must
   match, but places: a photo in any of them will do (#697), towns, countries and states alike. Without a description,
   quoted text or a person they need no index.
   Dates, favorites and one kind alone are a plain `CatalogFilter`, as a view's.
   A description with a place is matched once more on the same thread, with `noLocation` in place of the places and
   the rest asked the same way (so the count is what Show lists), and only counted (`SearchResult::unlocated`, the QML's `search.unlocated`): the line over the photos.
   `showUnlocated()` runs the search shown with one "No location" place chip (`SearchChip::kNoLocation`) for its
   places (#664).

**Nothing changes until that first part arrives**: view, layout and photos switch in one turn.
A newer search, `Esc` or going anywhere else raises the
generation, so what still arrives is dropped. A failure shows as a search without photos and
`SearchState.qml` says why.

With a description the snapshot is `ranked`: the best 200 in rank order, as one group without a
day, which the row model lays out dense and without the timeline. `gridGranularity` reads
`all` for as long as it is shown; the user's own choice is untouched. Without one, the photos
go by date like any view.

**The shelf under the field** (#697, `SearchSuggestions`, made when the QML first reads `search.suggestions`) offers
people, places, years, the months and days of the date picker, and recent searches. `Catalog::shelf` counts them for the
chips in the field on a thread of its own, in one read of the photos (and one of the index for people), with the best
photo of each group for its picture ([covers](#covers-843)); other chips, or the shelf closing, stop it. It counts when the shelf opens and when
the chips change while it is open, and keeps the answer without chips until the catalog or the index changes. Such a
change (Backend tells it once for each sync batch) only marks the answer old: the open shelf keeps its lists, and the
next open shows them at once, counts once and reads the names of places again, and swaps in the new lists when both
are there (#738). People and places keep the order of the last answer
without chips (Q63); the first count with chips counts that too. The count also makes the date picker's timeline: months,
but a year or more without photos is one bar, and never more than `kMaxBars`, however far apart the dates are. The main
thread only builds the lists from the answer. Each count checks the pictures of the recent searches, dropping one hidden
or deleted since. Searches of two chips or more are kept in
`settings.ini` (`search/recents`), read and written on a thread of their own; a place in one is kept by its name
(`Regions::key`), as its id in the regions file may change when the file is built again, and a town (`SearchChip::kTown`)
by its name alone. Towns stay out of `places` and its count, as there can be thousands: the shelf passes the last
word typed to `typed`, and the first one for these chips counts the towns on the counting thread
(`ShelfPlaces::Towns`, with the whole library's for their order). `towns` then lists the few (`kMaxTowns`) with a word
that the typed word starts (folded as the shelf folds it, so `ott,` is no town's), in the whole library's order
(Q63); each key picks them out in well under a millisecond at 7,000 towns. Those of the last count stay until the next
one is here. A town with the name of a country or state of the library is labelled with its state, or its country
where the state has that name too ("Tokyo, Japan"), in the field's readings and on the shelf; its chip filters by the
name alone.

**Towns** (#744). The info panel names a photo after the nearest city or town of the offline map within 90 km
(`Basemap::nearestPlaceName`), else its state or country. Naming 300k photos takes about 3 s, too long for each read of
the names, so `TownNames` keeps each photo's town in `asset_towns` (migration 023): the city of `nearestPlaceName`
(`Basemap::nearestTownName`), or `''` where that is a state or country. It is derived data and may be emptied at any
time. A pass runs on a thread at nice 19 3 s after the catalog opens and after the last batch of a sync, on its own
connection: it names the library's photos with a location that have no row or have moved since theirs was named, read
once by the index of locations and named 2,000 to a transaction, and writes a name only while its photo is still where
it was named. The first pass of a run also drops the rows of photos that are gone or have no location now. A row is
keyed by the photo's `rowid` and holds the location it was named from; every read (`names`, the town filter, the shelf)
takes it only for a photo exactly there, so a moved photo is no town's until it is named again, and a rowid that SQLite
gives to another photo can't lend it a wrong town (a location has one town). `asset_towns_map` holds a hash of the
map's labels: another map empties the table first. Removing the library deletes it with the rest
(`clear_icloud_library`); a pass under way stops and names nothing more. In a library of 300k photos, 225k of them with
locations, the first pass takes about 5 s, one after a sync of a few photos about 0.2 s, and the first of a run with
nothing to name about 1.4 s. The towns add about 20 ms to the names (about 280 ms), nothing to the shelf's count when it
opens, and about 110 ms for the first word typed, off the GUI thread.

A search is one step of the history however often it changes. The grid it began from is parked
(its snapshot, kept only while the search is open), so `Esc` puts it back at once on the same row
even at 300k photos, and then reads what the catalog reported meanwhile.

### People in the app (#466)

People (`activeView == "people"`) shows who is named in iCloud Photos, most photos first. It is a
view of the backend without photos; `PeopleView.qml` is loaded on first use and gone again when the
user leaves for anything but one of the people.

- **Who and what they look like** comes from the catalog alone. `image://face/<crop>?<version>`
  (`FaceImageProvider`) reads the picture from the cache and cuts it to a circle on the engine's image
  thread. Someone without a usable picture gets an initial.
- **How many photos** comes from [the index](#reading-the-index-559-560), for the library that is chosen, counted on a
  thread of `PeopleController`; a newer question stops it. The first time, the view on screen stays until the answer is there. After that
  the last answer opens People at once, and it is asked for again: on opening, when the catalog's
  people change, and on window focus if there was a problem. No answer (no index yet)
  leaves the names without numbers, in the order of the alphabet, and a line that says what to run.
- **Opening someone** is a search with that person's chip, matched by id, so two people of one name
  stay apart. It says that the photos were found by likeness, or that the matches are unsure
  (`Matches::weakPeople`). `Esc` returns to People with the same person focused, from memory, and counts again
  if the library or the people changed meanwhile.

Nothing about people is written: names, merges and pictures are changed in iCloud Photos.

### Keeping the index up to date (#481)

`AutoIndex` (`src/autoindex.*`) runs `IndexJob`, below, until no photo waits, unless `search.index` is `manual`. There is no
timer: it looks when the first photos are on screen, when a sync ends, when the sidecar has fetched the reference
pictures of people after one, when previews were prepared, when iCloud can be
reached again, and once when the first thumbnail arrives on a computer without any.

- **Looking is cheap and off the GUI thread.** A hash of the app's version and commit (another build may look at the same photos in another way), whether `index.db` exists, the newest
  asset, each zone's sync token, the number of cached thumbnails and previews, and who has a name and which reference pictures of
  them are cached is compared with the one kept in
  `settings.ini` (`index/settled`) when nothing was left. While a photo waits for a larger image, the number of those counts too: the
  user may have opened it. That takes about 90 ms for 300k photos, at the lowest priority. The worker is asked for its
  `status` only when they differ, or when photos were left waiting because less
  was allowed then (`index/settled_level`: iCloud offline, no room for larger images).
  Search and People finding no usable index asks for one more look per start.
- **Steps**: photos on this computer, then at most 5,000 thumbnails for faces, then at most 500 larger images for text,
  each followed by another look and `status`: photos that arrived meanwhile are looked at, too. A download step that
  ended normally but gave the index nothing (iCloud has no such image, the cache dropped it, or the library's folder can't be shared) isn't repeated for an
  hour or until the next start: a time compared the next time it looks. Nothing is remembered as done that wasn't: a
  dropped connection only ends the pass, and the next one goes on.
- **`waitingFor`** says why it rests although photos may wait (none here yet, iCloud offline, the setting, no room in the
  cache, downloads that didn't help, `chitra index` in a terminal), for Search, People and the iCloud menu. They offer
  what helps. It is kept with `index/settled` (`index/waiting`), so a start without iCloud needn't ask the worker for it.
- **Progress counts the library**, not the run: `IndexJob` adds what `status` said was looked at before. Photos looked at
  again count once, and a step with nothing but those (`again` in the worker's `start`) counts only them.
- **The sheet comes first.** While its plan is open or its run goes on, this waits, and looks again after either.
- **It holds** after Stop (also of the sheet's run) and after a failure until the next start (or Continue / Retry), and on a low battery
  until the next look.
- **On battery it goes on gently (#841)**: with less than 20% left it rests, else its steps have `--gentle`: without a GPU every model
  then runs on two threads that don't spin. On a laptop with two cores (four threads), measured at its battery, describing a photo
  took 16 J with two threads, 21 J with one, which keeps the computer awake for longer, and 16 J with all, no faster than two. On 24
  threads, two take less than half the CPU time for a photo that all do. With a GPU it changes only
  the prompts that choose what to read for text, which always run on the CPU. The power supply
  (`/sys/class/power_supply`) is read as part of the look. While a step runs, its progress has it read again, at most every 30 seconds. On a low
  battery the step is stopped, unless the user chose Continue; plugged in or unplugged since, it is stopped and the pass goes on at the
  other speed, without resting in between, as a run without the window ends when it rests. That waits while the speed makes no
  difference: during a download (that of the search files would start over), on a GPU, and while the faces are named. Of several batteries the fullest counts,
  and an unknown charge is a low one. An index
  found missing by a search overrides what was remembered, not the battery. A removal of the library cancels all of it. `IndexJob` runs it at nice 19 and
  idle I/O priority, which the worker inherits.
- **The cache limit stays in charge.** With `--make-way`, an internal flag only these runs pass, `chitra index --fetch` asks for the
  larger images with `make_way`. The sidecar, which knows what every client asked for, records each with a last-access time long
  past in the same write that adds it to the cache, so eviction takes them before anything the user opened, however the run
  ends; one the user ever asked for, before or after, is theirs. They are only
  fetched while the cache has 250 MB for large images that the user's don't use: a batch has to stay until it was read.
  Thumbnails are fetched as far as they don't take that room from the user's images; once they fill their own share
  (`cachelimit.h`), new ones only replace those of the oldest photos.
- **After the window has closed (#641)** a process of its own goes on: `chitra index-after-close`, an internal command
  (`src/indexafterclose.*`) that runs an `AutoIndex` with another host until that rests, and ends. `~Backend` starts it once the
  app's own run is gone, when `leavesWork()` says that this run would go on now: not after Stop or a failure, on a low battery, during a
  removal, or before the notice about the first download was shown. `allowed()` reads `icloud.work_after_close`, `search.index` and the pause from
  disk at that moment, and again in the new process. What the app knows from its session the host has from elsewhere:
  whether iCloud can be asked is the absence of `sign-in-needed` (and the first download that finds no session ends them all), and
  the cache limit is measured once per step. `index/settled` in `settings.ini` is shared, so neither repeats what the other finished;
  a step that starts removes it, as it may be interrupted.
  - It holds a record lock (`fcntl`) on `index-after-close.lock` and writes there how far it is. The kernel names the holder (`F_GETLK`), so
    `chitra stop` and a starting app send SIGTERM through a pidfd and wait on that until the process is gone, at most the 3 s
    `IndexJob` gives its worker and what killing it takes. The app quits only when the new process holds the lock (it says so on a socket,
    which takes about 0.1 s), so whoever comes next sees it.
  - **The app takes over**: `AutoIndex` ends such a run on its own thread as it is made, and again before each look, then goes on
    from what is done. The window doesn't wait for it, and there is no second run.
    A removal of the library waits for the same (`whenAlone()`), and a migration ends the run first (`CatalogDb::open`).
  - Nothing starts it but the app as it quits and [a command's sync](#reads-that-sync-621), and on a low battery or offline it ends instead of waiting. `CHITRA_POWER_SUPPLIES` names a stand-in for
    `/sys/class/power_supply` in tests.
- **Off** in tests (`Backend::Options::autoIndex`), with `CHITRA_OFFLINE=1`, in the bench and in the demo; the QA
  launchers set `CHITRA_SEARCH_INDEX=manual`.

### Setting up search in the app (#467)

With `search.index = "manual"`, or for a run the user continues:

`IndexJob` (`src/indexjob.*`, created on first use) runs **this same program as `chitra index --json`**, a
child process, so the build, the batches of downloads and the events are the
[command's](#image-index-435-445), and only one place knows them. With `--fetch` or `--fetch-thumbnails` the child is a
guest of the app's sidecar, as from a terminal, and that downloads.

1. A button opens `IndexSheet.qml`, which shows `IndexJob::plan`: the worker's `status`, asked offline so that asking
   downloads nothing. A missing model makes it a set-up, also with an index. If the worker's software isn't there it
   can't answer, and the plan has the most it can come to (`atMost`, from the sizes in `indexworker.h`). The
   graphics card's software is listed unless `gpu_runtime_downloaded`. Offline, only what is on this computer is looked
   at, without `--fetch`.
2. Start starts the child. Each of its lines moves the status text in the iCloud menu; there is no timer.
   `SyncStatus.qml` puts all work under the cloud: attention, no connection and a pause first, then sync, uploads, this
   run and the sidecar's passes after a sync (`background_progress`). The first is the headline, the others are lines below. The arrows
   turn only for sync and uploads: turning keeps the window and the compositor drawing at the display's rate, too
   much for something that can take hours.
3. Stop, quitting and removing the library send SIGTERM, which `chitra index` passes on. The worker keeps what it wrote.
   The sidecar is asked to remove the library only once the child is gone, and none starts before that is done: it would
   make `index.db` anew. Quitting, then or during any run, waits for the child, 3 seconds at most, then kills it and its worker; the window is gone by then.
4. When it ends, a search that shows no photos runs again, one that is still running does once it has ended, and People on
   screen counts again.

The worker only reads the catalog, so it may run during a sync. `index.lock` keeps a second build out,
also one in a terminal; the app then says so.

### Settings (F0.4)

`src/config.cpp` owns the user's settings in `$XDG_CONFIG_HOME/chitra/config.toml`.
One schema lists each setting's key, type, default, minimum and environment variable;
parsing, validation and saving all read it. Precedence is **environment variable >
`config.toml` > default**.

- **Reading.** toml++ reads the file (Q31), compiled into `config.cpp` from its headers,
  so it is a build dependency only. A value Chitra can't use (wrong type, out of range,
  unknown key) is logged to Diagnostics with its line number, the setting falls back to
  its default, and a notice says so. A syntax error means none of the file is used: like
  a file that can't be read (a folder anywhere on its path that can't be entered, or text
  that isn't UTF-8, counts too), the settings in force stay. At startup that means the
  defaults, with the cache evicted only by the low-disk guard until the limit is known.
  The app always starts.
- **Saving.** A setting changed in the app is saved off the GUI thread by changing only
  that line (toml++ says where its value is), or adding one under its table, so comments
  and order survive; a value equal to the default removes the line. Saves go through a
  temporary file and rename (`QSaveFile`, which follows a symlinked file), so an
  interrupted save leaves the old file whole. A file with a syntax error is never
  edited, and an edit is saved only if reading the result back gives the setting its new
  value. A save from the app also retires that setting's old `settings.ini` key, and
  fails (to be retried) if it can't. Saves and reloads take turns, and a value not saved
  yet still counts. The toast says the save failed; Diagnostics has the details.
- **Live edits.** A watch on the file and its directory (editors save by renaming a new
  file over the old one) reloads it off the GUI thread; only the newest read is applied,
  and none that started before a change made in the app. A file that can't be read keeps
  the settings in force.
  The cache limit applies at once (Preferences and Diagnostics follow it); the other
  settings at the next start, which Preferences says.
- **Preferences.** `PreferencesSheet.qml`, an in-window sheet (Q31) that Main.qml
  loads on first open (Ctrl+, or the sidebar's gear), shows one control per schema
  entry from `backend.settings` (type, value, default, minimum, whether it applies at
  once, and the environment variable overriding it) and saves through
  `backend.setSetting`, the same path as above. Labels, help and sections live in the
  sheet, since translations need literal strings; a UI test checks every schema entry
  has its row. A setting away from its default, and a section with one, offer a reset
  (built from the schema too), which sends `setSetting(id, null)`: that always removes
  the line, even one that spells out the default. *Open Config File* (Q34) runs
  `config::Writer::createDefaults` on the I/O pool, under the save lock: a missing file
  is written beside its place and `link()`ed in, so it appears whole and never replaces
  a file (one that appears meanwhile included). Settings still waiting to be saved go
  into the file, new or not, before it is opened, and it is read and watched at once
  (behind a dotfiles symlink it can sit outside the watched folder). Then the GUI thread
  hands the URL to `QDesktopServices` (`Options::openUrl` in tests).
- **Moving from `settings.ini`.** At startup, user settings an older Chitra kept in
  `settings.ini` move into `config.toml` once: keys the file doesn't set yet are added,
  and each leaves `settings.ini` only after the file holding it is saved (a line the user
  already wrote for it, even one of the wrong type, decides). If the save fails, the
  result wouldn't read back as those values, nothing is removed and the old values still
  apply. If the file can't be read or has a syntax error, nothing is removed either, but
  the old values don't apply meanwhile: the file may have changed them since (an old
  `writes = true` must not come back). If `settings.ini` can't be changed after a move,
  a warning says so. The move is tried again whenever the file changes.
  `settings.ini` keeps internal state only.

> **Important CloudKit Rule:** Signed asset download URLs from `cvws.icloud-content.com` expire. `MASTERS` stores `recordName` and file checksums, **never** persisted signed URLs. On any `4xx` fetch failure, `chitra-sync` re-queries `records/lookup` for fresh URLs and retries once.

### Usage recording (Q64)

An opt-in record of real use, for an agent to find slow spots and bugs ([Q64](product.md#owner-decisions)). The
setting `diagnostics.record` (`CHITRA_RECORD`) is off by default and takes effect at the next start. Nothing is sent
anywhere: the files stay in `$XDG_STATE_HOME/chitra/recording` (`CHITRA_RECORD_DIR` overrides it).

- **Off costs nothing.** No thread, file, event filter, signal connection or message handler exists; the few hot
  paths that record (`ThumbImageProvider`) test one atomic flag. CI's bench runs with it off.
- **On, recording doesn't distort what it measures.** An event is a fixed-size write into a ring of slots, claimed
  with one atomic increment, from any thread, with no lock or allocation. Strings (object names, notice text) are
  interned once, off the hot paths, into one of two halves of a string space: the writer moves to the other half as
  one fills, so long sessions keep their text.
- **A crash of the app loses nothing.** The ring is a `MAP_SHARED` mapping of a file on tmpfs,
  `$XDG_RUNTIME_DIR/chitra/recording-<hash of the recording directory>/ring`, so a store into it never waits for the
  disk (a page of a file on btrfs being written back can hold a store until the write ends). It is allocated in full
  before it is mapped; without a runtime directory, or with no room in it, the ring lives in memory instead and can't
  be recovered. It holds its session's first line too. A ring that wasn't stopped cleanly becomes
  `ring.recover.<session>` at the next start; the writer writes it out, marks that session as not ended cleanly, and
  deletes the file only once the lines are saved. A ring written out in full is deleted when the session ends.
  Restarting the computer clears tmpfs, so a crash of the whole system loses what wasn't written out yet. Lines that
  can't be written wait in memory for the next write, and the ring isn't marked as written until they are.
- **No polling.** A writer thread at the lowest priority sleeps until the window goes inactive or hidden, the ring
  is half full, a mark is made or Chitra quits. It then turns events into JSON lines in `recording/YYYY-MM-DD.jsonl`
  and adds a memory and CPU sample. Files older than 90 days are deleted at start.
- **What is recorded for every feature:** each click, double-click, key and wheel gesture with the object names
  under it and the time to the next frame (keys typed in password or code fields keep only their timing; a click
  is timed twice, from its press if that drew something before the release and from its release, and the longer is
  kept, so the time the button is held never counts); bursts of frames with the late ones; event-loop iterations over 8 ms;
  view, viewer and search changes; the search shelf opening, closing (and why) and the kind of what is picked
  there; image loads by tier and where they came from; notices, errors, the Diagnostics
  log and Qt warnings; sync phases; focus; startup milestones; marks (`!`). The exact fields are the comment at the
  top of `src/recorder.h`, which is the contract with the report.
- **The report:** `python3 scripts/recording_report.py` reads the files and prints Markdown for an agent. It leads with
  what got worse in the newest build compared with earlier ones, then the slowest interactions, what happened around
  each mark, notice and error text by length, Qt warnings, and a Sync section: runs and zone steps against the previous
  build (only runs that were done, whole, and steps not cut short are timed), requests that failed or were sent
  again, records skipped by reason, download failures by tier, stalls and exceptions, and what went on while no window
  was open. By default it reads only the installed app's sessions on
  this computer: development and test builds run with the same settings and would mix in.
- **The sync server records too.** Each client's `hello` (and the socket's `sync` line from `chitra-sync sync`) carries
  `record`, its own `diagnostics.record`. The first `true` turns `chitra_sync/recording.py` on, and it stays on until the
  server exits, so a sync, uploads and downloads that go on after the window closes are in the record. It writes its
  own session (`"proc": "sync"`, with the commit of the build that started it, from `CHITRA_COMMIT`) into the same day
  files, appending under the same `flock`. Off, nothing is set up: no thread, file, hook or patch, and each hook tests
  one module flag. On, events go into a bounded queue (20000, then counted as dropped), and a writer thread writes them
  out 5 s after the first one waits, at 256 waiting, at the end of a run and at exit, and otherwise sleeps. Only the
  writer waits for the file, so a lock another process holds on it never holds up a command; exit waits at most 0.5 s.
  Lines a write couldn't take are kept for the next (8 MiB, as in the app). What it
  records is per request, run, zone, batch or download, never per photo: HTTP requests to Apple (by patching
  `requests.Session.send` once it is on, with the attempt and wait of a request sent again; only an API's path is kept,
  anything else is named by its host), runs and each zone step (a run under way when recording starts is marked
  partial; a step that raised, gave up before its work was done (a failed lookup left to the next sync, a delta not
  read to its end) or that the run's stop or failure cut short is marked incomplete, as is a pass that gave way to a
  queued sync, whose run ends `yielded`),
  catalog write batches with their wait for the write lock, records skipped (summed per reason at a run's end, with
  three examples, each run its own), downloads by tier and the queue's depth, iCloud writes, the server's clients and
  why it exits, a stall (sync or downloads pending 60 s without progress, checked only while they are pending), and
  any uncaught exception, written out at once with the end of its traceback. Free text goes through `redact.py` whole, before
  it is cut to length; no token, cookie, password or Apple ID is recorded.
- **The image index after close** (`chitra index-after-close`) records its own session (`"proc": "index"`) when its
  config has the recording on: when it started, how long it ran, why it stopped and a failure's text.
- **Adding to it:** a feature whose slow or failing case doesn't show in those events records its own, through a typed
  function in `chitra::rec` (in the sidecar, `recording.event`), behind `rec::on()` (`recording.on`), and documents the
  fields in `recorder.h`. UI tests check that a real input produces the events the report relies on; the sidecar's
  `tests/test_recording.py` does the same against the fake CloudKit.

---

## 6. Sidecar Control Plane Protocol (`chitra` ↔ `chitra-sync`)

Each client (`ICloudSource` in `src/syncbridge.cpp`) connects to the library's server at `chitra-sync.sock` beside the catalog, sends one JSON line that says who it is, and after the server's `welcome` sends one JSON command per line and reads one JSON event per line, with log lines and its exit status on the same connection. When nobody welcomes it, it runs `chitra-sync start --db <path> --cache-dir <path> --session-dir <path>`, which starts the server, and connects again. All logs pass through `redact_text()`.

In `sync/src/chitra_sync/`, `starter.py` is `start` and `sync`, `hub.py` the server's side of the socket with its clients and roles, and `onlyone.py` the locks; `server.py` runs the protocol, sign-in, the start and end of each sync, writes and the resolver that looks assets up for downloads; `reading.py` (`CloudKitReading`, a part of `SyncServer`) is what a sync reads from iCloud: the crawl, `changes/zone`, Recently Deleted, albums, Shared Albums, and the media, details and people passes; `downloader.py` owns the download queue, its workers and cancellation, under its own lock; and `records.py` turns CloudKit records into catalog rows and URLs without making a request.

The full contract, **Sync Protocol v30**, with every command, event, field and the compatibility rules, is in [sync-protocol.md](sync-protocol.md). In short:

- Commands: `hello`, `auth_resume`, `auth_login`, `auth_2fa`, `sign_out`, `clear_library`, `sync_start`, `sync_stop`, `libraries_open`, `work_after_close`, `fetch_assets`, `cancel_fetches`, `set_favorite`, `delete_asset`, `deletions_apply`, `album_create`, `album_add`, `album_delete`, `album_waiting_cancel`, `album_remove`, `shared_album_add`, `shared_album_remove`, `shared_album_cancel`, `asset_link`, `shutdown`. Writes use a fresh CloudKit change tag, retry one record conflict, and persist only acknowledged changes.
- **Favorite (v5) & Delete (v7).** Both take 1 to 500 photos and answer for each one (v16); the sidecar writes them 100 at a time. Favorite overlays the pending hearts without mutating the shared snapshot or writing SQLite; a photo iCloud refuses, auth loss, sidecar exit or timeout rolls back what wasn't confirmed. Delete updates `CPLAsset.isDeleted = 1` (moving to iCloud Recently Deleted, never expunging), and triggers a verify reload after CloudKit confirms. The sidecar preserves confirmed writes against stale reads within an active sync; the next sync reads server state anew. Shared Libraries support both writes; Shared Albums remain read-only.
- **Pause Sync (v3).** The UI keeps the pause (`icloud/sync_paused` in `settings.ini`): while paused it sends no `sync_start` (sign-in, focus, `R`), and pausing sends `sync_stop`, which ends the running sync at its next checkpoint. `hello` carries the pause (v17), so a sidecar that starts while paused asks for no sync of its own either, as after an upload it can't read back. While paused with writes on and `canAlbums` off, focus and `R` send `libraries_open` (v9) instead, which only opens the libraries a failed discovery after sign-in left closed. On-demand downloads keep working, so the grid still fills in.
- **Mass-delete guard (v10).** Deletions iCloud reports are recorded in `pending_deletions` before the sync token passes them, and decided once per sync, after every zone is read: up to max(500, 5% of the library) are applied, more are held until the user chooses Apply. `settle_deletions()` in `db.py` decides. A deletion matches only the photo of its own zone: the Personal zone holds a private record, named like the photo, for many Shared Library photos, and its deletion leaves the shared photo as it is (#699). See [Held deletions](sync-protocol.md#held-deletions-v10).
- Events: `hello`, `capabilities`, `auth_state`, `sync_progress`, `background_progress`, `catalog_batch`, `albums_updated`, `favorite_result`, `delete_result`, `deletions_held`, `album_created`, `album_added`, `album_waiting`, `album_deleted`, `album_removed`, `shared_album_removed`, `shared_album_progress`, `shared_album_added`, `libraries_failed`, `asset_ready`, `asset_progress`, `asset_failed`, `asset_link`, `sync_ended`, `library_cleared`, `library_removal`, `shutdown`, `error`.
- Video playback adds `open_video`/`close_video` and
  `video_stream_ready`/`video_stream_failed`, gated by `hello.video_streaming`.
  The sidecar downloads the video into the cache and an ephemeral loopback range
  endpoint serves the player from that growing file, inside the sidecar's
  network/auth boundary; Qt consumes only local HTTP. Medium/rendered video is
  preferred. Seeks fetch from the seek point, a finished download becomes a normal
  cache entry (`asset_ready`), a stream closed early leaves nothing, and failures
  fall back to the complete download. See the protocol for cancellation and limits.
- `asset_link` (v15), gated by `hello.asset_links`, looks up iCloud's own link to an original for the MCP server's `get`. It is the one Apple URL that leaves the sidecar.
- Versions only add things (v16 is the one exception); each end ignores what it doesn't know.
- **Sign-out.** One `SyncServer` instance serves one session. Sign-out closes its catalog connection first (so a sync cut off halfway can't save a position past changes it never stored), then its pyicloud session (`SessionGuard`), deletes the session files, and hands the streams to a new instance. Requests that still hang keep only the retired instance alive; their results can't reach the files, the catalog or the UI. The UI fails whatever was waiting for a download.
- **Remove the library (v11).** `sign_out` with `remove_library` also deletes the rows, cached files, the image index (`index.db` with its `-wal`/`-shm`), pasted images, catalog backups and `chitra-sync.log`, then compacts the database so no deleted row can be read from it. A `library-removal` file next to the catalog marks it as under way, so one cut short resumes at the next `hello`. See [Removing the library](sync-protocol.md#removing-the-library-v11).
- **Capabilities (F0.6, v2).** After `hello` and after every `auth_state`, the sidecar sends `capabilities` (`canFavorite`, `canHide`, `canDelete`, `canUpload`, `canAlbums`, `canSharedAlbums`). Each is true only when the UI's `icloud.writes` switch (sent with `hello`) is on, the session is usable, and the sidecar implements that write; `canAlbums` also needs the opened Personal library to accept a new album, which the sidecar opens right after sign-in (paused or not), so it turns on then, with another `capabilities` event; so does `canSharedAlbums` (v26), if the account has Shared Albums. The UI enables write actions from these flags (`Backend.canFavorite` …) and treats everything as off until told otherwise and whenever the sidecar stops.

**`catalog_batch` coalescing (F0.8b, backward compatible).** The sidecar sends `catalog_batch` only after the changes it reports are committed. The first change after a quiet period is sent at once, so the first crawl page still appears immediately; after that, changes are summed and sent at most once per second (`CATALOG_BATCH_MIN_INTERVAL_SEC`). Anything pending is always sent before `sync_progress` with `phase: "idle"` (the media types backfill sends more after the first of the two), including when a sync stops on an error, so a reload on the idle transition sees every change. The counts in an event are totals since the previous event. `deleted` counts rows that went from shown to deleted exactly once each; `inserted` and `updated` stay approximate, as before (`updated` is always 0 and changed rows count as `inserted`). The UI only uses the event as a reload signal, and a consumer that sums the counts gets the same totals as before. At 300k assets the initial crawl sends 7–8 events instead of 1,501.

**Scale behaviour of the sidecar (F0.8b).** Measured with `bin/sync-scale` (fake CloudKit, 300k assets):

Album membership has a separate durable `sync_zones` checkpoint,
`PrimarySync:AlbumMembers`. It is marked pending before a full crawl or album
change can advance the library token, and completed only after album listing and
all membership crawls succeed. A missing or pending checkpoint triggers album
sync on the next refresh even when the library has no new changes. Cancellation
keeps existing membership; shared albums likewise retain their previous ctag until
their complete membership has been fetched.

Album sync lists every user album but reads the members only of those with
`albums.members_pending = 1` (migration 018, #432). The flag is cleared in the
transaction that stores an album's complete membership, so an interrupted pass goes on
at the next unread album, and an album that keeps failing is retried alone with its
stored members kept. A zone delta sets it, before its token is saved, on the albums it
names: a changed `CPLAlbum`, or the album in a relation's name (`<item>-IN-<album>`), since
a photo joining or leaving an album does not touch the album's record. New and
returning albums start with it. It is set on every album when changes may have been
missed or can't be placed: a crawl that takes a new token, a changed relation whose name can't be
read, a photo that is live again after being deleted or hidden (listings leave such
photos out, and its return changes no album; this alone doesn't start a pass), and once by
the upgrade. An album is the unit: one that is interrupted is read again from its first page.

- *Initial crawl* stores newest-first pages of 100 assets, 200 rows per write transaction, with `crawl_offset` committed in the same transaction, so a crash at any point loses at most one uncommitted batch. Offsets are only estimates of where to continue. Every page after the first starts one rank before the last stored asset and must reach back to the crawl frontier (the capture time of the oldest stored asset). If it doesn't, remote deletions moved assets up, and the crawl rewinds (doubling) instead of skipping them. The crawl ends on an empty or short final page, not on the album count read when it started, so photos added during a crawl don't push the oldest assets past the end. De-duplication remembers only the last 1,000 ids, and only assets about to be downloaded are kept in memory.
- *`changes/zone`* is applied while it streams: 500 changed assets are converted and upserted at a time, and deletions are recorded, then applied when the sync has read every zone, in transactions of 500 rows. Memory and lock hold stay flat for any delta size. The delta brings whole records, so a photo is stored from them, and `records/lookup` is asked only for what they lack (#825): the master of an edited photo, which changed without it, or a record whose last version came as an error, without a field every photo has (`_ROW_FIELDS`) or with a file but not its fingerprint (`_ROW_FILES`). After each applied step, the token of the last `changes/zone` page read in full is saved, so a delta that fails part way keeps its progress and the next sync continues there. Changes whose lookup fails stay pending: the token never moves past a page that was not fully applied, and the UI gets an `error` event. A delta that iCloud rejects before its first record (a stale token) still falls back to the newest-first crawl, as in v0.1; an unreachable, overloaded or throttling iCloud does not. Tombstones only mark rows `is_deleted = 1`; the sidecar never removes rows. They carry no record type, so a photo removed from an album is recognised by its relation name (`<item>-IN-<album>`) and a deleted album by its stored id; both refresh the albums and leave the photo alone. A deleted `CPLMaster` record marks its assets deleted, with one table scan per 500 masters (there is no `assets.master_id` index). The Personal Library's zone holds a stand-in for each Shared Library photo (a `CPLAsset` with `isSparsePrivateRecord`, and no master), which Apple's devices keep changing: the delta is read as raw `changes/zone` records so that a live stand-in is passed over without a lookup (#793). It still marks the zone changed, for Recently Deleted and the faces, and its tombstone is applied like any other.
- <a id="recently-deleted"></a>*Recently Deleted (#24)* is a third read. The crawl's index leaves deleted photos out and a delta only reports what changed since its token, so photos deleted before the first crawl, or while a token was stale, reach the catalog only when the sidecar lists `CPLAssetAndMasterDeletedByExpungedDate` in each zone. It does so in a sync in which the zone changed (a crawl, or a delta that reported anything), before the mass-delete guard decides, and until one listing has been read to its end, tracked by a `<zone>:RecentlyDeleted` row in `sync_zones`; an unchanged zone costs no request. The listing is all or nothing: it is read to an empty page before anything is written, and a failed, refused, interrupted or odd listing (a record that isn't deleted, a page that repeats the one before) changes nothing and is read again by the next sync. A zone is not listed until its first crawl is done, because an unfinished crawl resumes from the oldest row it stored. An index can be behind its records, so a photo restored a moment ago may still be listed: before a listed photo that is live in the catalog (and has no deletion recorded) is reported deleted, its record is read by name with `records/lookup`, as a delta reads it, and that record decides. A photo it says is live stays live; a lookup that fails or lacks the record fails the listing. Usually no listed photo is live here, and this costs no request. One function writes it, `SyncDatabase.apply_recently_deleted_listing`, and it never takes a live photo down. A listed photo that is live in the catalog has its deletion recorded in `pending_deletions`, like any deletion iCloud reports, and the mass-delete guard (F2.14) decides about it together with the deltas' in the same sync: `_mark_deleted()` stays the only writer. A listing that fails records nothing and does not hold that decision up, so a broken index can't stop deletions for good; the cost is that one wave can be judged in two parts, the delta's now and the listing's at a later sync, each within the limit. `in_recently_deleted = 1` and `expunge_epoch_ms` are stored at once, also on a photo whose deletion is still held, so the photo enters the view when the deletion is applied (also by the user's Apply after a restart) and never if iCloud reports it live again. Rows the catalog had in Recently Deleted that a complete listing lacks only lose `in_recently_deleted`. **No row and no cached file is removed** for a photo iCloud removed for good (Q41). `is_deleted = 1` covers both "in Recently Deleted" and "gone from iCloud", and `in_recently_deleted` tells them apart; rows deleted before migration 016 start at 0 and join the view with the first listing. A delete Chitra writes sets both at once and never counts toward the guard. The UI's Recently Deleted view reads `in_recently_deleted != 0 AND is_deleted = 1 AND is_hidden = 0` (hidden photos are in no view yet) through the partial index `idx_assets_recently_deleted`, within the library the user chose, always as a whole (photos enter and leave it without a new rowid), and reads `expunge_epoch_ms` for that view only. It shows days remaining only for a date 1 to 40 days ahead.

  What this rests on, and how far it has been checked:

  | Point | Status |
  |---|---|
  | Delete is `CPLAsset.isDeleted = 1`; the record stays | Confirmed in pyicloud's source (`PhotoAsset.delete`); Chitra's delete and the upload probe's cleanup (#235) send the same write |
  | Recently Deleted is the index `CPLAssetAndMasterDeletedByExpungedDate` (`CPLAssetDeletedByExpungedDate` for counts) | Confirmed in pyicloud's source (`SmartAlbumEnum.RECENTLY_DELETED`); the request Chitra sends is pinned to pyicloud's own by a test. Not yet run against a live account |
  | The index answers in Shared Library zones | **Unverified.** pyicloud offers it for the Personal library only. If it doesn't, those zones' deleted photos still arrive through `changes/zone`, and are never taken out of the view by a listing |
  | The index pages by `startRank` and ends with an empty page | **Unverified** live (pyicloud pages every index this way) |
  | Asset records carry `isExpunged` and `dateExpunged` | Field names confirmed in pyicloud's desired keys; contents **unverified** |
  | `dateExpunged` is when iCloud will remove the photo | **Unverified.** It could be when the photo was deleted. A date that isn't 1 to 40 days ahead shows no number, so the wrong reading shows nothing rather than a wrong count |
  | A photo removed for good arrives in `changes/zone` as a tombstone (no record type) | **Unverified**; only the fake CloudKit says so. It could be an update with `isExpunged = 1`, which is why a record marked expunged is never shown in the view |
  | Restore is `isDeleted = 0` | **Unverified**; pyicloud has no restore. Not used yet |

  `./bin/qa live-probe --recently-deleted` asks a live account the read-only ones ([qa.md](qa.md)).
- *Write lock:* every sidecar write is one `BEGIN IMMEDIATE` transaction. Bulk writers (deletions and delta upserts) pause about as long as they held the lock, up to 50 ms, before the next transaction. Back-to-back transactions would otherwise starve the UI's writers, whose SQLite busy handler sleeps up to 100 ms between retries. A PASSIVE WAL checkpoint runs at the end of each sync.
- *Download queue:* a heap ordered by priority. Viewer/export requests come first, then on-screen thumbnails in request order, then eager and background thumbnails newest capture first. The viewer's read-ahead (`display` at `normal` priority) waits with background thumbnails behind every `high` request and starts only while another viewer worker stays free, so the photo the user steps to never queues behind it. At most two are waiting or running (`READ_AHEAD_DOWNLOADS`); more are dropped, so stepping quickly past photos that aren't on disk can't pile up guesses the read-ahead never cancels. Images and videos for `chitra export` (`export` priority) come after the read-ahead under the same worker rule, but are never dropped; its thumbnails go right after those on screen. At most four of all these run at once (`EXPORT_DOWNLOADS`, the owner's limit), counting one the window asked for once only a command still wants it. Those already arriving when the window leaves them may go past four until their next request, which then waits; so may the lookup of a new master record that such a one asks for after its first. Thumbnail workers with no thumbnail to fetch take waiting `display` images too while the user waits for nothing, but no originals or videos, which would keep them busy for long, and leave one worker free beside preview sources. While the user waits for something, they add no thumbnail export to one that runs. Exports are looked up apart from the window's thumbnails: the worker that needs one asks for it and the next 24 that wait, one lookup at a time (in a Shared Album for it alone, whose page brings its neighbours). A photo the window opens meanwhile leaves that queue and is looked up at once. Every request for an export, from opening the libraries to the download, goes through `_ask_for_download`. When iCloud throttles one (429, or 503 with `Retry-After`, or a record in a lookup's answer, from the moment that answer arrives), none goes out for as long as it asks (30 s if it doesn't say, at most 5 minutes); then they go one at a time until the connected commands have left. A photo whose own request or record is throttled a second time fails. The window's own downloads go on. Exports don't hold up uploads. One already running is marked as waited for when the user steps onto it; a cancelled one the read-ahead asks for again is still abandoned, freeing its worker. Each `(asset, tier)` has at most one live entry. Re-requesting an item at a higher priority moves it up at once; before F0.8b it waited at its old priority. `cancel_fetches` drops queued items and their state immediately, and cancelled heap entries are compacted, so memory follows what the UI is currently asking for rather than everything it ever asked for. The upload queue starts its next file only when no viewer/export or on-screen request is queued or running; the download queue's condition variable wakes it, so it needs no timer. The resolver batch-resolves (`records/lookup`, 25 assets per RPC) only what workers are downloading plus the next 100 queued items. That always fits the 200-entry live-asset cache, so each asset is looked up once instead of being evicted and looked up again.

---

## 7. Key Workflows & Lifecycle Diagrams

### 7.1 Auth, Initial Sync & Incremental Refresh Flow

```mermaid
sequenceDiagram
    actor User
    participant UI as "chitra (C++ / QML)"
    participant DB as "SQLite WAL (catalog.db)"
    participant Sync as "chitra-sync (Python)"
    participant Apple as "iCloud (IDMSA + CloudKit)"

    User->>UI: Launch chitra (window opens < 0.3s)
    UI->>DB: Day skeleton + counts + newest 2,000 photos (worker thread); rest streams in
    DB-->>UI: Immediate offline grid from cached thumbs
    UI->>Sync: connect to chitra-sync.sock (run chitra-sync start if none listens) + auth_resume

    alt Cached trusted session is valid
        Sync->>Apple: Validate session token
        Apple-->>Sync: 200 OK (trusted)
        Sync-->>UI: auth_state = authenticated
    else No session or expired (~60 days)
        Sync-->>UI: auth_state = needs_login (or session_expired)
        User->>UI: Enter Apple ID & password in dialog
        UI->>Sync: auth_login
        Sync->>Apple: SRP-6a signin/init + signin/complete
        Apple-->>Sync: 2FA required (HSA2)
        Sync-->>UI: auth_state = needs_2fa
        User->>UI: Enter 6-digit code
        UI->>Sync: auth_2fa
        Sync->>Apple: Validate 2FA + 2sv/trust
        Apple-->>Sync: Trusted session cookies
        Sync-->>UI: auth_state = authenticated
    end

    UI->>Sync: sync_start (incremental)
    alt First sync (no syncToken yet)
        Sync->>Apple: Fetch PrimarySync + SharedSync zone syncTokens + counts
        loop Newest-first pages (100 items, each overlapping the stored frontier by one)
            Sync->>Apple: records/query (DESC by assetDate)
            Apple-->>Sync: CPLAsset + CPLMaster batch
            Sync->>DB: Upsert 200 rows + crawl_offset in one WAL transaction
            Sync-->>UI: catalog_batch (coalesced) + sync_progress
        end
    else Subsequent sync (on window focus or R)
        loop Each changes/zone page (bounded steps, F0.8b)
            Sync->>Apple: changes/zone (since syncToken)
            Apple-->>Sync: New/edited records + deleted tombstones + page syncToken
            Sync->>Apple: records/lookup for what the changed assets lack, if anything (500 per step)
            Sync->>DB: Upsert + record deletions in short WAL transactions, then save page token
        end
        Sync->>DB: Every zone read: apply the recorded deletions, or hold too many of them
        Sync-->>UI: catalog_batch (coalesced, flushed before idle)
    end
```

### 7.2 50k+ Grid Scroll, Viewer Open & Drag/Export Flow

```mermaid
sequenceDiagram
    actor User
    participant QML as "QML ListView / Viewer"
    participant Prov as "ThumbImageProvider"
    participant Cache as "CacheManager (2-Tier)"
    participant Sync as "chitra-sync"
    participant CDN as "Apple Asset CDN"

    Note over User,QML: Scrolling 50,000+ thumbnail grid
    QML->>Prov: requestImageResponse(assetId, tileSize * dpr)
    alt In QCache (RAM)
        Prov-->>QML: Return QImage immediately
    else On disk (Tier 1 pinned thumb)
        Prov->>Cache: thumbnailPath(assetId)
        Cache-->>Prov: Path hit
        Prov->>Prov: Decode on QThreadPool + Display P3 -> sRGB
        Prov-->>QML: Emit QImage
    else Not yet downloaded
        Prov->>Sync: fetch_assets(tier=thumb, priority=high)
        Sync->>CDN: Download resJPEGThumbRes
        CDN-->>Sync: JPEG bytes (~15 KB)
        Sync->>Cache: Atomic write to thumbs/ab/cd/...
        Sync-->>Prov: asset_ready(thumb)
        Prov-->>QML: Decode & emit QImage
    end

    Note over User,QML: User fast-flings scrollbar past row
    QML->>Prov: cancel() on recycled delegate
    Prov->>Sync: cancel_fetches(offscreen asset_ids)

    Note over User,QML: User clicks photo or presses Enter
    User->>QML: Open full-window viewer
    QML->>Prov: Request edited JPEG derivative (Tier 2a)
    Prov->>Cache: displayImagePath(assetId)
    opt Cache miss
        Prov->>Sync: fetch_assets(tier=display, priority=high)
        Sync->>CDN: Download edited/medium JPEG (re-lookup on 4xx)
        Sync->>Cache: Atomic write + LRU check
    end
    Prov-->>QML: Render full-window image (P3 -> sRGB)

    Note over User,QML: User hits Ctrl+S (Export Original)
    User->>QML: Export
    QML->>Cache: requestOriginal(assetId) (Tier 2b)
    opt Original not cached
        Cache->>Sync: fetch_assets(tier=original, priority=high)
        Sync->>CDN: Download untouched HEIC/JPEG bytes
        Sync->>Cache: Atomic write + LRU evict oldest originals
    end
    Cache-->>QML: Byte-copy original to destination

    Note over User,QML: User drags photos out (#2)
    User->>QML: Press tile, drag past threshold
    QML->>Cache: beginDragOut: pick each photo's drag file
    opt Some not cached (button still held, placeholder + busy cursor)
        Cache->>Sync: fetch_assets(tier=display|original|video, priority=high)
        Sync->>Cache: Atomic write
    end
    Cache->>Cache: Stage reflink or copy under cache/drag/<batch>/<real name> (I/O pool)
    Cache-->>QML: QDrag with text/uri-list + preview (count badge)
```

One export ends in one message that counts every photo, however its files finish (cached copy,
download, write error). A failed export stays on screen until it is dismissed or the next
action; another export's success is added below it. When the iCloud session ends or the
sidecar stops, photos still downloading count as failed, so an export never waits forever.

Every download the UI asks for goes through `Backend::requestAssetFromSource`, which decides
whether it can arrive (#161). Without a sidecar nothing can. Without a usable session
(`needs_login`, `session_expired`, `offline`, `account_mismatch`…) the sidecar holds queued
fetches until the next sign-in: thumbnails may wait for that and arrive with it, but a drag,
a copy, Open with…, the viewer's still, original or video, and an export end at once with the reason,
under the asset's own source (`icloud` or `icloud_shared`). Requests sent while the session
is `resuming` wait for it; if it turns out to be gone, those same callers end then. So does a
download the sidecar queued again, without an event, because a newer sign-in replaced its
session (#318): every sign-in ends with an `auth_state`. Cached media opens either way.

Drag-out hands other apps a file they can use, not necessarily the original: HEIC, RAW,
edited photos and Live Photo stills go out as iCloud's display JPEG (the viewer's image,
with edits) named `<name>.jpg`; unedited JPEG/PNG/GIF/WebP photos as their original; videos
as the cached original, else the playback copy. The `drag.format` setting (#283) changes the
photo part: `jpeg` sends the display rendition for every photo (a JPEG, except when iCloud
serves the HEIC itself, which keeps its real extension rather than being converted), `original` the original file under
its own name (a missing one downloads like any other); videos are unaffected. Linux has no file promises (XDS is X11-only
and ignored by browsers), so the system drag starts only once every file is on disk; until
then an in-window placeholder follows the pointer and the busy cursor follows it outside.
Releasing early keeps the downloads going and says to drag again. Staged batches live under
`<cache>/drag/`, are swept after an hour on the next drag and all at startup. A reflink
costs no disk space; file systems without reflinks (ext4) get a full copy, never a hard
link, so an app that edits a dropped file cannot change the cached original. Releasing
while files are being staged stops before the next file and removes the batch. A drag
needing more than 50 downloads is refused in favour of Export.

The same drag can end on a sidebar album (#574). Until the system drag starts it is the
window's own and needs no files: releasing over an album adds the photos and cancels the
downloads only this drag asked for, and if the files can't be handed out (too many, a failed
download) while there is an album to drop on, the reason waits for a release elsewhere. Once it
has started, the window's drop area knows it by its source (`Backend`), takes it over the
sidebar's rows alone and uploads nothing of it.

Open with… (#17) takes one photo or video and hands out its original, as Export does. The
I/O pool copies it (`handout::create`, reflink or full copy) to
`/var/tmp/chitra-open-XXXXXX/<real name>`, or under `$TMPDIR`: a new 0700 directory with a
0600 file, on disk because a long video in `/tmp` or the runtime directory would sit in
memory. `PortalRequest` then calls the portal's `OpenURI.OpenFile` with a read-only file
descriptor and `ask`, so the desktop's chooser picks the app and remembers the last one.
Without a portal or an app chooser the copy opens in the default app
(`QDesktopServices`), with a notice. Cancelling or failing removes the copy at once. One that
an app was given stays, also after Chitra quits, as nothing says when that app is done with
it; the next Open with… or start removes copies untouched for a day. A newer Open with…
replaces one still downloading or choosing; a copy whose chooser it closed goes by age too, as
an app may have been chosen just before.

### 7.3 Sync & Auth State Machine

```mermaid
stateDiagram-v2
    [*] --> OfflineBrowsing : "App launch (loads SQLite + local cache)"

    OfflineBrowsing --> ResumingAuth : "iCloud source enabled"

    ResumingAuth --> Syncing : "Cached session valid"
    ResumingAuth --> NeedsLogin : "No session or expired"
    ResumingAuth --> AdpBlocked : "PCS web-access denied"

    NeedsLogin --> Needs2FA : "SRP login ok, 2FA required"
    NeedsLogin --> Syncing : "Already trusted"
    NeedsLogin --> AdpBlocked : "PCS timeout / web access off"

    Needs2FA --> Syncing : "2FA verified + trust_session ok"
    Needs2FA --> NeedsLogin : "Invalid code / cancelled"

    AdpBlocked --> ResumingAuth : "User enables web access & retries"

    Syncing --> IdleOnline : "Crawl or changes/zone complete"
    Syncing --> RateLimited : "HTTP 429 / 503 backoff"
    Syncing --> OfflineBrowsing : "Network lost"
    Syncing --> NeedsLogin : "401 / session invalidated"

    RateLimited --> Syncing : "Backoff elapsed"
    IdleOnline --> Syncing : "Window focus or manual R"
    IdleOnline --> OfflineBrowsing : "Network lost"
```

---

## 8. UI Layout, Shortcuts & Visual Rules

Following `omarchy-make-app` conventions:
- **Window layout:** Two-pane split (`Sidebar` 220px collapsible, with a button in the page header to bring it back while hidden + `Content Area` with header bar, virtualized chronological grid, and right-edge year/month scrubber rail). Viewer overlays the content pane cleanly on `Enter`/click and returns to the exact scroll position on `Esc`.
- **Visual details:**
  - Opens scrolled to **newest** with an "N new" badge and a dot on photos added since the newest ones were last seen. Two seconds at the top of All Photos in the focused window counts as seen (saved in `sources.last_opened_epoch_ms`); the marks clear on the next view change or window focus. Clicking the badge jumps to the newest photos.
  - Shows a photo/video glyph on every grid tile, with an additional `LIVE` label on Live Photos and a runtime (`1:23`, `1:02:05`) beside video glyphs when known. CPLAsset `duration` is already milliseconds and is stored directly in `assets.duration_ms` (0 = unknown).
  - Follows Omarchy live palette (`theme.background`, `theme.foreground`, `theme.accent`, `theme.accentForeground`, `theme.light`), `theme.radius` rounding (the grid's photos keep a small one of their own, Q70), Hyprland's `animations:enabled` (`theme.animations`), Hyprland's touchpad scroll factor (`theme.touchpadScrollFactor`, which `WheelScroller` compensates when it is below 1), desktop font size, and Omarchy/system-locale translations (`src/i18n/*.json`, RTL-ready).
- **Keyboard shortcuts (all disabled while a text field has focus):**
  - `Arrow keys` / `H J K L`: navigate grid tiles; `←`/`→` step in viewer
  - `Enter` / `Space`: open selected photo in viewer (`Esc` returns to grid)
  - `Alt+←` / `Alt+→` and the mouse's side buttons: back and forward through a session-only history (`NavHistory`, owned by `Backend`, capped at 50 steps). A step stores the view and filter, the grid position by photo identity and how far its row was scrolled past the top (and its place in its day, which stands in for a photo that has not loaded yet), the open photo, and the Places viewport. Opening a view, album, photo or Places, a timeline or search jump, and Show on map add steps; scrolling, focus moves, viewer `←`/`→` and map panning update the current one. `Esc` out of the viewer is a step back. A grid behind Back reloads in chunks, so the photo shows at once from the saved step and rejoins its grid once that chunk loads
  - `Shift+Click` / `X`: multi-select photos for batch export
  - `Ctrl+C`: copy current photo (edited JPEG) to clipboard; a video is copied as a file URL, staged under `<cache>/clipboard/` (latest copy only)
  - `Ctrl+S`: export original(s) via `xdg-desktop-portal`
  - `Ctrl+O`: open the current photo or video with an app picked in the desktop's chooser
  - `F`: toggle the current photo/video’s iCloud favorite (write switch and capability required)
  - `R`: manual refresh (`changes/zone` sync)
  - `S`: toggle sidebar
  - `Shift+S`: fullscreen slideshow (`SlideshowView.qml`, loaded only while it runs). It steps the viewer, so it follows the viewer's order and photos and leaves the grid on the last one shown; the next photo loads behind the one on screen and replaces it only once decoded. Display images are the photo or nothing (the provider fails rather than draw a placeholder for them), so a photo with no still is skipped; when every other photo fails, the one on screen stays and the search runs again each interval. A search runs 50 photos per interval; one with nothing on screen yet ends the slideshow with a notice instead. What happens on each event (interval, photo ready or failed, keys, catalog changes) is one function of a small state in `slideshow.mjs`, tested directly. While it runs, `IdleInhibitor` holds idle off through `xdg-desktop-portal`'s Inhibit interface, without waiting for or needing the portal
  - `?`: shortcut help overlay
  - `Q`: quit

---

## 9. Scope Boundary & Future Extensions

The v0.1 boundaries (`CatalogDb` migrations, `PhotoRowModel`, lazy `Loader` subsystems, and the `chitra-sync` JSONL protocol) support future extensions without changing the core process architecture:
- **Square vs. Aspect-ratio grid toggle** — `PhotoRowModel` already holds `width`/`height` per asset, so justified-row layout is a second layout mode inside `PhotoRowModel`.
- **Further write actions (Hide, Delete/Trash, Album edits)** — adds mutating commands to the `chitra-sync` JSONL contract behind capability flags.
- **Search & filtering** (date range, camera, filename, location) — SQLite FTS5 index alongside `ASSETS`.
- **Optional Rust `chitra-sync` rewrite** — drop-in replacement implementing Section 6's JSONL contract & Section 5's SQLite schema.
