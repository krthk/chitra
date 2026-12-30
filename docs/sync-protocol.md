# Sync Protocol v32 (`chitra` ↔ `chitra-sync`)

The contract between the UI process (`chitra`, `src/syncbridge.cpp`) and the sidecar
(`chitra-sync`'s server, `sync/src/chitra_sync/hub.py` and `server.py`). The UI never talks to Apple;
everything it learns about iCloud arrives through this channel. Architecture context and
the sidecar's scale behaviour are in [arch/sync.md](arch/sync.md#sidecar-control-plane-protocol-chitra--chitra-sync).

## Transport

- The UI connects to the Unix socket `chitra-sync.sock` beside the catalog, the library's one
  server. When nobody there welcomes it, it runs `chitra-sync start --db <catalog.db> --cache-dir
  <cache root> --session-dir <dir>`, which starts that server, and connects again. See
  [One server, several clients](#one-server-several-clients).
- The commands (`export`, `index --fetch`, the MCP server's `get`, `sync`) connect as guests, whether or not the app is running:
  a guest may send `hello`, `auth_resume`, `fetch_assets`, `cancel_fetches`, `asset_link`,
  `sync_start` and `shutdown`, and gets an `error` whose `code` is `downloads_only` for anything else.
- Commands and events are one compact JSON object per line, UTF-8, `\n`-terminated.
- Log lines are free-form. Every line passes through `redact_text()`; the UI shows it only
  in the debug log.
- Commands carry an increasing integer `id`. Replies to a command (`hello`, `shutdown`, some
  `error`s) echo it; most events are unsolicited and have no `id`.

## One server, several clients

One server process per catalog serves the app and the commands (#617), at the socket
`chitra-sync.sock` beside the catalog (mode 0600). Both ends check that the other is the same
user's; a client sends nothing to another user's process. The server holds `chitra-sync.lock`
from before it opens the catalog until its process is gone.

**Starting one.** `chitra-sync start` (`starter.py`) holds `chitra-sync.start.lock` while it looks
for a server and starts one, so clients that start at once end up on the same one. It asks the
socket for `status` first: a server that answers and isn't stopping is the one, and `start` exits
with 0 at once. Else it waits for an earlier server on its way out to let go of the lock, without
polling, and ends quietly with 0 if its `stdin` is closed meanwhile; then it starts the server, in a session of its own, and exits
with 0 once that one takes clients. It exits with status 4 where the file system has no locks or
no sockets, with the server's own status if that couldn't start (3: the catalog's schema, with
the server's `error` event on `stdout`), and with 1 otherwise; its `stderr` says why. A client runs
it at most three times in a row.

**On the socket.** The client's first line says who it is, `{"role": "app" | "guest", "db": …,
"cache_dir": …, "session_dir": …}`, with the absolute paths of its catalog and its two folders,
which the server makes canonical. The server's first line is `welcome`. After that the client
sends commands, and the server sends lines of three kinds: an event (`{…`); a log line (`#…`); or
`=N`, which ends the connection with the status `N` (0, or 1 when the client was turned away). A
connection that ends without `=N` is a crash of the server. Log lines go to every client, and the
first client also gets the last 200 lines logged before it came. A connection that ends without a
welcome (the server is stopping, or is of another build) has the client run `start` again.

**Versions (v23).** When a client or a sync request comes, the server compares the build of
`chitra-sync`'s files on disk with the one it started with: the version and a checksum of the
names, sizes and times of its files (`onlyone.build_id()`, about 30 µs). If Chitra was updated
meanwhile, the client gets no welcome and the server ends, so the client's `start` starts one of
the new build. No client has to know the build, so the app never starts Python for that.

A client whose catalog or folders aren't the server's own is refused, because it would get another
catalog's photos, or look for downloads where this server puts none: it gets the `welcome`, an
`error` with the code `other_folders`, and `=1`.

**Two roles.**

| | `app` | `guest` (a command) |
|---|---|---|
| Connections | One at a time; a second gets an `error` with the code `app_connected` and `=1`. It says Chitra is already open with this library, and connects again only when asked to (`R`, Retry) | Any number |
| Commands | All | The seven above; its `sync_start` is [another one](#a-guests-sync-v20) |
| `hello` | Tells it of a sync under way (`sync_progress`, `background_progress`), without restarting it. Starts what waits for the app: held uploads, held deletions, an unfinished library removal, the sweep of partial files left by a process that was cut short | Only the reply, without `video_streaming` |
| `auth_resume` | Also records the library's owner, moves the upload queue and opens the libraries, whoever resumed the session | Opens nothing: the first download or link does |
| Receives | Every event but the answers to a guest's commands. Also `asset_ready` for what a guest had downloaded (v18): it is new in the cache, whose limit the app keeps | The answers to its own commands, `auth_state`, `sync_ended`, and `asset_ready`, `asset_failed` and `asset_progress` for what it asked for and hasn't cancelled |
| Leaving | Its video and downloads stop. A running sync, the released uploads and a `shared_album_add` (v26) go on if `hello` said so (`work_after_close`, v19), syncing isn't paused, the session is usable and no library is being removed; else they stop too, but for [a sync that a command asked for](#a-guests-sync-v20). An upload that is already being sent finishes if the server stays. Every other change the user made (favorites, deletions, albums, posts taken out of a Shared Album, held deletions applied) is finished with all its requests, and keeps the server until then, whatever `work_after_close` and the pause say, unless iCloud refuses the session (#784) | Its downloads and links stop. A sync it asked for goes on (v21) |

- Commands of all clients run one at a time, in the order they arrive. `id` and `request_id`
  belong to a connection: two clients may use the same ones.
- A command that fails unexpectedly, for example because a field has the wrong type, is answered
  with an `error` whose code is `command_failed` and that carries its `id`. The server goes on.
- A download that several clients want runs once, as urgently as the most urgent of them asked,
  and is answered to each. `cancel_fetches` takes back only the sender's request.
- An `auth_resume` doesn't touch a session that is open or being opened: it is answered with the
  current `auth_state`, or with the outcome. For a guest that holds for every state but
  `offline`, which is tried again. An `auth_login` replaces a resume under way, which then changes
  nothing and reports nothing.
- When the session ends by `sign_out` or `clear_library`, a guest's requests end with
  `asset_failed`, or an `asset_link` with an `error`. So do those it sends while signed out.

**Lifetime.** `shutdown`, or the client's closing its end of the socket for writing, ends one connection. The server ends when its last
client has gone and no work is left that may go on without one (see Leaving above), when no client comes within 10 s of its start, and on SIGTERM or SIGINT.
It looks again when such work ends, not on a timer. If iCloud refuses the session meanwhile, whatever request it was, a guest's included, the work ends.
A change the user made keeps the server from when its command arrives, also while an earlier command still runs, until it has ended:
its requests have timeouts and few tries, and the first without an answer is its last. After a `sign_out` or `clear_library`, or once iCloud has refused the session, it
sends nothing more, no lookup either, and the server doesn't wait for a request that is still out. Only held deletions being applied, which need no session,
are finished then too. Nobody gets the answer, and an app that comes back meanwhile is served as usual, but for a `write_busy` where the two would take turns.
A sign-in, held deletions and uploads still in their Undo window wait for the app. When it ends, it first
removes the socket, then stops its work and exits within 2.5 s, whatever still hangs. A client
that leaves waits for its `=N` and the end of the connection for up to 1.5 s, in which it first connects if it hadn't yet, so that what it sent (a `sign_out`) still arrives: the last one gets `=N` once the server has stopped its work, and the connection ends with the server's process, so a command doesn't end before its server (#771), unless work goes on: then it is let go at once, or after 2.5 s
if a command that takes long is still running. When a client comes after an update, the
server answers its guests' open requests with a failure and ends, and that client starts a server
of the new build. Work under way resumes there as after any restart, from the catalog.

**Asking from outside (v19).** Instead of a client's first line, `{"role": "status"}` and `{"role":
"stop"}` get one line of JSON and the end of the connection. They don't check the build and start nothing:
`{"sync": {"running", "phase", "done", "total"}, "background": {"phase", "done", "total"},
"uploading", "posting", "auth", "app", "stopping"}`, where `posting` (v26) says whether a `shared_album_add` runs and `app` says whether the app is connected. `stop` ends the server,
except while `app` is true. A server that was already ending may close the connection without an answer: a client
then treats it as stopping, and `chitra stop` waits for its process to end. `chitra status`, `chitra stop`, `chitra-sync start` and the app, before it migrates the
catalog, use them. A `sync` that is owed to a command counts as running, also while its session is still being resumed. `sync.reading` (v22) says that the photos' changes are being read or will be, by this sync or the one queued after it: a read that sees it asks for nothing, and one that sees a sync in its later passes asks.

**Asking for a sync and leaving (v22).** `{"role": "sync", "unless_within": N, "work_after_close": bool (v25), "db", "cache_dir",
"session_dir"}` is checked like a client's first line, so a server of another build ends, and gets one line,
`{"sync": "running"}` (one is reading the photos' changes or about to) or `{"sync": "started"}`, and the end of the connection. It is no client. The server does what it does for
[a guest's `sync_start`](#a-guests-sync-v20), and tells nobody how it ended. If no session is open, it resumes the saved one by itself, or joins the
resume under way, unless a sync was recent or `sign-in-needed` is there. `chitra-sync sync`, with the arguments of `start`,
`--unless-within` and `--work-after-close`, sends it, starts the server first as `start` does if there is none, and ends. A read of an old catalog starts that.
With `--record` (v27: the command's `diagnostics.record` is on) the line also has `"record": true`, which turns the server's
recording on as a `hello`'s does.

**Where the catalog can't be shared**, because its file system has no locks or no sockets,
`start` exits with status 4, and neither the app nor a command can sync or download there (the
app's state `library_not_lockable`). SQLite's WAL mode, which the catalog uses, needs local
locking anyway (v23; until v22 the app was served alone there).

## Versions and compatibility

| Version | Adds |
|---|---|
| 1 | Everything below except the `capabilities` event and `hello.icloud_writes` |
| 2 (F0.6) | `hello.icloud_writes`; the `capabilities` event |
| 3 | `sync_stop` (Pause Sync) |
| 4 | `preview_source` download tier for bounded library preview preparation |
| 5 | `set_favorite`; correlated `favorite_result` |
| 6 | `clear_library`; `library_cleared`; the `account_mismatch` and `clearing_library` states |
| 7 | `delete_asset`; correlated `delete_result`; `canDelete` capability |
| 8 | `upload`, `upload_release`, `upload_retry`, `upload_discard`; `upload_queued`, `upload_state`; `canUpload` capability |
| 9 | `libraries_open` |
| 10 | `deletions_apply`; `deletions_held` |
| 11 | `sign_out.remove_library`; `library_removal` |
| 12 | `export` priority for `fetch_assets` (an older sidecar treats it as `normal`) |
| 13 | `album_add`; correlated `album_added`; `libraries_failed` |
| 14 | `background_progress` |
| 15 | `asset_link`; correlated `asset_link` event; `hello.asset_links` |
| 16 | `set_favorite` and `delete_asset` take `asset_ids`, and their results list each photo |
| 17 | `hello.sync_paused` |
| 18 | `fetch_assets.make_way`; the app gets `asset_ready` for a guest's downloads |
| 19 | `hello.work_after_close`, `work_after_close`; the socket's `status` and `stop` |
| 20 | `sync_start` for a guest, with `unless_within`; `sync_ended` |
| 21 | `sync_outcome`; the `error` reasons `sync_failed`, `sign_in_failed` and `clear_library` |
| 22 | The socket's `sync`; a guest's sync goes on without it; the reason `stopped`. `sync_accepted` (v20) is gone |
| 23 | Clients connect to the socket themselves, and run `chitra-sync start` when nobody welcomes them; `serve` is gone. The first line has no `version`: the server compares its build with the files on disk |
| 24 | `album_delete`; correlated `album_deleted` |
| 25 | A guest's `sync_start` and the socket's `sync` take `work_after_close`: without the app, the passes after the sync go on |
| 26 | `shared_album_add`, `shared_album_cancel`; `shared_album_progress`, `shared_album_added`; `canSharedAlbums` capability |
| 27 | `hello.record`, and `record` on the socket's `sync` line |
| 28 | `album_added.waiting`; `album_waiting`; `album_waiting_cancel`. A Shared Library photo without its record in `PrimarySync` waits instead of being `not_addable` |
| 29 | `album_remove`, `shared_album_remove`; correlated `album_removed`, `shared_album_removed` |
| 30 | `upload.post_album_id`: files uploaded to the library, then posted to a Shared Album; `shared_album_progress` and `shared_album_added` with `from_upload`, `waiting` and `last`; `hello.upload_posts` |
| 31 | `sync_start.trigger` (`focus`): focus-triggered incremental sync skips re-listing Shared Albums and CloudKit zones (`zones/list`) while a recent clean listing is still fresh |
| 32 | `edited` tier for `fetch_assets` and `cancel_fetches`; `background_progress` has the phase `edits` |

Except for v16, which changed two commands in place (the UI and the sidecar ship together, and
an older sidecar refuses the new form as `invalid_request` without writing anything), v22, which dropped an event, and v23,
which changed the transport (a server from before it gets a first line without `version`, and ends as for another build), versions
only **add** commands, events and fields. Both ends ignore events, commands'
extra fields and event fields they don't know, so either side can be older:

- A v2 UI talking to a v1 sidecar gets no `capabilities` event and keeps every write
  disabled.
- A v1 UI never sends `icloud_writes`, so a v2 sidecar treats writes as switched off.
- An unknown command gets `{"event": "error", "id": N, "code": "unknown_cmd", ...}`
  and changes nothing.

A change that would break an older peer (renaming or removing anything, changing a
field's meaning) needs a new major design, not a version bump. Any change here must also
update both ends' contract tests: `SharedServerTests` in `sync/tests/test_shared_server.py`, `AfterCloseTests` in `sync/tests/test_after_close.py`, `GuestSyncTests` in `sync/tests/test_sync_for_guests.py`, `CliSyncTests` in `tests/test_cli_sync.py`, `AccountMismatchTests` and `RemoveLibraryTests` in `sync/tests/test_accounts.py`, `FavoriteWritesTests` and `BatchWritesTests` in `sync/tests/test_writes.py`, `UploadQueueTests` in `sync/tests/test_uploads.py`, `UploadPostTests` in `sync/tests/test_upload_posts.py`, `AssetLinkTests` in `sync/tests/test_asset_links.py`, `SharedAlbumAddTests` in `sync/tests/test_shared_album_add.py`, `DecisionTests` in `sync/tests/test_mass_delete.py`, `SyncProtocolV2Tests` and `SyncPauseTests` in
`sync/tests/test_server.py`, and `syncProtocolV2CapabilitiesComeFromTheSidecar`,
`pauseSyncStopsCatalogSyncAndSurvivesRestart`, `workAfterCloseIsToldAndARunningSyncShown`, `pausedFocusOpensTheLibrariesButNeverSyncs`, `heldDeletionsAreAskedAboutUntilDecided`, `uploadsShowAtOnceWaitForUndoAndRetryFailures`, `filesForASharedAlbumAskThenUploadAndPost` and `selectionFavoriteAndDeleteFollowEachPhotosAnswer` in
`tests/chitra_tests_sync.cpp`, and `favoritePhotoAndVideoWriteAndRollback` and `uploadDropPasteImportAndUndoInTheWindow`
in `tests/ui_tests_library.cpp`, `selectionActions` in `tests/ui_tests_grid.cpp` and `otherAccountKeepsOrClearsTheLibrary` in
`tests/ui_tests_sync.cpp`.

## Commands (`chitra` → `chitra-sync`)

### Medium-quality video playback

The sidecar advertises `video_streaming: true` in its `hello` reply. The UI
uses the existing complete-download path when this flag is absent.

- `open_video`: `asset_id` and integer `request_id`. Replaces the active stream;
  resolution runs off the command thread, with only the latest pending request
  retained. Regular videos prefer rendered medium, then rendered full; otherwise
  medium, then original. Small quality is not selected automatically.
- `close_video`: revokes the active endpoint and cancels pending resolution.
- `video_stream_ready`: `source_id`, `asset_id`, `request_id`, `url`. The URL is
  ephemeral token-protected HTTP on `127.0.0.1`; no Apple URL reaches the UI
  (the one exception is [`asset_link`](#links-to-originals-v15)).
- `video_stream_failed`: the same identity/request fields. The UI revokes the
  stream and requests the existing complete `video` download. A player error
  also takes this fallback. Replies from old requests are ignored.

The stream is served from the download itself. The sidecar downloads the video
into the cache and the loopback endpoint answers the player's byte-range requests
from that growing file, so the player can start before the download ends. Every
byte fetched is kept: seeking back, looping and replaying cost nothing. A seek to
a part that is not downloaded gets its first megabyte from a short fetch at the
seek point. When playback uses up such a megabyte within seconds, the main
download moves on from there; regions that read slowly (audio, metadata tracks,
the one-packet visits a player pays to them) are fed one fetch at a time and
never move it. A paused player holds nothing open upstream.

When the file is complete it is moved into the cache and the sidecar emits
`asset_ready` for tier `video`, without a `fetch_assets`. A stream closed before
that leaves nothing behind. If the video is already cached when `open_video`
arrives, the sidecar emits `asset_ready` at once and opens no stream. A link that
is refused before any byte was accepted is looked up again, once; after that,
bytes from separate links are never combined. A refused or expired link after
that, an answer that does not match the request, a changed file or repeated
network errors end the stream with `video_stream_failed`, and the app falls back to
the complete download.

The endpoint serves at most sixteen concurrent handlers across active and retiring
streams. Closing playback revokes the token, interrupts the downloads and shuts
down client sockets. A request still waiting for upstream headers remains
timeout-bounded. Live Photo clips, clipboard and original export retain their
file-based paths. There is no adaptive quality.

| Command | Fields | Effect |
|---|---|---|
| `hello` | `protocol` (int, the UI's version), `icloud_writes` (bool, v2), `sync_paused` (bool, v17: syncing is paused, until a `sync_start`; a guest's is ignored), `work_after_close` (bool, v19: a running sync, uploads and a `shared_album_add` go on once the app has left; a guest's is ignored), `record` (bool, v27: the client's `diagnostics.record` is on. The server then records what it does into the same files as the app, from then until it exits; nothing turns it off. A guest's counts too. See [Usage recording](arch/recording.md#usage-recording-q64)) | Handshake; always the first command, after the first line on the socket and its `welcome`. Replies with `hello`, then `capabilities` |
| `auth_resume` | `apple_id` (optional; else the one saved by the last sign-in) | Reuse the cached trusted session. Never prompts or sends a password. `offline` when iCloud can't be reached, `session_expired` when it refuses the session. While `offline`, window focus and `R` send it again; nothing retries on its own |
| `auth_login` | `apple_id`, `password` | SRP login. The password lives in memory only and is never logged |
| `auth_2fa` | `code` | Submit the 6-digit code and trust the session |
| `sign_out` | `remove_library` (bool, v11, optional) | Stop all work, drop the session cookies and saved Apple ID, then `sync_progress` `idle` and `auth_state` `needs_login`. The app's queued downloads are dropped without an `asset_failed` each. A request that is still running is not waited for; its result is discarded. Touches the catalog and cache only with `remove_library`, see [Removing the library](#removing-the-library-v11) |
| `clear_library` | — | v6. Answers `account_mismatch`: replace the old account's library with the new account's. See below. Ignored in any other state |
| `sync_start` | `mode`: `incremental` \| `full`, `trigger` (optional, v31): `focus` | Start a sync unless one is running; ignored while signed out. One that arrives while a stopped sync winds down runs right after it. When `trigger` is `focus` on an incremental sync, Shared Albums and CloudKit zone discovery (`zones/list`) reuse a recent clean listing (15 min cooldown) when no partial discovery, waiting album adds, or pending Shared Album posts need a refresh; manual refreshes (`R`, no `trigger`) and full syncs always refresh both, and queue a discovery-backed follow-up if a focus sync is already running. From a guest: [see below](#a-guests-sync-v20) |
| `sync_stop` | — | v3. Stop the running sync at its next checkpoint (an interrupted crawl resumes from there on the next `sync_start`), then `sync_progress` `idle`. Drops a `sync_start` queued behind an earlier stop. Downloads are unaffected. A no-op when nothing runs |
| `libraries_open` | — | v9. Open the libraries again if the Personal library isn't open, without a sync: no `sync_progress`, no saved position, and the pause stays. While paused, window focus and `R` send it instead of `sync_start`, only when signed in with writes on and `canAlbums` off. Ignored while signed out or the session isn't usable, once the Personal library is open, and while a discovery (sign-in's, a sync's, a download's or a write's) is under way: that one's result stands for it. A refused session ends as a sync's would; any other failure waits for the next `libraries_open`, sync or write |
| `work_after_close` | `on` (bool) | v19. The setting `hello` told of was changed |
| `fetch_assets` | `tier`: `thumb` \| `preview_source` \| `display` \| `original` \| `edited` (v32) \| `video`, `asset_ids`, `priority`: `high` \| `normal` \| `export`, `make_way` (bool, v18) | Queue downloads (see the download queue in [arch/sync.md](arch/sync.md#sidecar-control-plane-protocol-chitra--chitra-sync)). `high`: the user waits for it (the viewer, an export, thumbnails on screen). `normal`: background thumbnails and the viewer's read-ahead of its neighbours. A `normal` `display`/`original`/`edited`/`video` fetch starts only while another viewer worker stays free; a `normal` `display` fetch is dropped while two are already waiting or running. `export` (v12): the commands. Its `display`/`original`/`edited` fetches wait behind the read-ahead and, while the app is connected, also leave a viewer worker free, but are never dropped; its thumbnails wait behind those on screen only. At most four `export` fetches of any tier run at once, whoever asks; after iCloud throttled one they wait as long as it asks, then run one at a time. `make_way`: a `display` image the image index reads once. Unless any client ever asked for it without `make_way`, it is recorded with a last use long past, so a full cache drops it first |
| `cancel_fetches` | `tier`, `asset_ids` | Drop downloads the client no longer needs |
| `asset_link` | `asset_id`, `request_id` (int) | v15. Look up iCloud's own download link to the original; see [Links to originals](#links-to-originals-v15). Replies with the `asset_link` event |
| `set_favorite` | `source_id`: `icloud`, `asset_ids` (1 to 500), `favorite` (bool) | v5; several photos since v16. Favorite/unfavorite photos and videos; see write rules below. Replies `favorite_result` |
| `delete_asset` | `source_id`: `icloud`, `asset_ids` (1 to 500) | v7; several photos since v16. Soft-delete photos and videos to iCloud Recently Deleted (`CPLAsset.isDeleted = 1`, never expunged). Replies `delete_result` |
| `deletions_apply` | `revision` (int) | v10. Follow the deletions the mass-delete guard holds. If it holds another set than `revision` by now, nothing is applied and `deletions_held` asks again. Changes only the catalog, so it works signed out; see [Held deletions](#held-deletions-v10) |
| `album_create` | `title` (non-blank, no control characters, at most 4096 bytes) | v8. Create a user album at the top of the Personal library (needs `canAlbums`). Replies `album_created` |
| `album_add` | `album_id`, `asset_ids` (1 to 500 distinct ids) | v13. Add photos already in the Personal or the Shared Library to a live user album of the Personal library (needs `canAlbums`); see [Adding photos to an album](#adding-photos-to-an-album-v13). Replies `album_added` |
| `album_waiting_cancel` | — | v28. Forget every photo waiting to be added to an album; nothing is sent for them. Replies `album_waiting`. Not for guests |
| `album_delete` | `album_id` | v24. Delete a live user album of the Personal library, not the photos in it (needs `canAlbums`); see [Deleting an album](#deleting-an-album-v24). Replies `album_deleted` |
| `shared_album_add` | `album_id`, `asset_ids` (1 to 500 distinct ids) | v26. Post photos and videos of the Personal or the Shared Library to a Shared Album that takes the user's posts (needs `canSharedAlbums`); see [Posting to a Shared Album](#posting-to-a-shared-album-v26). Sends `shared_album_progress`, then replies `shared_album_added` |
| `album_remove` | `album_id`, `asset_ids` (1 to 500 distinct ids) | v29. Take photos out of a live user album; they stay in the library (needs `canAlbums`); see [Removing photos from an album](#removing-photos-from-an-album-v29). Replies `album_removed`. Not for guests |
| `shared_album_remove` | `album_id`, `asset_ids` (1 to 500 distinct ids) | v29. Delete posts of a Shared Album, for everyone in it (needs `canSharedAlbums`); see the same section. Replies `shared_album_removed`. Not for guests |
| `shared_album_cancel` | `id` (that of the `shared_album_add`) | v26. Stop that command before its next post. No reply of its own; ignored when no such command runs |
| `upload` | `files` (each: `path`, and optional ints `capture_ms`, `tz_offset_sec`, `width`, `height`), `hold` (bool), optional `album_id` or `post_album_id` (v30) | v8. Queue files for upload to the Personal library, and into a user album with `album_id` (needs `canAlbums`), or to be posted to a Shared Album with `post_album_id` (needs `canSharedAlbums`); see [Uploads](#uploads-v8). Replies `upload_queued` |
| `upload_release` | `upload_ids` | v8. The Undo window closed: held files may upload |
| `upload_retry` | `upload_ids` | v8. Queue failed uploads again |
| `upload_discard` | `upload_ids` | v8. Forget held, queued or failed uploads (Undo, Discard; never the one uploading). The files are untouched |
| `shutdown` | — | Reply `shutdown` and end this client's connection; the last one ends the server |

The `set_favorite` (v5) and `delete_asset` (v7) writes take `source_id: "icloud"` and
`asset_ids`, 1 to 500 of them, repeats counting once (plus a strict boolean `favorite` for
`set_favorite`). Each changes only its single
`CPLAsset` field (`isFavorite` or `isDeleted = 1`) using a fresh lookup and the change tags in each
asset’s actual PrimarySync or SharedSync library zone, up to 100 photos of a zone in one request
that is not atomic: one photo iCloud turns down doesn't stop the others. Shared Albums (`icloud_shared`), local
sources and malformed requests are refused as a whole; a photo that is gone or already deleted is
`unavailable`, and the others go ahead. Only one write request may be
in flight at a time; a concurrent write is rejected with `write_busy`. A record conflict is
refetched and retried once; transport errors are never retried. A write CloudKit turns down as
busy (`TRY_AGAIN_LATER`, `ZONE_BUSY` or `THROTTLED`, in a 409 or on the record) wrote nothing and
is sent again after 0.5, 1 and 2 s. So is an atomic batch whose records all failed with only
`ATOMIC_ERROR`, with no record at fault, as an album change can right after an upload. No 409 or 5xx counts as a refused session, although pyicloud words
every 409 and 500 as "Authentication required"; either one to a sync's changes request is reported as a
network error and keeps the sync token. A photo iCloud turned down is `refused`. One whose answer
is missing is `not_confirmed`, and ends the command with that request: iCloud may have stored it, so
it is never sent again, and the photos not sent yet, or due to be sent again, are `not_confirmed` too. The catalog is updated
only for the photos iCloud acknowledged. Confirmed writes override stale records already fetched by an
in-flight sync; the next sync reads authoritative server state again. `delete_asset` never sets
`isExpunged` and never removes local cached files (recovery stays in iCloud Recently Deleted until
permanent removal).

### Adding photos to an album (v13)

`album_add` writes, for each photo, the `CPLContainerRelation` record an upload into an album
writes, up to 100 in one `records/modify` request that is not atomic: one photo iCloud turns
down doesn't stop the others. Only live, unhidden photos of `PrimarySync` or a `SharedSync-*` zone whose deletion iCloud hasn't reported are sent; any other
id is `not_addable`. The record goes to `PrimarySync` for both, and names the photo's `CPLAsset` there. A
Shared Library photo may have no such record, recent ones above all: an Apple device makes it some hours after
the photo is taken. iCloud takes a relation to a photo without one all the same, and Apple's devices then delete
it (#684). So before each batch a `records/lookup` in `PrimarySync` asks for its photos, and nothing is sent for
one without a live `CPLAsset` there. A Personal Library photo without one is `not_addable` (it was deleted). A
Shared Library photo without one is in `waiting` (v28): it is kept in the catalog's `album_adds_waiting`, and a
later sync adds it (below). Both stay so even if the request for the others fails. If the lookup fails, none of
the batch is sent and none waits, and the command ends as after a failed request (below).
A record iCloud was too busy for is sent again as above, alone; one that
conflicts already is in the album, so it counts as added. A record iCloud refuses is
`refused`. One that the answer leaves out is `not_confirmed`, whatever the other records say, and
so are a request's photos when it fails without any answer per record. Either ends the command
after that batch: iCloud may have stored those photos, so they are never sent again, and the
batches not sent yet are `not_confirmed` too. The next album sync shows which are in. One `album_add` or `album_delete` runs at a time; another gets `write_busy`.

**Photos that wait (v28, #686).** At the end of each sync that read every photo library's changes, whose
discovery listed every library (a scope it couldn't list skips the pass), and whose listing of the user
albums, if it ran, succeeded, with `canAlbums` on, the photos in `album_adds_waiting` get one pass. Once
the app has left, the pass writes only while its work goes on as the uploads' does (`work_after_close`,
or a guest's sync that hands its passes on); else it sends nothing and the photos keep waiting. Before each batch,
those that are no longer live, unhidden photos whose deletion iCloud hasn't reported, and those whose album
no longer takes photos, wait no more and are not sent. The others go to their album as `album_add` sends
them, with the same lookup, batches and busy handling: a photo iCloud confirmed is in the catalog's album
(`albums_updated`) and waits no more; one still without its record goes on waiting; one refused, or that
iCloud may have taken without saying so, waits no more and is never sent again (the next album sync shows
whether it is in). An answer that leaves a photo out, or a request that fails, ends the pass. So do
`album_waiting_cancel`, `sync_stop` and the end of the session, before the next request, also between a
lookup and its write and before a busy photo goes again: a photo the pass never sent, or that iCloud
turned down as busy, keeps waiting (unless cancelled). A photo, or a whole request, that iCloud still turns
down as busy after the last try was never written: it keeps waiting, and the pass ends until the next sync. A refusal of the session ends the sync too. The pass
takes turns with `album_add` and `album_delete`: if one runs, the pass waits for the next sync. A
`sync_start` that comes during the pass runs once the sync is over, as during the backfills. Nothing else
starts it, and waiting photos keep no server running: they may wait for hours. Chitra never makes the
record itself. `album_waiting` tells the app when the waiting photos change, and at its `hello`;
`album_waiting_cancel` forgets them, also those of an `album_add` under way, which then lists them in
`failed` as `not_addable`. An `album_add` of a photo that waits for that album decides for it:
unless it is in `waiting` again, it waits no more. Deleting an album forgets the photos waiting for it
(`album_waiting` says so), and removing the library forgets them all. The app forgets what waits when its
link to the server drops, and learns it again at the next `hello`.

### Deleting an album (v24)

`album_delete` sets `isDeleted = 1`, and nothing else, on the album's `CPLAlbum` record, as pyicloud
does, with the change tag of a lookup made just before. No photo, cached file or album membership in
iCloud is touched. Folders, Shared Albums and albums already deleted are `album_unavailable`; the
record is checked too, so a folder is never deleted. An album that iCloud no longer has counts as deleted.

A conflict is looked up and sent once more, and a busy zone is tried again as above. If iCloud turns
the change down, the reply is `album_delete_failed`. If no clear answer comes (a timeout, a server
error), it is `not_confirmed` and nothing is sent again: iCloud may have deleted the album, and the
next album sync shows it. An answer that doesn't say `isDeleted = 1` is settled by looking the album up.

The catalog keeps the albums deleted this way as `is_deleted = 2`, so that an album listing that began
before the deletion, or lags it (#272), doesn't bring one back, also after a restart. An upload on its
way into the album, or queued for it, still uploads its photo, but no longer adds it to the album.

### Posting to a Shared Album (v26)

`shared_album_add` posts one file per photo, one at a time and in the order asked, the way
icloud.com does (#632). Other people see a post, also if it is [taken back](#removing-photos-from-an-album-v29) later, so the UI asks
before it sends the command, and no post is ever sent twice.

- **Which albums**: those the last listing marked `albums.can_post`: the user's own, and those
  open to subscribers, if iCloud takes uploads from the web for them (`iswebuploadsupported`). The album is listed once more before the first post. If it is gone or takes
  no posts any more, nothing is sent. The same goes for the rest of a run whose post iCloud refuses for that
  reason (HTTP 403 or 404). Those photos are `not_sent`, the `code` of the answer is `album_unavailable`,
  `can_post` goes to 0 and `albums_updated` is sent.
- **What is posted**: iCloud's screen-size file of the photo or video, or else the full-size one; a Live
  Photo goes as a still. With edits, only a file that has them: the photo as taken could show what the user
  cut away. iCloud's thumbnail or smallest video never goes. If there is no such file, the photo is `no_file`.
  Each file is downloaded for its post, under a new lookup, into `posting/` in the cache's folder, and deleted
  once its photo has settled. The cache is neither read nor filled: it doesn't say which version a file is.
  The name is the photo's own with that file's extension: `IMG_0001.HEIC` goes as `IMG_0001.jpg`. The location in the file stays.
- **Added** means that iCloud took the post and has processed it. That is waited for before the
  next photo, up to 2 minutes for a photo and 15 for a video.
- **Codes** of the photos in `failed`:

| Code | Meaning | The run |
|---|---|---|
| `not_addable` | Not a live, unhidden photo of the user's library whose deletion iCloud hasn't reported. Found before anything is sent, and not in `total` | goes on |
| `no_file` | No file that may be posted could be had | goes on |
| `refused` | iCloud turned this file down, or couldn't process it | goes on |
| `not_confirmed` | It may be in the album or not: iCloud was busy or didn't answer clearly, or hadn't processed it in time | ends, unless iCloud was still processing it when the wait was over |
| `album_full` | The album is at its limit; so is every photo after it | ends |
| `not_sent` | Not posted, because the run ended before it: after a `not_confirmed`, when the album refuses posts, when iCloud couldn't be asked for a photo twice in a row, or when the session, the writes switch or the sidecar ended | — |
| `cancelled` | Not posted, because the user stopped the run | — |

- **Stopping** (`shared_album_cancel`): no further request that leads to a post leaves. A file
  already posted is settled as usual, so the answer can take as long as iCloud's processing. A
  download under way is finished first.
- **The catalog**: after a run that added something, or left a photo `not_confirmed`, the sidecar reads the album again, paused or
  not, and sends `albums_updated` before the answer. If that fails, or an error ended the run, an
  incremental sync does it, unless syncing is paused. In any case the next sync reads the album
  once more, should iCloud's listing have lagged.
- **After the app has left** a run goes on as uploads do (see Leaving [above](#one-server-several-clients)). If they may not,
  the post that is out is settled and the rest are `not_sent`, also when a guest keeps the server.
  Nobody gets its answer, and an app that comes back meanwhile isn't told of it: its own
  `shared_album_add` gets `write_busy` until that run has ended.
- One `shared_album_add` runs at a time; another gets `write_busy`. It is independent of
  `album_add` and the other writes, which go to other lists on another host.
- A session that iCloud refuses is reported after the answer. Upload links and receipts are never logged.

**Posts of uploaded files (v30, #670).** Files the user dropped on a Shared Album are uploaded to the
library first, which keeps them at full quality, and posted after: `upload` with `post_album_id`
([Uploads](#uploads-v8)). Once iCloud holds a photo (`done` or `duplicate`), its post waits in the
catalog's `shared_posts_waiting`, kept in the same transaction that removes the upload's queue row, so a
crash loses neither and no post waits for a photo that isn't there. A failed or discarded upload posts
nothing. One that iCloud stored without naming its photo, which the read-back didn't find either, can't be
posted: it is `done` (or `duplicate`) with `code` `album_failed`, or, with no app connected, `failed` with
that code, and a retry posts it. One pass posts what waits when the upload queue has nothing left that it may
send now, when an `upload_discard` takes files out of the queue, after each sync, and when the libraries open and `canSharedAlbums` turns on (after a restart with sync paused,
say); a pass asked for while a `shared_album_add` runs follows it. It runs only with `canSharedAlbums`, and once the app has left only while its work goes on (as the uploads, or a guest's
sync that hands its passes on). It takes the `shared_album_add` slot, so the app's own gets `write_busy`
meanwhile, and the other way round; `shared_album_cancel` doesn't stop it. A Shared Album at a time, in
batches of at most 500, it posts as `shared_album_add` does, with the same listing, files, codes and
read-back. It passes over an album while files dropped on it are still held or queued to upload, the
one uploading included (failed ones don't count): two copies of one photo in a drop are then one post.
**Each photo leaves the list right before the request that makes its post** (`webputasset`; asking for
an upload URL and sending the bytes make none): none is posted twice, even after a crash, which may lose
the post that was out. If the pass may not post any more by the time the photo is off the list (the app
left meanwhile, and its work doesn't go on), the photo goes back where it was and the request isn't sent. A photo goes on waiting only when its post certainly wasn't sent: the run ended
before it (`not_sent`, `cancelled`), a request before that one failed (`not_sent`: it neither reads the
album again nor starts a sync, whose own pass would fail the same way), or
the catalog doesn't have the photo yet (the upload's read-back failed, and no sync has brought it),
unless a sync that listed and read every photo library and began after the upload still lacks it. Any other code
drops it. A Shared Album that takes no posts any more drops every photo waiting for it, and so does one
that is full: they are reported as `not_sent` (`code: album_unavailable`) or `album_full`, those of later
batches too. After a batch with an unclear answer (`not_confirmed`) or an error, the pass ends; the next
one goes on. Removing the library forgets them all. The pass ends, before its next post, at the end of the
session, when writes are switched off, when the sidecar ends, at a sign-out, and when the app leaves unless
its work goes on. It answers nobody: its `shared_album_progress` and `shared_album_added` have `"id": null`
and `"from_upload": true`, and `failed` leaves out the photos that go on waiting, which are in `waiting`
instead (not failures, and not posted yet: `ok` is as without them). Each entry of its `failed`
also has `filename`, the photo's file name in the catalog, when the catalog has one: the user dropped files,
and the app names them. Every batch that began gets a `shared_album_added`, also when the pass fails
after its posts (`code: shared_album_add_failed`, the photos taken and not added as `not_confirmed`).
An album's last answer in the pass has `"last": true`, the others `false`, whatever ends its part: its
last batch, an early end, an album that is closed or full, an error, or a pass that stops before its
next batch (the app left, or files dropped on it are still to be uploaded), which then sends one more
answer with nothing `added` or `failed`. A last answer's `waiting` also holds the album's photos that
the pass didn't get to. The app adds up an album's answers until the last one, and says what became of
them then. Logs give counts, never ids or names.

### Removing photos from an album (v29)

`album_remove` takes photos out of a live user album (#33). They stay in the library. For each it deletes the
`CPLContainerRelation` record `<asset>-IN-<album>` in `PrimarySync`, for photos of the Personal and the Shared
Library alike, 100 to a request that isn't atomic. The delete is a `forceDelete`, without a change tag, as icloud.com
sends it: the record says only where the photo is in the album. iCloud answers a record already gone as
deleted, so removing a photo twice is no failure. Busy answers are tried again as for `album_add`; nothing else is.
It takes turns with `album_add` and `album_delete`: another gets `write_busy`. A photo that
[waits](#adding-photos-to-an-album-v13) to be added to the album no longer does.

`shared_album_remove` deletes posts of a Shared Album, for everyone in it, with `deleteassets` (#669). The user may remove their
own posts, and any post of an album they own. That is `album_assets.can_remove`, set when the album is read: the album's
`sharingtype` is `owned`, or the post's `contributedBy` is the `callerId` of the albums' listing. All others are
`not_yours` and never sent, because iCloud answers "success" also for posts that don't exist, so its answer proves nothing.
One runs at a time, also beside a `shared_album_add`.

Both answer for every photo: in `removed`, which are out of the catalog by then, or in `failed` as `refused` or
`not_confirmed`. The first request without a clear answer ends the run, and what wasn't sent is `not_confirmed` too. The
next sync shows what became of them.

A listing or change page that began before the removal, or lags it, doesn't bring a photo back: the sidecar remembers
what it removed (`album_removals`, migration 024), also after a restart. A photo that another device puts in the album again does come back: when a sync finds a
remembered photo in an album's listing or the change feed, it looks its relation up by name and lets it in if iCloud
has it. Without a clear answer that page isn't stored, and the next sync reads it again. A deleted post's id is never
used again, so those stay remembered, and the post itself is marked deleted.

Other iCloud writes (hide, renaming albums)
arrive in P2 as new commands, each gated by its capability below.

### Links to originals (v15)

`asset_link` answers with the signed link iCloud issues for a photo's or video's original
(`resOriginalRes`: as taken, without edits), for a file too large to hand to an agent
([arch/cli-and-mcp.md](arch/cli-and-mcp.md#mcp-server-434)). The sidecar advertises
`asset_links: true` in its `hello` reply; the UI sends nothing when it is absent.

- Every request is looked up in iCloud again. A link from an earlier lookup has less time
  left, or none, so it is never an answer.
- The link works without a session, for whoever has it. Its lifetime is iCloud's (15 minutes
  observed) and can't be shortened. `expires` is read from the link's `e` parameter, which is
  undocumented: it is left out unless it is a time within the next day.
- Lookups run off the command thread, one at a time and in order. Every request gets one
  answer. Shared Album items, unknown ids and a session that isn't usable are refused at once.
  Requests still waiting when the session or the sidecar ends are answered with an `error`.
- Neither end logs or stores the link.

### A guest's sync (v20)

A guest sends `sync_start` with `unless_within` (seconds), `work_after_close` (bool, v25: the setting as the guest
read it) and no `mode`, once it is signed in. The server
decides whether there is a sync now, an incremental one, and answers each request with one `sync_ended`. If there is
one, the server finishes it whoever leaves, this guest included (v22): with the albums, and then with the passes if the
app has closed with work to go on, or isn't connected and `work_after_close` is true (#707). Otherwise it ends after the albums.
Only a request that the sync takes, or that resumes the session for one, sets `work_after_close`. It lets no upload go on
that the app left waiting. Only a pause, a sign-out, a removal, a refused session or `chitra stop` ends it before.

- `ok: true`, with `changed` (photos added or changed) and `deleted`, when the sync has read the changes of every photo
  library to their end and applied the deletions among them, or held them (the mass-delete guard). What follows isn't waited
  for, and its failures don't fail the sync: the albums, also the shared ones and their photos, which aren't counted, and the
  passes (media types, details, people, faces). Nor does a Recently Deleted that couldn't be listed. The next sync makes up for these.
  A request that comes while a sync still reads the photos, the app's or another guest's, or is to read them, is answered
  with that one, whatever `unless_within` says: also a sync queued behind the one running (whose passes, say), or one owed
  until the session is open. If the running sync is a focus sync (which may reuse cached zone discovery), the guest queues a
  discovery-backed follow-up run and is answered by that run instead (the focus run yields before its album phase). These are what `status` calls `sync.reading`. What changes during a crawl, as of a first sync, in the photos it had read comes with the next sync.
- `ok: false` and a `reason`. At once: `removing` (a library removal is under way), `paused` (by the app that is, or
  was last, connected), `sign_in`, `offline`, or `recent`: a sync has read the photos' changes less than `unless_within` ago, whoever asked for it.
  `stopped`: `chitra stop` ended it (v22).
  Or when the sync couldn't read them all: one of the first four, or `failed`, with a `message`: also
  before the albums. Signing out and removing the library answer at once.

The app gets its events as for a sync of its own, and the guest none of them. When a sync has read the photos' changes the
sidecar stores the time in the catalog, also when nothing was new: `last_sync_epoch_ms` of the row `LastSync` in
`sync_zones`. So the next server knows it, and the commands without a server.

When a sync, whoever asked for it, couldn't read the photos' changes, the server writes why to `sync-attempt` beside the catalog (v22): `failed`; `offline`, if
the session couldn't be resumed for a read; or `stopped`, by `chitra stop`. The file's time is when. A sync that a pause or the app's end cut short leaves
none, and the next one that reads the changes removes it. Reads look there and start none for 5 minutes; `chitra sync` doesn't.

A pause is the app's to remember (`settings.ini`): a server that a command started hasn't heard of it, so the command looks there first.

## Events (`chitra-sync` → `chitra`)

`preview_source` (v4) fetches the same JPEG thumbnail/poster as `thumb`, through
the thumbnail worker queue at normal/background priority, leaving one thumbnail
worker available for visible photos. It never falls back to
an original or a video rendition. Its `asset_ready` path is under
`preview-sources/`, with a matching temporary cache entry. The UI derives a
192-pixel JPEG into the persistent `preview` tier and removes only the working
copy after successfully saving the preview. A valid working copy survives a
preview write failure or interruption and can be reused. `preview` itself is
local-only, never a network download tier. Preparation has at most 16 outstanding
requests, and stops requesting further batches while hidden, paused or offline.

`edited` (v32) fetches the full-size JPEG of a photo as edited, under `edited/` and the cache key of
`display`. iCloud has one only of an edited photo (`has_adjustments`): of a photo without, or whose edit was
reverted since the last sync, the file is the one `display` gets, as the original may be a HEIC or RAW.
`original` is always the photo as taken; `thumb`, `preview_source` and `display` are as edited (#678).
`asset_ready` can name another `cache_key` than the catalog had at the request, if the photo was edited since the sync.

| Event | Fields | Meaning |
|---|---|---|
| `hello` | `id`, `protocol` (the sidecar's version), `ok`, `video_streaming`, `asset_links` (v15), `upload_posts` (v30) (bools) | Handshake reply. The app sends `upload` with `post_album_id` only after `upload_posts: true`: an older sidecar would upload the files and post none |
| `libraries_failed` | — | v13. Opening the libraries ended without a Personal library that takes albums (offline, a timeout, or only the shared ones opened), while the session stays signed in. `canAlbums` is off and no longer about to turn on by itself; a later sync or `libraries_open` may still open them, and `capabilities` then says so |
| `favorite_result` | `id`, `source_id`, `favorite`, `ok` (bool: every photo was changed), `done` (asset ids), `failed` (each: `asset_id`, `code`: `unavailable` \| `refused` \| `not_confirmed`), and `code` when not `ok` (`invalid_request`, `writes_unavailable`, `write_busy`, `favorite_failed`) | v5; per photo since v16. One terminal result for `set_favorite`. Every photo is in `done` or `failed` once the command was accepted; those in `done` are already in the catalog |
| `delete_result` | `id`, `source_id`, `ok`, `done`, `failed` and `code` as in `favorite_result` (`delete_failed` in place of `favorite_failed`) | v7; per photo since v16. One terminal result for `delete_asset` |
| `album_created` | `id`, `title`, `ok`, `album_id` or `code` (`invalid_request`, `writes_unavailable`, `write_busy`, `album_create_failed`) | v8. Reply to `album_create`. On success the album is already in the catalog (`albums_updated` comes first), so an `upload` with this `album_id` is accepted at once. A failed create is never retried by the sidecar: iCloud may have made the album anyway, and the next album sync shows it if so. The sidecar sends the create pyicloud would send, under a record name it chooses. A reply that lacks something pyicloud checks (iCloud leaves `isDeleted` out of album records) is settled by looking that record up: a live album with the exact title is the new album, and anything else is `album_create_failed` |
| `album_added` | `id`, `album_id`, `ok`, `added` (asset ids), `waiting` (asset ids, v28), `failed` (each: `asset_id`, `code`: `not_addable` \| `refused` \| `not_confirmed`), and `code` when not `ok` (`invalid_request`, `writes_unavailable`, `album_unavailable`, `write_busy`, `album_add_failed`) | v13. Reply to `album_add`, once for the whole command. Every photo is in `added`, `waiting` or `failed` once the command was accepted; `ok` is true when none failed. Photos in `added` are already in the catalog's album (`albums_updated` comes first); those in `waiting` are Shared Library photos that a later sync adds ([above](#adding-photos-to-an-album-v13)), and `album_waiting` comes first when they changed what waits |
| `album_waiting` | `count` (photos waiting in all), `albums` (each: `album_id`, `count`) | v28. The Shared Library photos waiting to be added to albums: sent at the app's `hello`, and whenever they change (an `album_add`, a sync's pass, `album_waiting_cancel`, which always gets one) |
| `album_deleted` | `id`, `album_id`, `ok`, and `code` when not `ok` (`invalid_request`, `writes_unavailable`, `album_unavailable`, `write_busy`, `album_delete_failed`, `not_confirmed`) | v24. Reply to `album_delete`. On success the album is already gone from the catalog (`albums_updated` comes first). `not_confirmed`: iCloud may have deleted it |
| `album_removed` | `id`, `album_id`, `ok`, `removed` (asset ids), `failed` (each: `asset_id`, `code`: `refused` \| `not_confirmed`), and `code` when not `ok` (`invalid_request`, `writes_unavailable`, `album_unavailable`, `write_busy`, `album_remove_failed`) | v29. Reply to `album_remove`. What is in `removed` has left the catalog's album (`albums_updated` comes first) |
| `shared_album_removed` | The same, and in `failed` also `not_yours`; `code` may be `shared_album_remove_failed` | v29. Reply to `shared_album_remove` |
| `shared_album_progress` | `id`, `album_id`, `done`, `total` (photos), `from_upload` (v30) | v26. How far a `shared_album_add` is: once before its first post, then after each photo that was posted or failed on its own. `total` leaves out the `not_addable` ones; a run that ends early never reaches it. With `from_upload: true` and `id` null, a run of the posts of uploaded files ([above](#posting-to-a-shared-album-v26)) |
| `shared_album_added` | `id`, `album_id`, `ok`, `added` (asset ids), `failed` (each: `asset_id`, `code`: `not_addable` \| `no_file` \| `refused` \| `album_full` \| `not_confirmed` \| `not_sent` \| `cancelled`), and `code` when not `ok` (`invalid_request`, `writes_unavailable`, `album_unavailable`, `write_busy`, `shared_album_add_failed`), `from_upload` (v30) | v26. Reply to `shared_album_add`, once for the whole command. Every photo is in `added` or `failed` once the command was accepted; the codes are explained [above](#posting-to-a-shared-album-v26). With `from_upload: true` and `id` null, the end of a batch of the posts of uploaded files: `failed` lists only the photos that wait no more, each with its `filename` when the catalog has one; `waiting` those that wait on; `last` true on the album's last answer in the pass |
| `upload_queued` | `id`, `ok`, `uploads` (`upload_id`, `path` each, in order) or `code` (`invalid_request`, `writes_unavailable`, `album_unavailable`) | v8. Reply to `upload`. Nothing is queued unless `ok` |
| `upload_state` | `upload_id`, `path`, `state`, `code` (optional), `asset_id` (with `done` and `duplicate`) | v8. One upload changed state; see [Uploads](#uploads-v8) |
| `capabilities` | `canFavorite`, `canHide`, `canDelete`, `canUpload`, `canAlbums`, `canSharedAlbums` (v26) (bools) | v2. The writes the UI may offer right now. See below |
| `auth_state` | `state`: `authenticated` \| `needs_login` \| `needs_2fa` \| `adp_blocked` \| `session_expired` \| `offline` \| `account_mismatch` \| `clearing_library` (both v6), `apple_id`, `hint`, `hint_code` (optional) | Session state for the sign-in, 2FA and status UI. `authenticated` makes the UI start an incremental sync. `session_expired` and `adp_blocked` come only from the session that is current: a request refused under a session that a newer sign-in has since replaced reports nothing. Its sync reports no other failure either (an `error` event), and a sync running when a sign-in lands runs again under the new session, its download is queued again, its upload stays queued, and its write fails with its usual code. When `hint_code` is one of `adp_blocked`, `adp_web_access`, `credentials_required`, `enter_2fa_code` or `sign_in_first`, the UI translates it locally and falls back to `hint` otherwise |
| `sync_progress` | `zone`, `synced`, `total`, `phase`: `crawl` \| `changes` \| `albums` \| `idle` | Status-bar progress, throttled. `idle` ends a sync, including one that failed. The media types, asset details, people, faces and contributors passes run after it, with no other phase in between (see `background_progress`), and end with a second `idle`; a `sync_start` meanwhile runs at their next batch. The media types and people ones send `catalog_batch` as they go |
| `background_progress` | `phase`: `edits` (v32) \| `media_types` \| `details` \| `people` \| `faces` \| `""`, `done`, `total` (photos; both 0 for `people` and `faces`) | v14. The pass that runs after a sync, throttled like `sync_progress`. `details` is also the pass for who added the photos of a Shared Library, which comes last. It is no sync: `sync_start` and a pause work as without it. The first pass comes before the `idle`, one follows another directly, and one that gives way to a sync is ended by that sync's first phase, so there is no gap in which nothing seems to run. `""` once none runs, however it ended |
| `catalog_batch` | `inserted`, `updated`, `deleted`, `edited` (v32, bool) | Committed catalog changes: a reload signal, coalesced to at most one per second ([arch/sync.md](arch/sync.md#sidecar-control-plane-protocol-chitra--chitra-sync)). With `deleted` > 0 the UI rereads the whole view, since a new row may reuse a deleted row's rowid. `edited`: a download found that the photo was edited or reverted since the sync. It is sent at once and apart from the summed ones, and the UI rereads the view and makes previews again, as no sync may follow |
| `deletions_held` | `count`, `revision` (int), `notify` (bool) | v10. The mass-delete guard holds `count` deletions; 0 when none are left. `revision` names exactly this set and is another one after any change. With `notify` the UI asks the user, even after Ignore: sent so after `hello`, when deletions joined the set, and when `deletions_apply` was refused or cut short. Without it the set shrank |
| `library_cleared` | — | v6. Every iCloud row is gone; drop what is in memory and reload. When switching accounts the cached files are gone too, and `authenticated` follows; when removing the library the files follow |
| `library_removal` | `percent` (int) | v11. How much of the cached files `clear_library` or `sign_out` with `remove_library` has deleted |
| `albums_updated` | — | Album metadata or membership changed. Initial/full sync publishes user album/folder and Shared Album titles before photo crawling; counts, members and covers may still be incomplete |
| `asset_ready` | `source_id`, `asset_id`, `tier`, `cache_key`, `rel_path` | A download is in the cache at `rel_path` (relative to the cache root; the UI rejects paths that escape it) |
| `asset_progress` | `asset_id`, `tier`, `received`, `total` | Byte progress of a large download, throttled |
| `asset_failed` | `source_id`, `asset_id`, `tier`, `reason` | A download gave up; `reason` is redacted, user-readable text |
| `asset_link` | `source_id`, `asset_id`, `request_id`, and either `url`, `size` (bytes) and, when known, `expires` (Unix seconds), or `error` (a short English reason) | v15. The one answer to an `asset_link` command |
| `sync_ended` | `id`, `ok`, `reason`; `changed` and `deleted`, or `message` | v20. The one answer to a guest's `sync_start`; see [A guest's sync](#a-guests-sync-v20) |
| `sync_outcome` | `ok` | v21. How a sync went, once for each: `true` once it has read every photo library's changes, `false` when it couldn't and the next one tries again. Before the albums and the passes that follow. None for a sync that was stopped, or that lost the session (`auth_state` says that). The iCloud menu shows it |
| `shutdown` | `id`, `ok` | Reply to `shutdown` |
| `error` | `id` (optional), `code`, `message`, `reason` (optional) | `code` is one of `auth`, `network`, `protocol` (unparseable line), `unknown_cmd`, `schema_error`, `schema_too_new`, `schema_migration_failed`, `clear_library` (v6), `downloads_only`, `app_connected`, `other_folders`, `command_failed`. Schema errors are sent before the sidecar exits with status 3. `message` is redacted. When `reason` is one of `account_locked`, `security_keys_unsupported`, `photos_not_enabled`, `icloud_unreachable`, `invalid_credentials`, `legacy_2sa_unsupported`, `invalid_2fa_code`, `remove_library` (v11), `sign_in_failed` or `clear_library` (both v21), the UI translates it locally and falls back to `message` otherwise. `sync_failed` (v21) only goes to Diagnostics: `sync_outcome` tells the user |

## One account per library (v6)

`sources.account_id` records whose iCloud library the catalog holds, as a digest of Apple's
account number (`dsid`). The Apple ID can't be used: it can be changed. Password sign-in, the
2FA code and `auth_resume` all end in the same check, before anything is synced, fetched or
written. A library without an owner adopts the account; another owner gives
`account_mismatch`, and the sidecar stays offline until the UI sends one of:

- `sign_out` (Cancel): the new session is dropped and the old library stays, browsable
  offline. Its owner can sign back in and carry on.
- `clear_library`: `auth_state` `clearing_library`, then the sidecar deletes the rows of
  `icloud` and `icloud_shared` in short transactions, every cached file the catalog no
  longer lists and the image index (`index.db` with its `-wal`/`-shm`), sends `library_cleared`, deletes the catalog's backups, compacts the
  database, records the new owner and sends `authenticated`. iCloud is never touched.

The owner changes last and the sync positions go first. So after a crash, `sign_out` or an
`error` halfway, the library still belongs to the old account: the question is asked again,
and the old owner signing back in gets a full crawl.

## Removing the library (v11)

`sign_out` with `remove_library: true` signs out and then leaves nothing of the library in
Chitra's folders. It works in any state, so the UI also sends it when already signed out, to
remove a library an earlier sign-out kept:

1. `auth_state` `clearing_library`. Sign-in commands are ignored until the end.
2. The catalog rows, the upload queue and the photos waiting to be added to albums go, then `library_cleared`.
3. The cached files, the image index (`index.db` with its `-wal`/`-shm`) and the images pasted for upload go, with `library_removal` progress.
4. The library's owner is forgotten, the catalog's backups are deleted and the database is
   compacted, so deleted rows can't be read from the file.
5. `auth_state` `needs_login`.

A file named `library-removal` next to the catalog exists from the command, before anything is
deleted, until step 5. When the sidecar finds it at `hello` (Chitra quit or crashed halfway),
it starts again at step 1. With `CHITRA_OFFLINE=1` the UI starts no sidecar, so that waits for
the next start without it. A failure sends `error` with code `clear_library` and reason
`remove_library`, then `needs_login`, and leaves the file for the next start. Until then
`auth_resume` only answers `needs_login`: a saved sign-in can't call off the removal. A plain
`sign_out` deletes it, and signing in deletes it or fails: a library someone went on using is
never removed. If the file can't be created, nothing is removed and the `error` has no
`reason`: nothing will try again.

Session files that can't be deleted fail a removal like anything else that stays. After a
plain `sign_out` they are an `error` with code `auth` before `needs_login`.

## Capabilities (v2)

```json
{"event":"capabilities","canFavorite":false,"canHide":false,"canDelete":false,"canUpload":false,"canAlbums":false,"canSharedAlbums":false}
```

A capability is true only when all of these hold:

1. **The `icloud.writes` switch is on.** The UI reads it at startup (`CHITRA_ICLOUD_WRITES`,
   else `writes` under `[icloud]` in `config.toml`; on by default) and sends it with `hello`.
2. **The session is usable**: signed in, not expired, not offline, not blocked by
   Advanced Data Protection.
3. **The sidecar implements that write.** `canFavorite`, `canDelete`, `canUpload`,
   `canAlbums` (adding uploads or photos to a user album, and creating or deleting one) and `canSharedAlbums`
   (posting to a Shared Album) are implemented today. Hide remains false. `WRITE_SUPPORT` in `server.py`
   declares the implemented commands.
4. **For `canAlbums` only: the Personal library can take a new album.** pyicloud answers
   this for the opened `PrimarySync` library (`correlated_album_creation_available`), with
   no request. The sidecar opens its libraries right after signing in, whether or not
   syncing is paused; until then `canAlbums` stays false. If that fails (offline,
   a timeout), the next sync opens them, or while paused the next `libraries_open`.
5. **For `canSharedAlbums` only: the account has Shared Albums.** pyicloud knows their host from
   the sign-in, with no request; the flag turns on when the libraries open, as `canAlbums` does.
   Which albums take posts is each album's `can_post` in the catalog.

When it is sent: after every `hello`, right after every `auth_state` event, and whenever
opening the libraries changes a flag (in practice `canAlbums` and `canSharedAlbums`, just after signing in). So the UI
always holds the capabilities that match the current session, and losing the session
(sign-out, expiry, ADP, offline) takes every write away in the same breath.

How the UI uses it (`ICloudSource::capabilities()`, `Backend.canFavorite` … `canAlbums` in QML):

- Everything is false until a `capabilities` event says otherwise, and again whenever the
  sidecar is restarted, exits or crashes.
- Only a JSON `true` enables a flag. A missing, non-boolean or unknown key is ignored and
  leaves that write off.
- Write actions (buttons, shortcuts, menu items) bind their enabled state to these
  properties instead of hard-coding it. The sidecar still re-checks each write command
  itself; capabilities decide what the UI offers, not what is safe to execute.

## Held deletions (v10)

A sync bug or an API change that reports every photo as deleted must not take the library
down. When one sync reports more than max(500, 5% of the library) deletions, soft or
permanent, the sidecar applies none of them and everything else as usual.

- **Recorded first.** A deletion iCloud reports for a live photo goes to
  `pending_deletions` (migration 015), in a transaction that precedes saving the sync position
  past it. The photo stays live. So the position advances normally, and a deletion is neither
  lost nor read twice, wherever a crash or restart falls.
- **Decided once.** When a sync has read every zone to its end, `settle_deletions()` in `db.py`
  applies all recorded deletions or marks them held. Deletions of a sync that was cut short
  (paused, offline, a failed zone, a crash) stay recorded and count with those of the sync that
  finishes, so a wave split into pages, zones or several attempts still counts as one.
- **While some are held**, later deletions join them, whatever their number. A photo iCloud
  reports live again leaves the set.
- **The user's own.** A `delete_asset` marks the photos iCloud confirmed at once, and they are
  never counted.
- **Review** shows the held photos of both libraries, whichever one the user looks at: Apply
  takes them all.
- **Apply** (`deletions_apply`) follows exactly the held set its `revision` names.
  Cut short, also by a sign-out, the rest stays held and is asked about again.
- **Not Now** is the UI's alone: it hides the banner until `notify`, so until the set
  grows or Chitra starts again.

`_mark_deleted()` is the only code that turns a live photo into a deleted one: from
`settle_deletions()`, `deletions_apply` and a confirmed `delete_asset`. A new source of
deletions calls `record_deletions()` during a sync instead of writing `is_deleted`.

## Favorite feedback and recovery (v5)

The UI applies a small in-memory favorite override for the photos of the request, leaving its shared catalog snapshot
and SQLite untouched while the request runs. The viewer and grid heart agree even if
navigation changes the subject. The result triggers a worker-thread verify
read (a delta cannot see in-place flag updates); the override of the photos in `done` remains until
that read agrees, and the others lose theirs at once, with one message saying how many. Unhearting in Favorites removes the asset after confirmation. The UI matches
results by command id and takes only photos it asked for. Expired auth, sidecar
exit or no response in time (45 seconds per 100 photos) removes the whole override and shows a
translated error.
No offline write queue is kept; retry is explicit. A timed-out write may still finish
remotely; the next refresh reconciles the catalog.

## Uploads (v8)

`upload` hands files to the sidecar's upload queue, the `upload_queue` table (migration 011).
A row stays from that moment until iCloud holds the file or the user discards it, so
pending work survives restarts, crashes and lost sessions.

- **Placeholders**: each queued file is also an asset of the `upload` source, with
  `asset_id` `u<upload_id>`, at the `capture_ms` and time zone the UI read from the file
  (else now), with its dimensions. The grid shows it like any photo, drawn from the file
  itself (the UI reads the path from `upload_queue`); the placeholder goes with its queue
  row. A `catalog_batch` follows every change.
- **Undo window**: with `hold: true` the files wait as `held` until `upload_release`, or
  `upload_discard` (Undo). Nothing reaches iCloud while held. A hold that outlives its UI
  (a crash or a quit) is released by the next `hello`: the user never undid it.
- **Accepted files**: absolute paths to existing files ending in `.jpg`, `.jpeg`, `.png`,
  `.heic`, `.heif`, `.dng`, `.webp`, `.mov`, `.mp4` or `.m4v` (iCloud refuses GIF and TIFF)
  (`.mov`, `.mp4` and `.m4v` are videos). The optional numbers must be in range
  (`tz_offset_sec` within ±18 h, `capture_ms` within ±10¹³, sizes within 0…2³¹−1). One unusable file or field refuses the whole
  command (`invalid_request`); the UI filters first. Without `canUpload` the reply is
  `writes_unavailable`.
- **Order and pace**: one file at a time, oldest first, into the Personal library
  (`PrimarySync`), even for Shared Library users. Only while `canUpload` holds. The next
  file waits, still `queued` and with no new `upload_state`, while the user waits for a
  download: any fetch asked for with `priority: "high"`, queued or running. It starts
  once they finish or are cancelled. The file already uploading always finishes;
  `normal` fetches (background thumbnails, the viewer's read-ahead) never hold the queue.
- **States** (`upload_state.state`): `uploading`; `done` and `duplicate` (with the
  `asset_id` iCloud holds; the row and placeholder are gone); `failed` (with `code`
  `upload_failed`, `file_missing` or, with no app connected, `album_failed`: the photo is in iCloud, and a retry only adds it to the album or posts it; waits for `upload_retry` or `upload_discard`);
  `queued` (after a release or retry, or when the queue stops: `code` `network` or
  `unavailable`, or no code when the session expired); `discarded`. A file that can't be
  read when its turn comes fails as `file_missing`. `upload_discard` never takes the file
  already uploading: it is reported `done` or `duplicate` instead.
- **Waiting, not failing**: losing the session, going offline or turning writes off stops
  the queue with every file still queued. Nothing retries on a timer: the queue moves
  again on `hello` with writes on, `authenticated`, `sync_start` (window focus and `R`),
  `upload`, `upload_release` and `upload_retry`. After `hello` the sidecar sends one
  `upload_state` per row still waiting, so a reconnected UI can show it.
- **After upload**: the sidecar reads the new records back (bounded wait), writes them to
  the catalog in place of the placeholder (keeping any favorite or delete confirmed
  meanwhile), emits `upload_state` (`done` or `duplicate`) before the `catalog_batch`
  that removes the placeholder (so the UI can remap focus, viewer and selection before
  reloading), and keeps the uploaded bytes as the cached `original`, videos included,
  with an `asset_ready` like any download, so nothing downloads again. A file changed
  since it was sent isn't kept. If the read-back fails, `done` comes without the records
  and the sidecar starts an incremental sync to bring the photo in, unless syncing
  are paused.
- **Shared Albums (v30)**: with `post_album_id`, each photo is posted to that Shared Album once iCloud
  holds it ([Posting to a Shared Album](#posting-to-a-shared-album-v26)). It must be one the last listing
  marked `can_post`, else the whole command is `album_unavailable`; without `canSharedAlbums` it is
  `writes_unavailable`, and with `album_id` too `invalid_request`. The UI asks before it sends it.
- **Albums**: with `album_id`, each placeholder is also a member of that album (an
  `album_assets` row of the `upload` source), and after upload the photo joins the album in
  iCloud (a `CPLContainerRelation`, then an `albums_updated`). The album must be a live user
  album of the Personal library: shared albums, folders and deleted albums refuse the whole
  command with `album_unavailable`. A photo that iCloud stored but that couldn't join the
  album is still `done` (or `duplicate`), with `code` `album_failed`. iCloud's album listing
  can leave the photo out even though its relation is stored (#303), so it stays in the album
  until a listing has shown it once or iCloud says the relation is gone. Right after an upload,
  iCloud can be too busy for the album change; it is sent again as above. A duplicate joins the
  album too. To upload into a new album, the UI first sends `album_create` and then
  `upload` with the returned `album_id`.
- **Duplicates**: a file iCloud already holds is not stored twice; `duplicate` names the
  existing asset. This is also what makes a retry safe after an unclear outcome (a
  timeout after iCloud stored the file, or a crash): the file comes back as a duplicate.
- **Account switch**: `clear_library` empties the queue and its placeholders, and the posts that wait,
  so nothing meant for the old account goes to the new one. The files themselves are never touched.
