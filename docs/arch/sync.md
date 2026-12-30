# Sidecar & Sync Engine

Part of [Architecture](../architecture.md). For the full JSONL wire contract see [sync-protocol.md](../sync-protocol.md).

## Sidecar Control Plane Protocol (`chitra` ↔ `chitra-sync`)

Each client (`ICloudSource` in `src/syncbridge.cpp`) connects to the library's server at `chitra-sync.sock` beside the catalog, sends one JSON line that says who it is, and after the server's `welcome` sends one JSON command per line and reads one JSON event per line, with log lines and its exit status on the same connection. When nobody welcomes it, it runs `chitra-sync start --db <path> --cache-dir <path> --session-dir <path>`, which starts the server, and connects again. All logs pass through `redact_text()`.

In `sync/src/chitra_sync/`, `starter.py` is `start` and `sync`, `hub.py` the server's side of the socket with its clients and roles, and `onlyone.py` the locks; `server.py` runs the protocol, sign-in, the start and end of each sync, and the resolver that looks assets up for downloads; `reading.py` (`CloudKitReading`, a part of `SyncServer`) is what a sync reads from iCloud: the crawl, `changes/zone`, Recently Deleted, albums, Shared Albums, and the media, details, people and contributors passes; `writing.py` (`CloudKitWriting`, a part of `SyncServer`) orchestrates iCloud writes (favorites, deletions, album edits, and Shared Album posts); `downloader.py` owns the download queue, its workers and cancellation, under its own lock; and `records.py` turns CloudKit records into catalog rows and URLs without making a request.

The full contract, **Sync Protocol v32**, with every command, event, field and the compatibility rules, is in [sync-protocol.md](../sync-protocol.md). In short:

