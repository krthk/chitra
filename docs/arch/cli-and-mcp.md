# Command-Line Reads & MCP Server

Part of [Architecture](../architecture.md).

## Command-line reads (#18)

`chitra search|info|albums|people|stats` run in the `chitra` binary before any GUI object exists
(`cli::isCliInvocation`): no window, sidecar or network. `query::Catalog`
(`src/catalogquery.*`) returns JSON and `src/clicatalog.cpp` parses and prints. The
catalog is opened with `query::Catalog::open(…, Upgrade::WhenAlone)`
(`CatalogDb::upgradeAndOpenReadOnly`), which never creates it, upgrades an older one when nothing else uses
the library ([who migrates](catalog-and-cache.md#schema-migrations-f03), #704) and refuses a newer one. It reads on a
read-only connection. (SQLite may leave an empty `-wal` and a `-shm` beside a WAL database that no one else has open.) Hidden and deleted photos are excluded in
every query. Filters that no index covers (camera, lens, file name) scan the visible assets once,
looking each one's details up by primary key.
`--no-location` keeps only photos that lack a latitude or a longitude, so it can't be used with `--place` or `--near`.
`search` orders by capture day and time, newest first; `--oldest` (`oldest` in MCP) is the
exact reverse, from the same index, and with `--person` replaces the surest-first order.
`stats --by month|day` lists its groups in date order; the other groupings by count.
`--by state` and `--by country` ask `Regions` (below), `--by place` asks `Basemap::nearestPlaceName`, as the `place` of
`search` does; each is an SQL function called for every photo (`chitra_state()`, `chitra_country()`, `chitra_place()`).
`--by person` and `--person` [read the index](image-index.md#reading-the-index-559-560).

`--place` may be repeated, and a photo in any of the places matches, as places typed together in the search field
do (#697). A name that is a town of `asset_towns` (#744, below), whole, ignoring case and accents, matches the photos
named after it, as the field's town chip does, unless it names a country or state with a photo in it
(`Catalog::townsCalled`, #788); otherwise `Catalog::resolvePlace` reads it.
`--place` with a country or state matches its outline: `Regions` (`src/regions.*`) reads
the embedded `share/regions/world.crg` on first use (about 15 ms and 8 MB; the GUI only
for the search field in Places, off its main thread, until Places closes), and is called
from SQL as `chitra_in_region()` after a bounding-box prefilter on `idx_assets_geo`, so totals and pages come from the same query. A country is the union of
its states. A group (#910: a continent, a part of one, England) is a list of countries or states and
matches a photo in any of them; `find()` has it after the countries and before the states, so `america` is the United States here, while the
search field reads all of the Americas first. A photo's own place is never a group. A point outside every outline belongs to the nearest one within 15 km:
simplified coastlines and GPS drift put beaches and piers in the sea.

One folding compares names everywhere (`fold()` in `src/namefold.h`, #910): case, accents of Latin, Greek and Cyrillic letters,
and letters without a decomposition (`ø` as `o`, `ß` as `ss`). For places a hyphen or an apostrophe is also as good as a space (`placeKey()`).
The map's labels are folded as they are searched, without a copy of the 230,000 names in memory.
Names match whole, or else by their beginning (`matchesPlace` in `src/placedata.h`), unlike
the map's own search field, which lists every place that contains the letters while you type
(`Basemap::searchPlaces`). `MapController::searchPlaces` adds the state and country each result
is in, and lists a town that the map data has twice (Natural Earth and GeoNames, or GeoNames
alone) once. Of places that match as well as each other, those with photos within 5 km of their reach come first; the squares
with photos, and the countries and states, are gathered off the GUI thread when the field is first used and when the photos change. Only when nothing matches
does it offer up to 5 names with a typo or two (`typosAllowed()`). A name that is no country, state or city label is looked up in
`Places` (`src/places.*`), which reads the embedded `share/places/world.cpl` on first use
(about 10 ms and 2.6 MB; the GUI never does): parks, islands, lakes and other features by
outline, tested in SQL as `chitra_in_feature()`, and other names of cities, at the position
of the map's label. The map's small towns (`sizeClass` 4: under 15,000 people, or next to a larger city) are asked last,
and only by their whole name: many share the name of a park, an island or a city elsewhere. Features can overlap and have no 15 km margin; the build tool widens them.

`chitra index` and `chitra search --text` (`src/cliindex.cpp`) run the
[image index worker](image-index.md#image-index-435-445) with the app's data and cache folders: `uv` from
`PATH`, and the script beside the binary's `share/chitra`, in the source tree or under
`/usr/share`. `CHITRA_INDEX_WORKER` replaces that whole command prefix (split like
`QProcess::splitCommand`), which is how `tests/test_cli_index.py` runs without uv or the
model. The worker gets its own session, so Ctrl+C reaches only `chitra`, which passes one
SIGTERM on and waits; if `chitra` itself is killed, the kernel sends that SIGTERM.
`chitra index` exits with the worker's code, or 1 when the worker could not start or ended
without its JSON.

`src/indexworker.*` holds how the worker is found and started, for the command line and for
[the search field](image-index.md#search-in-the-app-465).

A search by content, and how many photos each person is in, is answered [in this process](image-index.md#reading-the-index-559-560);
only a description needs the worker, for its vector (`embed`), and with `--check` for [what the reader says](image-index.md#who-asks-it)
of the first 20 results (`check`).

`chitra export` and `chitra show` (`src/cliexport.cpp`) read the catalog the same way.
`export` copies files that `CacheManager` resolves inside the cache. The rest it
[downloads](#downloads-for-the-commands-500-619), eight asked for at a time, and copies each
as it arrives, before the cache limit can evict it. It never starts the app. An `original` is
only exported from a cache entry under the original's checksum: when iCloud lists no
original, the sidecar caches the next best version under the photo's own key instead.

`chitra import` is in the same file. It checks that it can read each path, looks the album up in the catalog,
and hands both to the app, which it starts if needed ([the URIs](../architecture.md#3-high-level-system-architecture--process-boundaries)).
The app then does what a drop on its window does, so Undo, the questions and the refusals are the same.
MCP has no tool for it.

## Downloads for the commands (#500, #619)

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

## Reads that sync (#621)

A command that answers from the catalog, and so each such tool of the MCP server, looks at when the last sync was
(`freshness()` in `src/clisync.cpp`): one row of `sync_zones`. Within `kSyncEverySec` (5 minutes) that is all it costs. After
that, it starts `chitra-sync sync` detached and answers from what is there. That short process asks the library's server for a sync,
starts one if there is none, and ends. Nothing waits for the sync, which
the server finishes by itself, albums included, and then ends. Nothing is resident, and nothing starts it but a read.

- **At most one, and not again at once.** The sidecar has the last word: it counts the app's syncs too, and makes one of two that
  are asked for at once ([protocol](../sync-protocol.md#a-guests-sync-v20)). To save a process, a read first asks the socket whether a sync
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
command started. When it leaves, its video and downloads stop, whether or not a command stays. [sync-protocol.md](../sync-protocol.md#one-server-several-clients)
has the details.

**Work after the window has closed (#620).** With `icloud.work_after_close` on, a running sync with its
passes, the released uploads and posts to a Shared Album (#632) go on when the app leaves. `SyncServer.works_alone()` is the one
place that says whether anything is left to do without a client. A sync that a command asked for is, until it has read the albums, whatever the setting says (#660); without the app,
its passes then go on too if the command read the setting as on (`work_after_close` of `sync_start`, #707; a
settings file it can't read counts as off), so a pass that a command's sync interrupted, or that the window left owed,
ends without the window. That keeps the server for the sync only (`_guest_passes_go_on`): uploads that the window left
waiting go on only by its own setting (`_app_work_goes_on`). The hub asks it when a client has gone and
whenever a sync, the upload queue or a write ends, so nothing polls. Paused, signed out, or with a library removal
under way, all of that stops as the app leaves. A change to favorites, albums or deleted photos isn't part of it: the user
made it, so it is finished unless the session ends (#784, [sync.md](sync.md)). A refused session ends the work, whatever request was refused: nothing signs in or asks again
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

## MCP server (#434)

`chitra mcp` (`src/climcp.cpp`) is a Model Context Protocol server on stdin and stdout,
one JSON-RPC message per line, headless like the other commands, single-threaded and gone
when stdin closes. It speaks the handshake-based protocol (2025-11-25, 2025-06-18); newer
clients find no `server/discover` and fall back to `initialize`. A tool is a command (`propose_album` is
`propose album`): its
arguments are turned into a command line, `cli::capture` runs it, and its `--json` output
is the result, so the rules above (hidden photos, limits of what is read or started) hold
without a second implementation. A new tool is a line in `kTools` with its parameters.
What a command says (notes, errors, why a file is `missing`) names its options, so the server rewrites those that are
arguments of the tool called (`--no-location` to `` `no_location` ``) before it answers (#990).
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
link up ([`asset_link`](../sync-protocol.md#links-to-originals-v15)). An uncached video asked for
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
