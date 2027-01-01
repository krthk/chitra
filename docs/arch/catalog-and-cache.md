# Catalog Schema, Migrations, Cache & Settings

Part of [Architecture](../architecture.md).

## Data Model & Two-Tier Cache Schema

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
    ASSETS ||--o{ ASSET_CONTRIBUTORS : "added by"
    LIBRARY_MEMBERS ||--o{ ASSET_CONTRIBUTORS : "added"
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
        int capture_epoch_ms "UTC capture timestamp; 0 = no date in iCloud, below 0 = before 1970"
        int tz_offset_sec "Capture timezone offset"
        int local_day "YYYYMMDD in capture-local time, 0 = no date"
        int added_epoch_ms "Compared with last_opened_epoch_ms to mark new photos"
        int is_favorite "0 or 1"
        int is_hidden "0, 1 = hidden in iCloud, 2 = folded under its burst's top photo (029)"
        int is_deleted "0 or 1 (in Recently Deleted, or gone from iCloud)"
        int in_recently_deleted "1 while iCloud still holds the deleted photo (016)"
        int expunge_epoch_ms "The record's dateExpunged as sent, 0 = not sent (016)"
        int is_live_photo "0 or 1"
        int has_adjustments "1 if edited derivative preferred"
        text edited_checksum "Key of the medium and the edited full size: the edited JPEG's, or the master's medium"
        text edited_thumb_checksum "Key of the edited thumbnail, empty = masters.thumb_checksum (027)"
        real latitude "NULL when unknown"
        real longitude "NULL when unknown"
        int duration_ms "Video runtime, 0 = unknown"
        int media_kinds "Bitmask of media types (008)"
        text burst_id "The same for every frame of a burst, or empty (029)"
        int burst_top "1 for the top photo of a burst (029)"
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

    ASSET_CONTRIBUTORS {
        int asset_row PK "assets.rowid: Who added a photo, below (028)"
        int member PK "library_members.member"
    }

    LIBRARY_MEMBERS {
        int member PK
        text user_id "iCloud's userRecordName, unique"
        text given_name "Both names empty while no share record has named them"
        text family_name
        int is_me "1 for the user of this library"
    }

    PENDING_DELETIONS {
        text source_id PK
        text asset_id PK "A live photo iCloud reports deleted (015)"
        int held "0 = a sync is still counting, 1 = waits for the user"
    }

    CACHE_ENTRIES {
        text cache_key PK "checksum or asset_id:tier"
        text tier "preview | preview_source | thumb | display | original | edited | video"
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
and [faces](#faces-confirmed-in-apple-photos-migration-020) passes come after them, and the one for
[who added a photo](#who-added-a-shared-library-photo-migration-028) and for
[bursts](#bursts-migration-029) last. All ask only for the
fields they read. A record with a value that pyicloud can't parse is passed
over (#974), so an unrelated field could otherwise cost a photo its values. Media types show in the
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
[People](image-index.md#people-in-the-app-466) shows them. A merge is stored as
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

### Who added a Shared Library photo (migration 028)

`asset_contributors` says who added each photo of an iCloud Shared Library (#43), and
`library_members` who they are. A photo's `CPLAsset` names its `contributors` by `userRecordName`
(nearly always one, sometimes two); the zone's share record, `cloudkit.zoneshare`, lists the members
with their names and says which one is the user. Of that record only this is kept: no email address,
phone number, token or key. Neither names nor ids are logged. "Added by" is what the field's name
and its matching the members suggest; `created.userRecordName` is no substitute, as it needn't name
a member. So a zone whose records lack the field stores nothing. A contributor no share record has
named has a row without a name, and `CatalogDb::loadContributors` leaves them out.

A row is two small integers: 3.1 MB for 300,000 photos, where the photo's id and the user's would
take some ten times that. It goes by the photo's rowid, like a town's; a rowid is given again only after a
row of `assets` is deleted, which happens to uploads' placeholders and when the library is removed,
after these rows.

**Reading.** The crawl, `changes/zone` and the lookups name no fields, so the records they bring
already hold `contributors`: new and changed photos cost no request. As with details, the UI isn't
told of a change to these rows alone. Shared Library zones synced before 028 get their rows from a
resumable `records/lookup` pass like that for details, after the faces, with 50 assets in a request
and one request at a time: 6,000 for 300,000 photos. It is tracked in
`sync_zones.contributors_backfilled` / `contributors_backfill_rowid`, and shown as the `details`
phase of `background_progress`.

The share record is looked up while `sync_zones.members_read` is 0, once a sync at most, after the
zones are read and before the passes. Migration 028 and a crawl leave it so, and it is set back to 0
when the photo delta reports the share record, or a photo names somebody new. A lookup that fails or
is refused is asked again by the next sync, and ends neither the sync nor the session: iCloud may
refuse that record alone. An answer that there is none counts as read.

**Deleting.** A photo's rows go when it is gone for good, at the same moment as its
[faces](#faces-confirmed-in-apple-photos-migration-020), so the mass-delete guard holds them too. A
member stays, with the last name known, when they leave the library or the share record no longer
names them. Removing or replacing the library deletes both tables' rows, the members last: one cut short
must not leave a photo with a number that the next member gets.

### Bursts (migration 029)

`assets.burst_id` is iCloud's `burstId`, the same for every frame of a burst (#29). `burstFlags`
(`asset_details.burst_flags`) says what each frame is:

| Bit | Meaning |
|---|---|
| 2 | not picked |
| 4 | iCloud's default pick |
| 8 | picked by the user |
| 16 | the top photo of the stack |

**Folding.** Only the top photo (`burst_top`) has a tile: `is_hidden` is 2 for the frames folded under it.
`_fold_bursts` in `db.py` is the only code that decides it, in the transaction of each write that can change it
(a stored photo, a deletion, a favorite), so no reader sees a burst half folded. The top is the frame with bit
16, or if that is deleted or hidden the one with 4, then 8, then the first taken. Picked and favorite frames
keep their tiles, as does one without the burst bit in `media_kinds`, which is the top only if no other can be, as
Bursts wouldn't show it, and a photo
hidden in iCloud stays 1 and counts for nothing. A burst is one zone's: another with the same id in the other
library is folded apart. A photo that leaves its burst has both bursts decided again. A tile that moves counts
as a change in `catalog_batch`. A frame stored again unchanged stays folded and writes nothing.

**Reading.** iCloud's photo list, which the crawl reads, has only the top photo and the picked frames. The
others come with `changes/zone` alone. Later bursts therefore arrive whole with the photo delta. For those from
before the first sync there is a pass, the last of all and shown as the `details` phase of
`background_progress`. It reads `changes/zone` from the start, one request at a time, for `CPLAsset` records
with only the fields it needs, and takes many minutes for a large library. A frame the catalog lacks is looked
up in full, and only then is the position after its page stored (`sync_zones.bursts_sync_token`); one whose
record can't be parsed is skipped. So an interrupted or throttled pass goes on from the page it was at. It gives
way like the passes above. A live photo of the zone gets only its `burst_id` and `burst_flags`.

If the position of the photos' delta expires, the crawl that replaces it doesn't see what became of the folded
frames either. So the pass also looks up the frames of iCloud that the catalog has as deleted, as waiting for the
user to confirm that, in the other library, or with another favorite or hidden state, and finds the deleted ones that
the catalog still shows. It stores those deletions only once every zone that owed its bursts is read to the end: the
mass-delete guard must see them all at once, and a frame that left one library may turn up in the other. Until then
the position stays before the first of them, so a pass cut short finds them again. The guard counts what the same sync
deleted before the pass as part of the wave.

- Before the pages, the photos of bursts synced before 029 are looked up for their `burst_id`, 50 to a request. Otherwise a
  frame would show as its burst's top photo until the reading got to the real one.
- A zone that never had a photo of a burst asks for nothing, as the list has the top photo of each. That needs the media types, so
  the pass waits until theirs is done.
- `bursts_backfilled` is 0 while there is something to read: migration 029 and every crawl leave it so, a new library's too.
  After a later crawl the pass goes on from its position, or from the start if iCloud refuses that.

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
├── display/                    # Tier 2a: Medium JPEGs, with edits, for fast viewer/clipboard
│   └── 8c/11/8c11...jpg        # Shares Tier 2 LRU budget (the cache limit minus thumbnails)
├── edited/                     # Tier 2a: Edited photos in full size, for converted exports (same LRU budget)
├── videos/                     # Tier 2b: Playable video & Live Photo clips (lazy QtMultimedia)
│   └── 5f/2a/5f2a...mp4        # Shares Tier 2 LRU budget; atomic write via temp + rename
├── export/                     # Pages of a combined PDF that waits for downloads; deleted once it is written
├── posting/                    # The file being posted to a Shared Album; deleted once it is
├── faces/                      # Reference face crops (019); outside the cache limit, never evicted
└── originals/                  # Tier 2c: Untouched HEIC/JPEG/MOV originals for Export Original
    └── 3e/7b/3e7b...heic       # Shares Tier 2 LRU budget; atomic write via temp + rename
```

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