- Commands: `hello`, `auth_resume`, `auth_login`, `auth_2fa`, `sign_out`, `clear_library`, `sync_start`, `sync_stop`, `libraries_open`, `work_after_close`, `fetch_assets`, `cancel_fetches`, `set_favorite`, `delete_asset`, `deletions_apply`, `album_create`, `album_add`, `album_delete`, `album_waiting_cancel`, `album_remove`, `shared_album_add`, `shared_album_remove`, `shared_album_cancel`, `asset_link`, `shutdown`. Writes use a fresh CloudKit change tag, retry one record conflict, and persist only acknowledged changes.
- **Favorite (v5) & Delete (v7).** Both take 1 to 500 photos and answer for each one (v16); the sidecar writes them 100 at a time. Favorite overlays the pending hearts without mutating the shared snapshot or writing SQLite; a photo iCloud refuses, auth loss, sidecar exit or timeout rolls back what wasn't confirmed. Delete updates `CPLAsset.isDeleted = 1` (moving to iCloud Recently Deleted, never expunging), and triggers a verify reload after CloudKit confirms. The sidecar preserves confirmed writes against stale reads within an active sync; the next sync reads server state anew. Shared Libraries support both writes; Shared Albums remain read-only.
- **Changes outlive the window (#784).** Every change the user made, posts to a Shared Album aside, runs through `_start_write()`, which counts it until its thread has ended; `works_alone()` keeps the server while any is left, whatever `work_after_close` and the pause say, but once the session is refused only for held deletions being applied, which are local. Before that the hub counts the commands themselves (`CHANGE_COMMANDS`), as it does requests for a sync, so none is dropped while it waits its turn. A sign-out's new `SyncServer` starts at none. Posts take longer and follow the setting, as uploads do.
- **Pause Sync (v3).** The UI keeps the pause (`icloud/sync_paused` in `settings.ini`): while paused it sends no `sync_start` (sign-in, focus, `R`), and pausing sends `sync_stop`, which ends the running sync at its next checkpoint. `hello` carries the pause (v17), so a sidecar that starts while paused asks for no sync of its own either, as after an upload it can't read back. While paused with writes on and `canAlbums` off, focus and `R` send `libraries_open` (v9) instead, which only opens the libraries a failed discovery after sign-in left closed. On-demand downloads keep working, so the grid still fills in.
- **Mass-delete guard (v10).** Deletions iCloud reports are recorded in `pending_deletions` before the sync token passes them, and decided once per sync, after every zone is read: up to max(500, 5% of the library) are applied, more are held until the user chooses Apply. `settle_deletions()` in `db.py` decides. A deletion matches only the photo of its own zone: the Personal zone holds a private record, named like the photo, for many Shared Library photos, and its deletion leaves the shared photo as it is (#699). See [Held deletions](../sync-protocol.md#held-deletions-v10).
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
- **Remove the library (v11).** `sign_out` with `remove_library` also deletes the rows, cached files, the image index (`index.db` with its `-wal`/`-shm`), pasted images, catalog backups and `chitra-sync.log`, then compacts the database so no deleted row can be read from it. A `library-removal` file next to the catalog marks it as under way, so one cut short resumes at the next `hello`. See [Removing the library](../sync-protocol.md#removing-the-library-v11).
- **Capabilities (F0.6, v2).** After `hello` and after every `auth_state`, the sidecar sends `capabilities` (`canFavorite`, `canHide`, `canDelete`, `canUpload`, `canAlbums`, `canSharedAlbums`). Each is true only when the UI's `icloud.writes` switch (sent with `hello`) is on, the session is usable, and the sidecar implements that write; `canAlbums` also needs the opened Personal library to accept a new album, which the sidecar opens right after sign-in (paused or not), so it turns on then, with another `capabilities` event; so does `canSharedAlbums` (v26), if the account has Shared Albums. The UI enables write actions from these flags (`Backend.canFavorite` …) and treats everything as off until told otherwise and whenever the sidecar stops.

**`catalog_batch` coalescing (F0.8b, backward compatible).** The sidecar sends `catalog_batch` only after the changes it reports are committed. The first change after a quiet period is sent at once, so the first crawl page still appears immediately; after that, changes are summed and sent at most once per second (`CATALOG_BATCH_MIN_INTERVAL_SEC`). Anything pending is always sent before `sync_progress` with `phase: "idle"` (the media types backfill sends more after the first of the two), including when a sync stops on an error, so a reload on the idle transition sees every change. The counts in an event are totals since the previous event. `deleted` counts rows that went from shown to deleted exactly once each; `inserted` and `updated` stay approximate, as before (a crawl and a delta count changed rows as `inserted`, anything else as `updated`). The UI only uses the event as a reload signal, and a consumer that sums the counts gets the same totals as before. At 300k assets the initial crawl sends 7–8 events instead of 1,501.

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
- *`changes/zone`* is applied while it streams: 500 changed assets are converted and upserted at a time, and deletions are recorded, then applied when the sync has read every zone, in transactions of 500 rows. Memory and lock hold stay flat for any delta size. The delta brings whole records, so a photo is stored from them, and `records/lookup` is asked only for what they lack (#825): the master of an edited photo, which changed without it, or a record whose last version came as an error, without a field every photo has (`_ROW_FIELDS`), with a file but not its fingerprint (`_ROW_FILES`), or marked as edited but without the edited files. After each applied step, the token of the last `changes/zone` page read in full is saved, so a delta that fails part way keeps its progress and the next sync continues there. Changes whose lookup fails stay pending: the token never moves past a page that was not fully applied, and the UI gets an `error` event. A delta that iCloud rejects before its first record (a stale token) still falls back to the newest-first crawl, as in v0.1; an unreachable, overloaded or throttling iCloud does not. Tombstones only mark rows `is_deleted = 1`; the sidecar never removes rows. They carry no record type, so a photo removed from an album is recognised by its relation name (`<item>-IN-<album>`) and a deleted album by its stored id; both refresh the albums and leave the photo alone. A deleted `CPLMaster` record marks its assets deleted, with one table scan per 500 masters (there is no `assets.master_id` index). The Personal Library's zone holds a stand-in for each Shared Library photo (a `CPLAsset` with `isSparsePrivateRecord`, and no master), which Apple's devices keep changing: the delta is read as raw `changes/zone` records so that a live stand-in is passed over without a lookup (#793). It still marks the zone changed, for Recently Deleted and the faces, and its tombstone is applied like any other.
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

  `./bin/qa live-probe --recently-deleted` asks a live account the read-only ones ([qa.md](../qa.md)).
- *Edited photos (#678):* iCloud keeps a photo's files as taken on its `CPLMaster`, which is all that pyicloud's `versions` has, and those as edited (`resJPEGThumb`, `resJPEGMed`, `resJPEGFull`; of a video, its poster) on its `CPLAsset`, where an unedited photo has none. `assets.edited_checksum` and `edited_thumb_checksum` (027) are the fingerprints of the latter, so an edit changes the cache keys and a revert returns them to the master's. `masters.*_checksum` stay those as taken: copies of a photo can share a master and differ in their edits. Before a download stores anything, it compares the photo's record with the keys in the catalog. If they differ, it asks iCloud again, as the record in memory may be the older one; if they still do, the photo was edited since the sync, so it corrects the catalog's keys and `has_adjustments`, tells the UI (`catalog_batch` with `edited`), and starts over with the new key (`KeysChangedError`). So no file is stored under a key that isn't its own, which another copy may share, and one as taken never stands in for one as edited. Zones synced before 027 have their edited photos looked up once, before the other passes, 50 to a request and one request at a time, for the fingerprints alone; until then those photos keep their keys, and show as taken unless a download corrects them first.
- *Who added a Shared Library photo (#43):* comes with the photo's record, at no extra request; the members' names take one `records/lookup` of the zone's share record, only when there is a reason ([catalog](catalog-and-cache.md#who-added-a-shared-library-photo-migration-028)).
- *Write lock:* every sidecar write is one `BEGIN IMMEDIATE` transaction. Bulk writers (deletions and delta upserts) pause about as long as they held the lock, up to 50 ms, before the next transaction. Back-to-back transactions would otherwise starve the UI's writers, whose SQLite busy handler sleeps up to 100 ms between retries. A PASSIVE WAL checkpoint runs at the end of each sync.
- *Download queue:* a heap ordered by priority. Viewer/export requests come first, then on-screen thumbnails in request order, then eager and background thumbnails newest capture first. The viewer's read-ahead (`display` at `normal` priority) waits with background thumbnails behind every `high` request and starts only while another viewer worker stays free, so the photo the user steps to never queues behind it. At most two are waiting or running (`READ_AHEAD_DOWNLOADS`); more are dropped, so stepping quickly past photos that aren't on disk can't pile up guesses the read-ahead never cancels. Images and videos for `chitra export` (`export` priority) come after the read-ahead under the same worker rule, but are never dropped; its thumbnails go right after those on screen. At most four of all these run at once (`EXPORT_DOWNLOADS`, the owner's limit), counting one the window asked for once only a command still wants it. Those already arriving when the window leaves them may go past four until their next request, which then waits; so may the lookup of a new master record that such a one asks for after its first. Thumbnail workers with no thumbnail to fetch take waiting `display` images too while the user waits for nothing, but no originals or videos, which would keep them busy for long, and leave one worker free beside preview sources. While the user waits for something, they add no thumbnail export to one that runs. Exports are looked up apart from the window's thumbnails: the worker that needs one asks for it and the next 24 that wait, one lookup at a time (in a Shared Album for it alone, whose page brings its neighbours). A photo the window opens meanwhile leaves that queue and is looked up at once. Every request for an export, from opening the libraries to the download, goes through `_ask_for_download`. When iCloud throttles one (429, or 503 with `Retry-After`, or a record in a lookup's answer, from the moment that answer arrives), none goes out for as long as it asks (30 s if it doesn't say, at most 5 minutes); then they go one at a time until the connected commands have left. A photo whose own request or record is throttled a second time fails. The window's own downloads go on. Exports don't hold up uploads. One already running is marked as waited for when the user steps onto it; a cancelled one the read-ahead asks for again is still abandoned, freeing its worker. Each `(asset, tier)` has at most one live entry. Re-requesting an item at a higher priority moves it up at once; before F0.8b it waited at its old priority. `cancel_fetches` drops queued items and their state immediately, and cancelled heap entries are compacted, so memory follows what the UI is currently asking for rather than everything it ever asked for. The upload queue starts its next file only when no viewer/export or on-screen request is queued or running; the download queue's condition variable wakes it, so it needs no timer. The resolver batch-resolves (`records/lookup`, 25 assets per RPC) only what workers are downloading plus the next 100 queued items. That always fits the 200-entry live-asset cache, so each asset is looked up once instead of being evicted and looked up again.


## First-sync discovery order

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

## Auth, Initial Sync & Incremental Refresh Flow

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

## Sync & Auth State Machine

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

