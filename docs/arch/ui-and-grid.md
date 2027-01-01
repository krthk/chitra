# UI, Grid, Viewer & Places

Part of [Architecture](../architecture.md).

## C++ & QML Component Interfaces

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
- **`GridAsset` in RAM (F0.8, #523, #537):** the grid's in-memory index is a `CatalogSnapshot`: `GridAsset`s in grid order (`local_day DESC, capture DESC, asset_id DESC`) and their text, a `GridText`. It is immutable once loaded. A `GridAsset` is 32 trivially copyable bytes: capture and added time, day, width, height, flags, a video's runtime, the capture's UTC offset in quarter hours, and where its text is. A side over 65,535 pixels is scaled down with the other one. The text (asset id, filename, thumbnail checksum) sits in UTF-8 arenas of about 4 MB, each its own mapping, so closing a view gives the memory back; the source id is a one-byte index into the few sources. Snapshots share arenas: a merge copies the 32-byte records and adds the new photos' text behind the last arena (copying at most that one), and a verify pass writes new ones, so no arena keeps text that nothing uses. Startup adds one arena per chunk. `GridPhoto` is a `GridAsset` with its text at hand, valid while the snapshot is; `LightAsset` is the detail type the actions (open, export, drag) build on demand from it. The edited and original checksums stay out of grid RAM: video open, clipboard copy, export, Open with, drag-out, viewer probes/read-ahead and the Info panel read them via `CatalogDb::getAsset` or `InfoReader` on worker threads. The hero picker's two facts about the filename are flags, computed in the query. There is no per-photo key hash: lookups by key go through `(local_day, capture)` binary search. A snapshot whose last reference the GUI thread drops is freed on a worker (`makeSnapshot`).
- **Snapshot loading off the GUI thread (F0.8):** `CatalogLoader` owns its own read-only `CatalogDb` connection on a one-thread pool. A full load runs in one read transaction: it first posts the day skeleton (`GROUP BY local_day` on the covering grid index, ~10 ms at 300k), the counts and the newest 2,000 photos, then streams the rest in 25,000-row chunks that only fill already-placed slots. Rows, counts, the scrubber and keyboard navigation are therefore final from the first frame; at startup `Backend` waits only for that first part before `engine.load` (at 300k the first part arrives 16–20 ms after the request, the remaining rows by 410–430 ms; first grid frame 148 ms in the bench), so the window shows real thumbnails without a blank or jumping grid. After `catalog_batch`, the loader reads only `rowid > snapshot.maxRowid` (sidecar upserts add rows; in-place updates keep their rowid) and merges; if the visible count from the database disagrees with the merge (a tombstone), or when a sync goes idle (also at a second `idle`, if a batch came since the first), it does a verify pass that reads everything and compares day by day, unless the catalog's [revision](catalog-and-cache.md#catalog-revision-migration-026) says that nothing was written since it last did. Either way the GUI receives a new snapshot plus the list of changed day runs, never 300k rows to diff. Superseded loads are dropped by generation number. Each read also brings the sidebar sources with their counts. The album list (live counts and newest activity per album) comes from a second one-thread pool with its own connection (`CatalogLoader::startAlbumsRead`): once after the startup wait, on `albums_updated`, and when a sync goes idle (from memory while the revision stands still), not on every `catalog_batch`; re-sorting or collapsing a folder uses the list in memory. The GUI thread never queries albums or sources.
- **Album queries walk memberships:** every album query (list, grid, day counts, count) joins `album_assets` first and looks each photo up by primary key, pinned with `CROSS JOIN`. Without `ANALYZE` statistics SQLite otherwise walked the whole library index once per album: at 300k photos with 27 albums that was 4–5 s per album list (then on the GUI thread on every sort change, album switch and sync batch) and a 9 s cold start. `albumQueriesScaleWithAlbumSizeNotLibrarySize` keeps it that way. The search's album filter, and its town filter when no dates or camera narrow the search already, start from the few rows the same way (`Catalog::resolve`), and `Catalog::names` finds the cameras in one pass over `asset_details`, looking up a photo only for a camera it hasn't found yet; `searchReadsWhatItFindsNotTheLibrary` bounds their work (#819).
- **Writes never stall image loads:** the image loader looks photos and cached files up on a read-only catalog connection of its own, with prepared statements it keeps, so it never waits for the connection the GUI thread, the pools and local writes share behind one mutex (`imageLookupsRunBesideCatalogWrites`). chitra-sync holds the write lock in its transactions, and writes on the shared connection that can be skipped or retried don't wait for it: the background cache-eviction pass waits at most 100 ms and runs again after the next download (`imageLoadsNeverWaitForSyncWriteLock`). A cached file that is used (shown in the viewer, copied, played) is only noted by the thread that uses it; `m_ioPool` writes its last use on a connection of its own, and eviction spares it until then (`cachedFilesInUseAreRecordedOffTheGuiThread`).
- **Flattened `PhotoRowModel`:** rows are a header per day plus `ceil(dayCount / columns)` tile rows, derived from per-day first-row offsets (`O(days)` to recompute; row lookup is a binary search), never materialized per row. A column change is `O(days)` with inserts or removes at the tail and `dataChanged` for the rest, never a model reset. The timeline's year buckets are built only when the photos or the language change, since nothing in them depends on the columns. A catalog update turns each changed day run into `beginInsertRows`/`beginRemoveRows` at that day's rows plus `dataChanged`; during the signals the model answers `rowCount()`/`data()` from a consistent mix of the old and new snapshots, so `QAbstractItemModelTester` holds. The QML grid captures the photo at the top of the viewport (and the focused tile, if visible) before a column change and restores it afterwards; inserts above the viewport keep visible rows in place. A tile reads its photo from a small `GridTile` value and passes each field on through a typed property, so a refresh that brings the same values re-evaluates nothing it draws. A day header builds no tiles, and an arriving thumbnail wakes only the tile that shows its photo (`ThumbWatchers`).
- **`AlbumsModel`:** the sidebar's two album lists. A sort, a changed count or a toggled folder becomes moves, inserts, removes and updates of the rows concerned, so album rows keep their items and covers. Only a reorder of hundreds of albums resets the list.
- **App state never waits for the disk:** `SettingsStore` reads `settings.ini` once and answers from memory; what the UI changes is on screen at once and saved on `m_ioPool` 250 ms after the last change, in order and in one write, or by `~Backend` on quit. The passes that already run off the GUI thread (the cache limit, the image index) keep their own keys in the same file.
- **QML `ListView`:** Uses `reuseItems: true`, fixed row heights, `Image { cache: false; asynchronous: true }` requesting quantized physical decode buckets (`96..512` px) via the thumbnail URL's `px` query while a zoom gesture or its animation runs and exact on-screen physical pixel sizes (`32..512` px, Q39) once settled (committed together with column reassignments so tiles issue one load per resize/zoom step, and keeping the current texture visible until the exact replacement arrives so tiles never flash blank), and suppresses new decode requests while scroll velocity exceeds a fast-fling threshold. Every row builds its tiles from one shared slot model (`PhotoRowModel::tileSlots`), so a column change creates or destroys only the tiles that differ instead of rebuilding each row; while the change hands the live tiles other photos, each keeps its pixels until the replacement thumbnail arrives (`LoadingThumbnail.holdOnKeyChange`). Tile and compressed-view card sizes adapt dynamically to viewport width, monitor resolution, and DPR (`gridlayout.*`); Days and All Photos remember independent relative zoom factors in `settings.ini` (`ui/days_tile_zoom`, `ui/all_tile_zoom`).
- **Column changes don't flash (#965):** while the pane's width changes, `gridArea.widthHold` keeps the column count and the tiles stretch, asking for no new decode sizes and keeping the photo in view in place, or a date jumped to at the top. 160 ms after the last change (or at twice or two thirds of the usual size, on the way) the grid takes the fitting count once. The hold is for one mode and zoom, with or without the timeline, so opening another view lays out at once. That one change, like a zoom step or reset, runs under the *cover*: a `ShaderEffectSource` picture of the old layout, taken with the next frame, scaled with the tiles, held until the visible thumbnails are decoded (at most a second after the last step; one that isn't downloaded doesn't count) and then faded over 180 ms. A recycled heading row has no pixels for `holdOnKeyChange` to keep, so without the cover a column change showed placeholders. The cover takes the clicks, as the photos under it aren't the ones it shows. It fades as one layer, or the photos would dim halfway, and a `Loader` destroys it afterwards, because a source that isn't live keeps its texture. There is none with the software renderer or with the desktop's animations off (nothing scales then either). A jump or a key that moves the view makes the coming column change first (`settleColumns`), so its row is one of the new layout. A scroll, jump or view change ends the cover, and a change still waiting for the picture is then made without it, as it is when no frame comes for 500 ms. A pinch commits its columns without it.
- **Zooming between photos and cards (#357):** a zoom that crosses between the grid, Months and Years keeps the date at the height it was pointed at, as far as the list goes; a keyboard zoom out keeps the focused photo's, and one in from the cards opens the month at the top. `gridArea.zoomedOutFrom` remembers the photo and its place from a zoom out until the photos are back or are another view's. Zooming back into its month, also by way of Years, returns there. So does one with neither the pointer nor the cards moved, whatever card the pointer is over, because the month's own can be in another column. Clicking a card, the view buttons and the timeline open a date at the top as before.
- **Library previews (#105):** `PreviewPreparation` uses one worker and its own catalog connections, scanning asset rowids in bounded batches. It reuses cached thumbnails or interrupted working copies, then requests at most 16 missing `preview_source` images through the existing sidecar thumbnail queue at background priority. A library item whose record lists no thumbnail or medium image is not asked for until a sync brings one (#638). Qt saves aspect-fit 192px JPEGs (quality 60, EXIF orientation and sRGB), and removes only successfully converted working copies. Preview bytes are reserved within the unified cache limit, and preparation leaves one thumbnail worker available for foreground work. Pause, hiding, a full retained-preview budget and auth loss suspend further batches; failures retry only on later refreshes. Once a whole pass had nothing to ask for, the next ones end at once until the [revision](catalog-and-cache.md#catalog-revision-migration-026) moves; a removed preview moves it too. The grid reads the local-only `image://chitra/preview/<key>` underlay while normal thumbnails load, sharing the byte-bounded thumbnail memory cache. Thumbnail-cap eviction preserves recognizable pixels before taking its deletion transaction. No new dependency, startup module, per-asset RAM field or timer.
- **No clip on tiles (#962):** a `clip` on each tile gives the scene graph one batch or more per tile, on every frame of a scroll. What a tile shows fits inside it instead, at every tile size (`tilesDrawInsideThemselves`).
- **`ThumbImageProvider`:** Backed by a bounded `QThreadPool` (e.g. `max(2, cores/2)` threads), strictly honors `QQuickImageResponse::cancel()` when recycled tiles scroll offscreen, converts Display P3 → sRGB via `QColorSpace`, and stores decoded tiles in a byte-bounded `QCache<QString, QImage>`. Since F0.8c the grid reports its live tile count and tile size (`Backend::setThumbnailViewport`) and the thumbnail cache holds about three viewports of decoded tiles (8–128 MiB); viewer images use a separate 96 MiB cache (48 MiB per image, keeping full-size 4K 16:9 and 4:3 photos — Q53) emptied when the viewer closes, and a hidden window drops both. **Neighbour read-ahead (F1.2):** 100 ms after the viewer's photo last changed (longer than a held arrow key repeats), `Backend` hands the provider the display URLs of the two neighbours in the order the viewer steps through (grid sort, album or filter; videos skipped), the one the user last stepped towards first, from the rows already in memory. A Places list isn't read ahead: it keeps copies of its photos, and their URLs, from when it opened. The provider reads them one at a time, each as its own task at the lowest pool priority, so the photo on screen always finds a free thread. One on disk is decoded into that same 96 MiB cache under the key the viewer's own request will use, so a step lands on a decoded image; it is kept only if the viewer is still on the same photo at the same size and it fits beside the photo on screen (counted as the biggest image the cache takes while it still loads) and, for the second neighbour, the first, so it never evicts them (with very large images, only the one ahead is kept). One not on disk is only `fetch_assets` `display` at `normal` priority, dropped if the pair has changed by the time it is sent: the read-ahead never cancels anything, and the sidecar keeps at most two of these waiting or running. `Backend::dropViewerReadAhead()` drops the pair on every step, reload, close and hide, and only a step of the user's reads ahead again; a generation number, checked under the lock that also guards the cache insert, makes a read already under way keep nothing. Zoomed stills add `image://chitra/region/<key>?s=display|original&x&y&w&h` (normalized, oriented): the provider decodes only that rectangle at screen resolution (HEIC tiles via libheif, JPEG clip, other formats refused above 24 MP) and does not keep those frames in the cache; QML frees the replaced detail buffer, so one screen-sized frame stays decoded. libheif is not linked: `regiondecoder.cpp` opens `libheif.so.1` on the first HEIC zoom (warmed on the I/O pool when the original is requested), so startup never maps it or its codecs. The zoomed HEIC stays parsed with its decoded tiles at a power-of-two level (≤ 64 MiB) so pans decode only new tiles; both are dropped when the photo changes or the viewer closes. An unedited iCloud photo whose zoom exceeds the display derivative queues one `fetch_assets` original through `Backend::requestViewerOriginal()` (the region provider never downloads); edited photos never do. `main()` fixes glibc's mmap threshold at 64 KiB (`memory::tuneAllocator`) so freed images return to the OS instead of fragmenting thread arenas. **Shutdown:** the engine owns the provider, but each unfinished image response holds it too, and Qt's image reader can leave the last ones it asked for behind. So `Backend::detachImageProvider()` and `detachMapTileProvider()`, called before the engine goes, stop the threads; the destructor may never run.
- **Animated GIFs (#930):** opening a GIF asks for its original, as iCloud's still is a JPEG. Once it is cached, `GifView.qml` loads a `GifPlayer` over the still: Qt's `AnimatedImage` would read and decode on the GUI thread, this does so on a pool thread, one frame ahead. A frame is asked for only after the one before it was drawn, so a window that draws nothing stops it, and a hidden one drops it. A GIF with one frame, a broken one or one over 2560 × 1440 pixels keeps its still, and so does a slideshow.
- **Places tile transitions:** `MapController` retains at most one outgoing tile level in the stable `MapTileModel`, under the current level. The QML view retires it only when all visible replacement images are ready; rapid input reuses that fallback rather than accumulating levels. Retained imagery stays aligned as the camera moves. The minimum camera zoom fits the larger viewport dimension, so the view spans at most one world horizontally and always fits within its vertical extent. Camera latitude is clamped using the viewport height after pan, zoom, fit and resize; longitude still wraps. Closing Places releases both levels.
- **How Places opens (#866):** the box around all located photos comes from `idx_assets_geo` alone, well before the photos are read, and the map is fitted to it. Nothing is drawn until then, so no tile of another view is. Moving the map while the photos are read is kept.
- **Places pins (#854):** photos are grouped in a world-anchored grid that depends on the zoom only. It is built for the view and some way around it, so most pans reuse it; a zoom, or a pan past its edge, goes through the photos once to rebuild it. Positions are kept as 32-bit fractions of the world, which makes that pass, and the count of photos in view on every step, cheap enough for a whole library. A pin is a row of the stable `MapPinModel`, known by its cover photo: while that photo leads a pin on screen, the pin keeps its item and its loaded thumbnail and only moves. Thumbnails are asked for when the set of covers changes, once iCloud connects and when a sync ends, always as the whole list, because a new lookup replaces one still running. A pin's picture has an address that changes with every load of the photos, so an edited photo's new thumbnail replaces the old one in place.
- **The picked place (#899):** a place picked in the map's search field is marked with its name, and a town with a dot too, for as long as the field has that name: `MapView.pickedPlace`, placed by `MapController::toViewport()`. The map has no room for the names of about 28,000 small towns at any zoom, nor for most states and some countries at the zoom a search shows them at. A label the map does draw at that spot is hidden meanwhile, so the name is there once.
- **Info panel reads on demand (F1.4, #934):** `InfoPanel` (QML `backend.info`) describes the viewer photo, or with the drawer open the focused photo or a multi-selection. What `LightAsset` already holds (dates, size, flags) is shown at once; `InfoReader` reads the rest on a one-thread pool, from three places:
  - *The catalog*, on a read-only connection of its own, so that no read of it holds the mutex the GUI thread takes: location and direction, who added it to a Shared Library (`CatalogDb::loadContributors`, [028](catalog-and-cache.md#who-added-a-shared-library-photo-migration-028)), albums with their count and cover (only a cover that is on this computer), the town, and how many visible photos of the shown library are of that town and local day. The place name in the header comes from the shared `Basemap`'s reverse geocoder (its label index costs ~4.8 MB RSS once, then ~8 µs a lookup). `Basemap::townsAround` names the towns around it too, the largest first; the drawer's map (`InfoPanel::kMapZoom`) shows up to five of them that fit without covering the pin or each other, drawn as in Places (`MapLabel.qml`).
  - *The image index*: people from `face_names` only, by person id and with the box of their face, and the text read. `IndexReader` is opened for each photo (~0.1 ms) and closed again, because an open read transaction would keep a running build from emptying its WAL. Without a usable index both sections are left out, without an error.
  - *EXIF* of the cached **thumbnail** JPEG, where Apple keeps Make/Model/Lens/exposure tags (`ExifReader`: a bounds-checked JPEG APP1 reader, ~20 µs a file, no dependency), with the display JPEG as fallback.

  Nothing is downloaded and nothing is stored. A 64-entry LRU plus read-ahead of the subject's neighbours means a viewer step finds its details already read, in the same call, so the header never shows a frame of stale or missing text. With the drawer closed the viewer reads only what its header needs; nothing runs in the grid, or in Places. What was read is forgotten when an index build ends, or people, albums, towns or the catalog change, with one read of the shown photo for a burst of those.

  The *other years* of a town go through all its photos (~35 ms for 100,000), so they are read last and at the lowest priority, stop when the subject changes, and are kept by town, library and catalog revision. A *selection* is summed up with set-based reads that stop when it changes. People, albums and cameras are counted for up to 10,000 photos (~75 ms); beyond that only dates and places are shown, as the whole of a 300,000-photo library would take about two seconds.
- **Outline of a face (#934):** pointing at a person in the drawer, or focusing them with the keyboard, outlines their face in the viewer (`InfoPanel.litPerson` to `ViewerPage`). The box is kept in shares of the picture it was found in, upright as Qt shows it, and drawn inside the zoomed item, so it follows zoom and pan. There is none when the index looked at an earlier version of the photo (its `image_key` isn't the current one), when the shapes of the two pictures differ, or while a video or Live Photo plays.


## Library switcher (Both, Personal, Shared)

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

## Bursts (#29)

The sidecar folds the frames of a burst under its top photo: `assets.is_hidden` is 2 for those, 1 for a photo hidden
in iCloud and 0 for one with a tile of its own. What asks for `is_hidden = 0` (All Photos, search, Places, every count)
leaves folded frames out through the indexes it had. The exceptions:

- **Views of every frame** (`CatalogFilter::showsFolded()`): albums, Recently Deleted and the review of held deletions.
- **A photo asked for by its id** (`mayLeaveApp`, `chitra info` and `export`, an album's cover): only 1 is refused.

A **stack** is a top photo and the frames folded under it. Picked and favorite frames have their own tile, so they are in
neither its count, its strip nor its deletion. `CatalogCounts.burstCounts` has the size of each by the top photo's key.
`PhotoRowModel::setBurstCounts` puts it on that photo's tile (`GridTile.burstCount`) where frames are folded, so no
photo carries it in RAM. The sidecar says which photo that is (`assets.burst_top`).
`CatalogDb::loadBurstFrames` reads the photos of one stack, oldest first. The zone is part of what a burst is: both
libraries can have one of the same id.

**Bursts** (`CatalogFilter::isBursts()`, also a search for bursts of some days) has one tile for each burst (#984): the top
photo, whose stack there is the *whole* burst, with the picked and favorite frames (`BurstCounts::whole`, where the other views
go by `::folded`). `Backend::stackCounts()` picks the one the view goes by. Its counts take the visible frames that aren't
the top photo away in a read of their own (`otherFramesSql`), by `idx_assets_burst`, as the partial indexes of visible photos don't tell
them apart. A burst that no sync has read yet (`burst_id` is empty) shows as it came. A search that finds photos by more than
days and type shows those photos, by the rule of the other views.

`BurstController` (`backend.burst`) reads frames when something asks, on the viewport pool, and drops answers that come
late. A photo that is no stack never reaches it, and loads none of its QML. After a catalog change it looks up the frames
of what is open, as one can take another's place without a change in any count or in the grid, and starts a read under
way again.

- **In the grid** one tile at a time shows another frame than its top photo: `peek()` for the pointer, `stepPeek()` for
  `,` and `.`. `BurstPeek.qml`, one for the whole grid, is moved into that tile's picture, so the tile's badges, heart and
  rings stay above it. Only a pointer that moved flips, not photos moving under it. A frame without a thumbnail keeps the
  last picture on screen and is downloaded after a rest of 150 ms, at most four at a time; leaving the tile cancels them.
  `openViewer()` opens the frame on show. Every other action ends the peek first and takes the top photo.
- **In the viewer** `m_viewer` and `m_viewerIndex` stay the grid's photo. What is on screen is `viewerKey()` and
  `currentViewerLightAsset()`, which are the frame if another one than the top photo is on show: compare with those
  when a download, a write or an action is about the viewer's photo. `BurstStrip.qml` takes its height as soon as
  `count` is known, before the frames are read, so the photo never moves. The strip keeps its frames while the viewer is on
  the stack, without those deleted: a frame that is made a favorite gets a tile, and stays. Stepping reads ahead one
  frame that way instead of the grid's neighbours. A slideshow has the top photos alone.
- **Delete** asks through `listBurstsToDelete()` where stacks are among the photos: `deletionListed` has every id, read
  before the question is asked, so a sync meanwhile adds none to what was agreed to. In Bursts that is the whole burst; keeping
  the top photo takes the folded frames alone in every view, and the sheet says which others stay. `keepOnlyTopPhoto()` reads the
  stack once more: if the top photo went meanwhile, one of the frames to delete has taken its place. A folded frame on show in the
  viewer is a single photo.

## Grid Scroll, Viewer Open & Drag/Export Flow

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

    Note over User,QML: User hits Ctrl+Shift+S (export unmodified original)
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
A converted export reads the original, iCloud's full-size edited JPEG for an edited photo (`edited`
tier), or its display file for one this computer has no reader for (RAW or HEIC without their plugin).
It reads photos of up to 512 MB in memory, twice what Qt allows by default and the app's other readers
keep, and those over that default one at a time: a 100 MP photo takes about 1 GB while it is converted.
A combined PDF is written once, when every page has arrived or failed; while it waits, it keeps
its own copies of the pages under `<cache>/export/` (reflinks where the disk can), because making
room for the downloads may evict the cached ones. The folder is emptied at startup.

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
as the cached original, else the playback copy. A HEIC that iCloud serves in place of the
display JPEG keeps its real extension rather than being converted. There is no setting for it
(Q80), and copying several photos picks its files the same way (`dragout::resolveSource`).
Linux has no file promises (XDS is X11-only and ignored by browsers), so the system drag starts only once every file is on disk; until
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

## UI Layout, Shortcuts & Visual Rules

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
  - `Ctrl+C`: copy current photo (edited JPEG) to clipboard, and its file as `x-special/gnome-copied-files` alone: file managers paste that, while with `text/uri-list` chats and documents would take the file, with its location, over the picture. The file is the one a drag gives if it is here, else the one shown. A video is copied as a file URL. Files are staged under `<cache>/clipboard/` (latest copy only)
  - `Ctrl+S`: open the Export dialog (`ExportSheet.qml`, state in `ExportController`) for the current or selected photos
  - `Ctrl+Shift+S`: export unmodified original(s) via `xdg-desktop-portal`, without the dialog
  - `Ctrl+O`: open the current photo or video with an app picked in the desktop's chooser
  - `F`: toggle the current photo/video’s iCloud favorite (write switch and capability required)
  - `R`: manual refresh (`changes/zone` sync)
  - `S`: toggle sidebar
  - `Shift+S`: fullscreen slideshow (`SlideshowView.qml`, loaded only while it runs). It steps the viewer, so it follows the viewer's order and photos and leaves the grid on the last one shown; the next photo loads behind the one on screen and replaces it only once decoded. Display images are the photo or nothing (the provider fails rather than draw a placeholder for them), so a photo with no still is skipped; when every other photo fails, the one on screen stays and the search runs again each interval. A search runs 50 photos per interval; one with nothing on screen yet ends the slideshow with a notice instead. What happens on each event (interval, photo ready or failed, keys, catalog changes) is one function of a small state in `slideshow.mjs`, tested directly. While it runs, `IdleInhibitor` holds idle off through `xdg-desktop-portal`'s Inhibit interface, without waiting for or needing the portal
  - `?`: shortcut help overlay
  - `Q`: quit

