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
2. **Both `PrimarySync` and `SharedSync-*` are load-bearing:** Users with an iCloud Shared Library can have the majority of their 50,000+ items in `SharedSync-*` alongside their personal `PrimarySync` zone. Chitra merges all non-deleted private & shared-library zones into unified `All Photos` and `Favorites` views; the [library switcher](arch/ui-and-grid.md#library-switcher-both-personal-shared) can show one library alone.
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
| **HEIC & Color Handling** | **Apple edited JPEG derivatives first; `kimageformats`/`libheif` in-process; Display P3 → sRGB via `QColorSpace`** | Spawning `ffmpeg` per image | Apple serves edited JPEG derivatives directly (thumbnail, medium and full size, on the `CPLAsset`; the `CPLMaster` has the photo as taken) for grid, viewer, clipboard and converted exports; "Export Original" is a raw byte copy. `ffmpeg` subprocesses add spawn latency and drop ICC/Display P3 profiles. |
| **CloudKit Sync Strategy** | **Capture `syncToken` before newest-first crawl, then `changes/zone` incremental sync + tombstones** | Periodic `records/query` polling | `startRank` pagination drifts when new photos arrive and cannot detect deletions. `changes/zone` handles additions, edits, favorites, and tombstones cleanly (with stale-token full resync fallback). |
| **Refresh Trigger** | **Window activation (focus) + manual `R`** | Periodic timer polling | Matches "I just took a photo on my phone and opened Chitra", avoids rate-limiting Apple auth, and follows Omarchy's event-driven rule. |
| **Sidebar Scope (v0.1)** | **`All Photos` + `Favorites` + iCloud source** | Full user iCloud Albums (`CPLContainerRelation`) in v0.1 | User albums require separate per-album relation queries and nested folder trees; deferring to v0.2 accelerates shipping the core recent-photos workflow. |

---

## 3. High-Level System Architecture & Process Boundaries

Chitra is split across the **UI process** and the **sidecar**, communicating over two strict contracts:
1. **Control plane:** newline-delimited JSON (`JSONL`) between `SyncBridge` (C++) and `chitra-sync` (Python), over the Unix socket of the library's one sidecar server (#617). `SyncBridge` connects to it itself, and runs the short `chitra-sync start` to start the server when nobody listens there (#661).
2. **Data plane:** shared **SQLite database in WAL mode** (bulk writer: `chitra-sync`; the C++ UI reads and makes short writes off the GUI thread) + atomic files in the two-tier disk cache.

**Single instance (F0.5).** A third contract keeps one UI process per catalog: the first `chitra` owns a session-bus name and exports the freedesktop.org `Application` interface (`Activate`, `Open`) at the matching path (`SingleInstance`). A later launch calls `Open(uris, platform_data)` (or `Activate` without arguments), carrying `XDG_ACTIVATION_TOKEN` as `activation-token`, and exits before it builds a window or opens the catalog. The running instance raises its window with that token and emits `openRequested(uris)`: a `chitra:show/<percent-encoded source|id>` URI opens that photo in the viewer (`chitra show`, #18; a first launch with that argument does the same), and other URIs wait for the file-manager entry (#238). The same object also exports `org.chitra.Library`, with `ProposeAlbum(title, ids, platform_data) -> json` for `chitra propose album` (see [Album proposals](arch/albums.md#album-proposals)). Any program on the bus can call these, so they check `CatalogDb::mayLeaveApp` themselves: a hidden, deleted (also one still held) or unknown photo is never shown or proposed for them. A proposal stays on screen for the user to answer. Commands that need a file or a link from iCloud don't ask the app: they [share its sidecar](arch/cli-and-mcp.md#downloads-for-the-commands-500-619). The account's own catalog (`~/.local/share/chitra` under the login's home from the password database, not `$HOME`) takes the plain name `org.chitra.Chitra`, so a file manager can later activate Chitra by name (#238). Any other data directory (a sandboxed `XDG_DATA_HOME` or `HOME`, a QA run, a bench, a test) takes `org.chitra.Chitra.i<hash of the data directory>`, so it never reaches the installed app. No session bus, or a name holder that does not answer, means the app simply starts alone.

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
- **The same boundary without a window (#500):** `chitra export`, `chitra index --fetch` and `chitra mcp` start `chitra-sync` for one request, also while the app is closed. Whoever needs it connects to the one server of the library, which ends with its last client, once it has no work left ([details](arch/cli-and-mcp.md#downloads-for-the-commands-500-619)).
- **Demo mode stays outside it (#178):** `chitra --demo` is a separate `chitra` process with no sidecar at all. It copies the sample library (`share/chitra/demo`, built by `tools/demo/build_demo.py`) into a temporary folder, gives Backend that folder as its data and cache directories, and points `XDG_CACHE_HOME` there so Qt's own caches stay out of `~/.cache/chitra` too. With no sidecar there are no capabilities, so no iCloud writes. It takes no part in single instance (no bus name claimed or forwarded to), so it never stands in for the real library's window; if the demo can't start, it prints the error to stderr and exits non-zero without touching the real library or single instance. Quitting removes the folder; **Sign in to iCloud** quits and starts normal `chitra --sign-in` with the environment from before the demo. Entering or leaving the demo starts the next process only after this one's window, Backend, sidecar and bus name are gone, so the successor claims the name and never shares the catalog with a sidecar that is still stopping.

---

## 4. Subsystem Specifications

Each subsystem's contracts, schema details, and lifecycle notes live in its own file under `docs/arch/` so edits to one area do not collide with another:

| Subsystem | Document | Covers |
|---|---|---|
| **UI, Grid, Viewer & Places** | [docs/arch/ui-and-grid.md](arch/ui-and-grid.md) | C++/QML interfaces, `GridAsset` / `CatalogLoader` / `PhotoRowModel` / `ThumbImageProvider` contracts, previews, Places pins & tiles, Info panel, library switcher, drag/export/Open with…, UI layout & shortcuts |
| **Catalog, Cache & Settings** | [docs/arch/catalog-and-cache.md](arch/catalog-and-cache.md) | SQLite WAL ER schema, catalog revision triggers, media kinds, asset details, people & confirmed faces, schema migrations (`F0.3`), two-tier cache layout, `config.toml` settings (`F0.4`) |
| **Sidecar & Sync Engine** | [docs/arch/sync.md](arch/sync.md) | `chitra` ↔ `chitra-sync` control plane summary, capabilities, mass-delete guard, `catalog_batch` coalescing, initial crawl, `changes/zone`, Recently Deleted, download queue, first-sync discovery order, auth/sync lifecycle diagrams ([full wire spec](sync-protocol.md)) |
| **Albums** | [docs/arch/albums.md](arch/albums.md) | Album proposals (`chitra propose album`), adding to user & Shared Albums, Shared Library waiting queue, deleting albums, removing photos |
| **CLI & MCP Server** | [docs/arch/cli-and-mcp.md](arch/cli-and-mcp.md) | Headless CLI reads (`search`, `info`, `albums`, `people`, `stats`), command downloads, reads that sync, MCP server (`chitra mcp`, resources, large-file links) |
| **Image Index, Search & People** | [docs/arch/image-index.md](arch/image-index.md) | `chitra_index.py` worker contract (SigLIP 2, PP-OCRv6, YuNet/SFace, face naming), description helper, `IndexReader`, in-app search & people, auto-indexing & setup |
| **Usage Recording** | [docs/arch/recording.md](arch/recording.md) | Opt-in ring buffer (`Q64`), crash recovery, sync & index-after-close sessions, `scripts/recording_report.py` |

---

## 5. Scope Boundary & Future Extensions

The v0.1 boundaries (`CatalogDb` migrations, `PhotoRowModel`, lazy `Loader` subsystems, and the `chitra-sync` JSONL protocol) support future extensions without changing the core process architecture:
- **Square vs. Aspect-ratio grid toggle** — `PhotoRowModel` already holds `width`/`height` per asset, so justified-row layout is a second layout mode inside `PhotoRowModel`.
- **Further write actions (Hide, Delete/Trash, Album edits)** — adds mutating commands to the `chitra-sync` JSONL contract behind capability flags.
- **Search & filtering** (date range, camera, filename, location) — SQLite FTS5 index alongside `ASSETS`.
- **Optional Rust `chitra-sync` rewrite** — drop-in replacement implementing [Sidecar & Sync Engine](arch/sync.md)'s JSONL contract & [Catalog, Cache & Settings](arch/catalog-and-cache.md)'s SQLite schema.
