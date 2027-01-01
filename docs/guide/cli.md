# Command line and AI agents

Part of the [Chitra user guide](../guide.md).

## Search from the command line

`chitra` can also answer questions about your library in a terminal or a script, without
opening a window. The commands in this table answer from the catalog on this computer, at once and without
the network, and [have it brought up to date](#how-current-the-answers-are) for the next time. Hidden and deleted photos are never listed, and there is no option
to include them.

| Command | What it prints |
|---|---|
| `chitra search [filters]` | Photos and videos, newest first (`--oldest`: oldest first): 50 at a time (`--limit`, up to 500; `--offset`), and how many match. `--text` and `--like` [search by what a photo shows](#search-by-what-a-photo-shows), `--ocr` [by the text in it](#search-by-the-text-in-photos), `--person` [by who is in it](#search-by-who-is-in-photos) |
| `chitra info <id>...` | Everything known about each photo: albums, camera and exposure, keywords, matched named `people` (with scores, when indexed), view and share counts, `burst_flags` (iCloud's own burst bits), and the files cached on this computer (`preview`, the grid's 192-pixel image; `thumb`, `medium`, `original` and `video`). `--ocr` adds [the text in it](#search-by-the-text-in-photos) |
| `chitra albums` | Albums, folders and Shared Albums, with their ids and counts (`--json`: `{"albums": [...]}`) |
| `chitra people` | The people you named in iCloud Photos, with the number of reference face pictures iCloud keeps of each (`crops`) and how many are on this computer (`cached_crops`). Someone merged into another person counts as that person. `--all` adds the people without a name, `--photos` how many photos [`search --person`](#search-by-who-is-in-photos) finds of each. Pets are marked `(pet)` (`pet` in the JSON) |
| `chitra stats --by camera\|lens\|year\|month\|day\|kind\|country\|state\|place\|person [filters]` | How many match per group, and how many of those are favorites. The largest group comes first, except months (`YYYY-MM`) and days (`YYYY-MM-DD`), which are in date order, oldest first. `state` names the country too (`Punjab, India`), `place` is the nearest named place, as `search` prints it (places that share a name are one group), and `person` is [who is in them](#search-by-who-is-in-photos). What isn't known is `(unknown)`, `null` in the JSON |

Filters all have to match:

| Filter | Matches |
|---|---|
| `--from`, `--to` `YYYY-MM-DD` | The day a photo was taken, where it was taken. Photos without a date never match. `--from` can't be later than `--to` |
| `--album <title or id>` | One album or Shared Album |
| `--kind <kind>` | `photo`, `video`, `live`, `portrait`, `panorama`, `timelapse`, `slomo`, `burst`, `screenshot` or `animated` |
| `--favorite` | Favorites |
| `--camera <text>`, `--lens <text>` | Part of the camera's or lens's name, ignoring case for the letters A to Z |
| `--filename <name>` | A file name, ignoring case for the letters A to Z, with or without its ending: `IMG_1234` also finds `IMG_1234(1).JPG`, but not `IMG_12345.JPG`. Several photos can share one |
| `--place <name>` | Anywhere in a country, state or province (English names), in a continent, a part of one or a nation of a country (`Europe`, `Southeast Asia`, `England`), or in a park, island, lake or coast; the photos named after a town, without those around it that the search field adds; or within `--radius` km (default 25) of a city. Repeat it for a photo in any of several places |
| `--near <lat>,<lon>` | Within `--radius` km of a point |
| `--no-location` | Only photos without a location, which `--place` and `--near` never find; not together with them |
| `--around <id>` | Only photos taken within `--window-minutes` before or after this photo (excludes it; closest in time first unless `--text`, `--like`, `--ocr`, `--person` or `--oldest` sets the order) |
| `--window-minutes <N>` | Minutes before and after `--around` (1 to 10,080; default 30) |
| `--library personal\|shared\|all` | One library, or both (the default, whatever the window shows) |

`search` covers your iCloud library; Shared Albums are searched only when you name one
with `--album`. `--oldest` turns the date order round, so photos without a date come first;
it can't be used with `--text` or `--like`, which rank by content. Photos still waiting to
upload are left out, and so are the frames of a burst other than its top photo and those you picked, also with `--kind burst` and `--album`: `chitra albums` counts them, and `chitra info` and `chitra export` take their ids. Coordinates are printed only with `--with-gps`; the nearest place name, the state or province (`region`) and the
country are always shown. What iCloud doesn't know, such as the date of an undated photo,
is `null`. Add `--json` for one JSON
document:

```console
$ chitra search --camera "iphone 15" --favorite --limit 1 --json
{"assets":[{"captured":"2024-03-10T05:00:00+09:00","country":"France","favorite":true,"filename":"IMG_0001.HEIC","height":3024,"id":"AbC123","kind":["photo","live"],"place":"Paris","region":"Paris","source":"icloud","width":4032}],"limit":1,"offset":0,"total":12}
```

`--place` takes a country first, then a continent or other group of countries or states, then a state (the largest of that name), then a city; but a
major city wins over a state elsewhere that shares its name (San Jose, Victoria). A town your
photos are named after (the place the info panel shows) comes before a city, a park or
island, and a state where you have no photos: it finds those photos and no others, however
far from the town, and `--radius` doesn't apply. Add the country to pick a state:
`--place "Georgia, United States"`. After those come parks, islands, lakes, coasts and other
features by their outline (`Yosemite`, `Oahu`, `Lake Tahoe`), then other names of cities:
former ones, other spellings and abbreviations (`Bombay`, `Bangalore`, `NYC`), and last small
towns, down to about 500 people (`Solvang`). When a city
shares its name with an island or a park elsewhere, use the full name:
`--place "Flores Island"`. The parks are the US national parks, a lake includes the 13 km
around it, and smaller islands aren't known.

A name has to match whole, ignoring case and accents. If none does, the beginning of one
will do when it has the whole first word and at least three letters: `Rio`, `San Fran`.
Letters inside a name never match, and a name that isn't found is an error.

A photo up to 15 km off a coast counts as in the nearest country and state. Overseas
territories with their own entry on the map, such as Puerto Rico, aren't part of the
country they belong to. The `area` in the JSON lists what each place matched (`kind` is
`country`, `region` for a continent or other group, `state`, `town`, `place` for a city's circle, or the kind of feature), and `also`
lists other states of that name.

### How current the answers are

When the library was last synced with iCloud more than 5 minutes ago, a command that reads it starts a sync in the background
and answers at once from what is here, so the next answer has your new photos. To wait for them, run
`chitra sync` first:

```console
$ chitra sync
Up to date: 12 added or changed, 0 deleted.
```

It ends when what changed in your photos is here, or says why it isn't, with exit code 1; what changed in albums may follow later. `--timeout <seconds>` waits no longer than that. The sync
goes on in the background until your photos and albums are up to date, whoever asked for it, and nothing keeps running after that. `chitra status` shows a sync that runs and `chitra stop` ends it.

Every answer says how current it is. In the JSON (also of `export`, and of the agent's tools) that is `catalog`:

| Field | Meaning |
|---|---|
| `synced_at` | When what changed in your photos was last read from iCloud (UTC), also if that was nothing. Albums, also the shared ones, may follow a little later. `null`: not since Chitra keeps this time |
| `sync` | `current`: less than 5 minutes ago. `started`: by this command. `running`: started by one before. Or why there is none: `paused` (you paused syncing), `sign_in` (open Chitra and sign in), `offline` (`CHITRA_OFFLINE` is set, or iCloud couldn't be reached), `failed` (one a few minutes ago couldn't read the photos' changes; it is tried again after 5), `stopped` (with `chitra stop`; reads start no new one for 5 minutes, but `chitra sync` does), `removing` (the library is being removed) |
| `not_indexed` | About how many photos `--text` and `--like` can't find yet, because Chitra hasn't [looked at them](#getting-search-ready): an estimate, which is put right whenever it looks at photos. Only with these two, and not together with `--ocr` or `--person`: reading text and finding faces come later, and nothing says here how far they are. Missing until Chitra has next added photos to an index from before it kept this number |

Without `--json` there is a line about it on standard error, only when the answer may be old or lack photos.

New photos are found by date and place after the sync, and by album once the albums are read too, but not yet by `--text`, `--ocr` and `--person`: a sync
without the window downloads no thumbnails, and Chitra can't look at a photo without one. Open Chitra once: it downloads
them and looks at the photos, also [after you close it](icloud.md#after-you-close-the-window) for those whose thumbnails are here by then.

If iCloud refuses the saved sign-in, no command asks it again until you have opened Chitra and signed in.
`chitra sync --json` prints `{"outcome", "changed", "deleted", "synced_at"}` and, when something went wrong, `message`.
`outcome` is `synced`, `recent` (there was one in the last 5 minutes, so nothing was done), `running` (the timeout ran out)
or one of the reasons above.

The exit code is 0 on success, 1 when a command can't answer (no library yet, an unknown
id or album) and 2 for a mistake in the arguments. After an update that changes how the
library is stored, the first command, or `chitra mcp` as it starts, upgrades it as the window would, with a backup
in `~/.local/share/chitra/backups`. It does so only when nothing else uses the library: while a Chitra window from
before the update is open, or a sync or getting search ready (also a `chitra index` you started) from before the update still runs, it changes nothing
and says what is at work. Without a session bus (D-Bus), it can't tell whether a window is open, so it doesn't upgrade either. It works once that has finished, or once you have opened and closed the Chitra window.

### Keeping up on a schedule

Chitra never syncs on a schedule by itself. Where it is rarely opened but an agent or a script uses your
library, you can have your own scheduler run `chitra sync`. With systemd, put these two files in
`~/.config/systemd/user/`. In `ExecStart`, write the path that `command -v chitra` prints: `/usr/bin/chitra` for a
package, `%h/.local/bin/chitra` (`%h` is your home folder) for an install of your own.

```ini
# chitra-sync.service
[Unit]
Description=Bring the Chitra library up to date

[Service]
Type=oneshot
ExecStart=/usr/bin/chitra sync
Nice=19
IOSchedulingClass=idle
# Reading the albums and getting search ready go on after the command has ended; without this, systemd would end them too.
KillMode=process
```

```ini
# chitra-sync.timer
[Unit]
Description=Bring the Chitra library up to date every hour

[Timer]
OnCalendar=hourly
Persistent=true
RandomizedDelaySec=5min

[Install]
WantedBy=timers.target
```

Then `systemctl --user daemon-reload` and `systemctl --user enable --now chitra-sync.timer`.
`systemctl --user list-timers chitra-sync.timer` shows the next run, `journalctl --user -u chitra-sync` what the
last ones said, and `systemctl --user disable --now chitra-sync.timer` ends it. Remove the two files when you
remove Chitra.

- A run is what `chitra sync` is at any other time. The command ends when what changed in your photos is here. The
  albums may follow, and getting search ready may go on after it, like [after you close the window](icloud.md#after-you-close-the-window) and so not on
  a low battery, and ends by itself.
- It does nothing while syncing is paused, without a connection, or when iCloud wants you to sign in.
  systemd lists such a run as failed, and the next one tries again.
- As said above, the photos it brings are found by date, place and album, and by what they show only once you
  have opened Chitra.
- The timer runs while you are logged in. `loginctl enable-linger` has it run without a login too.

### Getting search ready

Chitra gets search ready by itself, and keeps it so as photos arrive: it looks at the photos
on this computer first, then downloads what it still needs from iCloud: thumbnails to find faces in (about 100 kB
each), then larger images to read text in (a few MB each). The first time, it also downloads the models and the
software, about 1.2 GB and with an NVIDIA graphics card up to 2.4 GB more. A notice above your photos says how
much, once; the details are in **Preferences → Search**. It needs
[uv](https://docs.astral.sh/uv/), which the Arch package and the installer bring. It does what
[`chitra index`](#search-by-what-a-photo-shows) does in a terminal.

- **The [iCloud menu](icloud.md#syncing-with-icloud) says how far it is** while it runs, about how long it still takes, and lets you **Stop Indexing**.
  What is done is kept, and the next time goes on from there. Closing Chitra doesn't stop it: it
  [goes on without the window](icloud.md#after-you-close-the-window) until it is done or the battery is low. After **Stop**, it
  goes on when you start Chitra the next time, or when you choose **Resume Indexing** there, in Search or in People.
- **It keeps out of the way.** It runs at the lowest priority. On battery it uses about two processor cores, or an NVIDIA
  graphics card at full speed, and it pauses below 20%: the next sync or start with the computer plugged in
  goes on. If something goes wrong, the iCloud menu, Search and People say what, and it
  isn't tried again before the next start unless you choose **Retry Indexing**.
- **It keeps to the [cache limit](settings.md#configuration).** Larger images downloaded for this are the first to go when the cache is
  full, before any photo you opened, and nothing is downloaded that would take the place of those. The iCloud menu and
  Search then say so, and the menu offers **Raise Cache Limit…**.
- **Decide how much it may do** in **Preferences → Search**: *Automatic*, *Downloaded photos only* (the models and
  software are still downloaded) or *Manual* (only when you start it).

With *Manual*, a search that needs it and People offer **Index Photos…** instead. A sheet says what is
downloaded and how much, and whether your graphics card is used; nothing starts before you choose **Start**.

- **Index More Photos…** appears where only a part of your library was indexed: in People, and in a search
  for a person or `"quoted words"` that found nothing. It looks at new photos, then downloads what
  is missing from iCloud: at most 5,000 thumbnails to find faces in (about 100 kB each), or 500 larger images to
  read text in (a few MB each). The sheet says how many this time and how many are left. While
  iCloud is offline, it only looks at the new photos on this computer.
- Photos that arrive later can't be found by what is in them until you run `chitra index`, or index more photos.

### Search by what a photo shows

`chitra index` looks at your photos once, on this computer, and writes down what each one
shows. Then `search` can find them by a description, or by likeness to another photo:

```console
$ chitra index
$ chitra search --text "a dog on a beach" --limit 10
$ chitra search --text "cherry blossoms" --place Japan --from 2023-01-01
$ chitra search --text "a dog catching a ball" --check
$ chitra search --like AbC123 --kind photo
```

It needs [uv](https://docs.astral.sh/uv/), which the Arch package and the installer bring. The first run
downloads the models (795 MB) and the software that runs it: 380 MB, and with an NVIDIA GPU
(a GTX 16 or RTX 20 series card or newer, with driver 580 or newer) another 2.4 GB. **Your photos and what you search for never leave
this computer**. The app does [the same by itself](#getting-search-ready) while it is open, unless you turn that off.

| Command | What it does |
|---|---|
| `chitra index` | Indexes the photos that aren't yet, newest first, drops hidden and deleted ones, then [reads text](#search-by-the-text-in-photos) and [finds faces](#search-by-who-is-in-photos). Run it again after new photos arrive. It ends when all is read; `--limit <n>` stops each step after that many, and reads photos that don't look like they hold text for two minutes at most. `--cpu` leaves the GPU alone |
| `chitra index --fetch` | The same, then downloads [screen-size images of photos with text](#search-by-the-text-in-photos), a few MB each, at most 500 in one run (`--fetch-limit <n>`, up to 5,000) |
| `chitra index --fetch-thumbnails` | The same, then downloads thumbnails for [faces](#search-by-who-is-in-photos) and sharper search embeddings, about 100 kB each (10,000 are about 1 GB), at most 5,000 in one run (`--fetch-limit <n>`, up to 100,000) |
| `chitra index status` | Shows how many are indexed and left, how many will be indexed again now that their thumbnail is here, how many had their text read, how many faces were found, how many wait for a larger image and which command gets it, and whether it would use the GPU or the CPU |

Chitra keeps a small preview of every photo on this computer, but a thumbnail only of those you
have scrolled past. A preview is enough to search by what a photo shows, but not to read text or find faces:
that is what the two `--fetch` options are for. Nothing is downloaded without them. Chitra may be open or closed: the
command uses the sign-in Chitra saved. If it can't download, it says why, and the index is still built. With both, the text comes first,
and `--fetch-limit` (then up to 5,000) counts for each separately. Run the command again for the next ones;
Ctrl+C keeps what was downloaded and read. A photo iCloud has no image of is reported as failed.

It works from the thumbnails Chitra has already downloaded, or else the previews. Small details are found better from a
thumbnail, so a photo indexed from its preview is indexed again once its thumbnail is here, also when
`--fetch-thumbnails` just downloaded it. A video counts as its still
picture. A desktop processor alone manages 4 to 6 photos a second, so 10,000 take 30 to 40
minutes, and an old laptop takes several times that; an RTX 4060 Ti does about 100 a second. Ctrl+C stops it and keeps what is done. The index
takes about 1.7 kB per photo.

- **Results are the best matches first**, each with a `score`, and all other filters work
  too. Every photo has some score, so the list doesn't end where the good matches do. Compare
  scores only within one search: a good `--text` match is around 0.1 to 0.15, and photos
  that look alike score far higher with `--like`. `--min-score <number>` cuts the list; there is
  none unless you give it. For `--text`, below about 0.09 is mostly noise, and a score above it
  is not proof of a match. Chitra's window shows only 0.09 and higher for a description, except
  with quoted text: then every photo holding the text is ranked by the description, none hidden.
- **Rare words count in the text of photos too.** When a photo's [text](#search-by-the-text-in-photos) has
  several words of the `--text` description that few other photos have, its `score` goes up, also above what the picture alone
  would get, and the JSON result includes a matching `ocr` snippet. A word of four letters or more may be the beginning of a longer one. Common words never
  count, nor does one word alone, nor any in an index of fewer than about 400 photos: use `--ocr` for those.
- **Near-duplicates come a little later** with `--text`: a photo moves down for each better one that looks alike
  and was taken within two minutes of it. Its `score` stays as it is, so the scores listed don't
  always go down. With `--like` the order is by score alone.
- **`--check` has a second model look at the first 20 photos** ranked by `--text` (never partial matches) and puts those it confirms first. It knows much
  better than the score whether a photo fits the description, but it makes mistakes too, so nothing is left out: the others follow in
  their usual order. A confirmed photo says `confirmed`, and the last line how many there are:
  `50 of 9120: 6 of 20 checked confirmed`. In the JSON each photo it looked at has `"confirmed": true` or `false`, and
  `confirmed_total` and `checked_total` count the confirmed ones and all it looked at, on all pages. It is always the same 20, also with `--offset`. A photo without an
  image on this computer can't be looked at, and has no `confirmed`. It takes a few seconds more, and needs an
  NVIDIA GPU and that model, which Chitra downloads when you turn on [**More accurate search**](search.md#best-matches) in Preferences. Without them, or while other programs use the GPU's memory, the command says so and fails.
- **`total` counts the photos ranked**: every indexed photo the filters allow, with at least
  `--min-score`, so with `--text` or `--like` it isn't a count of matches. For `--text` the JSON also reports
  `above_floor_total` (how many score at least 0.09, which is still no proof of a match).
  The filters come first, so a narrow one finds its best matches however low they rank in the whole library.
- **A place and the dates leave out photos you may want.** A photo without a location is in no place, and one saved from a
  message or exported from a camera may carry the day it was saved, not taken. So the first page of a `--text` search says
  what they left out, on standard error and in the JSON, with how many photos (`total`) and the score of the best
  (`best_score`). Only photos scoring at least 0.09 count, or `--min-score` if that is higher.
  - `no_location`, with `--place` or `--near`: photos without a location that match all the other filters, dates included.
    Put `--no-location` in place of the place to list them.
  - `without_place_and_dates`, with a place or dates, only when no result scores that much: what matches without them.
- `--like` leaves out the photo itself. Shared Albums aren't indexed. A photo hidden or
  deleted since the last `chitra index` is never listed.

With `--json`, a search with `--text`, `--like`, `--ocr` or `--person` says its `"order"`: `"content"` is best match
first (with `--ocr` alone the best text match, with `--person` alone the surest face), `"date"` is by date. With `--text`
or `--like` each photo has its `score`, and with `--check` the first 20 say whether they are `confirmed`;
`chitra index --json` prints one JSON object per line as it goes, with a `done` for every two minutes of reading the photos that don't look like they hold text. `chitra index` exits with
0 when done (also when `--fetch` could download nothing), 1 when it can't start, 130 when stopped, and otherwise with
[the worker's code](../arch/image-index.md#image-index-435-445).

### Search by the text in photos

`chitra index` also reads the text in your photos: screenshots, receipts, signs and documents, and the
words on a shirt or a shop front. So `search` can find them by it:

```console
$ chitra search --ocr "boarding gate"
$ chitra search --ocr '"green market" total' --from 2024-01-01
$ chitra search --ocr invoice --text "a photo of a printed letter" --json
$ chitra info AbC123 --ocr
```

- **Photos with all the words come first**, in any order and case, with or without accents. Each matches
  the start of a word (`invoice` finds "invoices"); words in double quotes must stand
  together exactly.
- **Partial matches follow**: photos that have the quoted words apart, then, for three different words or more, photos
  with all but one, as one may be hidden or misread. Each says `partial` before its text (`"partial": true` in the
  JSON), and the last line how many there are: `12 of 12: 9 exact, 3 partial`. In the JSON `total` counts both and
  `partial_total` the partial ones. With `"order": "date"` too the exact photos come first, then
  those of each kind of partial match, each by date.
- **Best text match first** (FTS5 `bm25()` relevance, ties newest first; `--oldest` for chronological order, or in the order of `--text`, `--like` or `--person`). All filters work.
  Each photo comes with the text around the match (`ocr` in the JSON), and `chitra info <id>
  --ocr` prints all of it (`ocr`, `ocr_state`, `ocr_read_from`).
- **Every photo is read**, once its thumbnail is on this computer. Screenshots and photos that look like they hold
  text come first, all others last, after the faces: that can take hours without a GPU, and everything else is ready before.
  Stop it when you like, the next run goes on from there. Small or faint words in an ordinary photo are often missed.
- **Small print needs the medium size.** Chitra reads the medium-sized image if you have opened
  the photo (or a cached original), and its thumbnail otherwise, where letters lower than about
  a hundredth of the picture blur. After you open more photos that look like they hold text, `chitra index` reads those again.
- **`chitra index --fetch` gets the medium sizes for you**: first for photos that seem to hold text but
  have only a small preview here, so none of it could be read, then for those read from a thumbnail, each
  newest first. They go into Chitra's cache like photos
  you open, so when the cache is full they push out the ones you opened longest ago.
- It reads Latin alphabets, Chinese and Japanese, but not Cyrillic, Korean, Arabic or Thai. In
  Chinese and Japanese, only the beginning of a run of text can be searched for.

An RTX 4060 Ti reads 5 to 10 photos with text a second, a processor alone about 2.

### Search by who is in photos

`chitra index` also finds the faces in your photos, so `search` can find the people you have
named in iCloud Photos:

```console
$ chitra people
$ chitra search --person "Ana Díaz"
$ chitra search --person "Ana Díaz" --text "at the beach" --from 2023-01-01
$ chitra people --photos
```

- **The name is one `chitra people` lists**, whole, in any case. Name someone in Apple Photos on your
  phone or Mac and let Chitra sync. They can be searched for once Chitra has looked at the pictures iCloud keeps of them,
  which it does [by itself](#getting-search-ready) after the sync, or with `chitra index`. If two people have the same
  name, you get both.
- **Photos with several people together**: give `--person` once for each.
- **Counts**: `chitra stats --by person` counts the photos of everyone with a name, so with `--album` or dates it says
  who was on a trip. A photo of two people counts for both; those with nobody found, or not looked at yet, are
  `(unknown)`. `--person` works with every `--by`: `chitra stats --by year --person "Ana Díaz"`. Both go by the usual
  0.46 below, without a `--min-score`.
- **Surest first**, or in the order of `--text` or `--like`, or with `--oldest` by date. All filters and
  `--ocr` work too. `person` in the JSON says how sure the face is: 1 was confirmed in Apple Photos; 0.65 or more got
  the name through faces very like it from the same months (or is as alike as that to a reference picture), which is
  rarely wrong; from 0.46 to 0.65 it only looks like a reference picture, which is where relatives and much younger
  faces are mistaken. `--min-score 0.65` with `--person` alone keeps the first two kinds.
- **It is a guess.** Chitra compares faces with the few reference pictures iCloud keeps, so this isn't the
  list Apple Photos shows. At the usual setting, on a family library, expect a few in a hundred matches to be
  someone who looks alike, relatives especially, and more to be faces too small to tell who it is.
  `--min-score 0.55` gives a shorter, surer list. When even someone's best match is doubtful, the search says so
  (`person_weak` in the JSON).
- **Pets** that iCloud Photos knows are listed by `chitra people` but can't be searched for.
- **Your corrections in Apple Photos count.** When you confirm who a face is, or say "Not Ana" and pick someone else,
  Chitra learns it at the next sync and names the faces again by itself. Each face is compared with the faces most
  like it in photos from the same months, and names spread from the faces you confirmed and from the reference
  pictures to the faces strongly alike; a face nothing reaches goes to whoever's reference pictures it is most like.
  This tells apart children who look alike at the same age far better: in a test on faces confirmed by hand, wrong
  names fell from about one in four to one in fifty. Correcting a few photos of someone in each period of their
  life helps most.
- **A face counts for one person only**, and a person is in a photo once. So naming the people who look alike makes
  both easier to tell apart. A `--min-score` below the usual 0.46 finds no more photos.
- **Some photos are missed**: faces turned away, someone much younger than in the reference pictures
  (children change fast), and faces smaller than about a twenty-fifth of the picture's longer side
  when only the thumbnail is on this computer. After you open more photos, `chitra index` looks at
  those again. Videos aren't looked at.
- **Photos with only a small preview here aren't looked at.** `chitra index --fetch-thumbnails` gets
  their thumbnails, newest first. When thumbnails fill their share of Chitra's cache, those of the oldest photos
  are removed; faces found in them stay in the index.
- **Faces stay on this computer**, in the index. Chitra doesn't group or name the faces of anyone else.

An RTX 4060 Ti looks at 230 to 300 thumbnails a second and about 50 medium-sized images, a processor
alone at about 25 and 10. The index takes about 0.4 kB more per face.

To remove the index, delete `index.db` (and `index.db-wal`, `index.db-shm`, `index.lock` if
they are there) and the `models` folder from `~/.local/share/chitra`. `uv cache clean`
removes the software, along with everything else uv has cached. A search and `chitra index
status` never download anything, so after that they fail until `chitra index` has installed the
software again.

### Export and show photos

`chitra export <id>... --to <dir>` copies photo files into a folder, which it creates if
needed. `-` reads the ids from standard input, one per line:

```console
$ chitra search --album Trip --json | jq -r '.assets[].id' | chitra export - --to ~/trip
```

**`export` hands your photo files to whoever runs it, including a script or an AI agent,
and never asks first.** Hidden and deleted photos, and those whose deletion waits for your
review, are never exported; their ids are reported as not found, like unknown ones.

| `--size` | What you get |
|---|---|
| `preview` | The grid's 192-pixel image |
| `thumb` | The thumbnail, about 480 pixels on its long side |
| `medium` | The image the viewer shows, with your edits |
| `original` | The file as it was taken, without your edits |

Without `--size` it is the best of `medium`, `thumb` and `preview` that is cached on this
computer. A video is a still picture in every size but `original`, which is the video
file. A Live Photo is always its still; the motion clip isn't exported. A photo for which
iCloud lists no original is reported as missing, never as another version in its place.

Files are named by capture time, local to the photo (`20240310-050000_IMG_0001.jpg`, or
`undated_...`). A name already taken gets `_2`, `_3` and so on; `--force` replaces the file
that is there instead.

What isn't cached is downloaded from iCloud, with progress on stderr; `--timeout <seconds>`
(default 300) gives up when no download has finished for that long. Chitra may be
open or closed: the command uses the sign-in Chitra saved, no window opens, and nothing keeps
running for it afterwards. You can open or close Chitra while a command is downloading. It never
asks you to sign in. When iCloud wants that, it says so, and you open Chitra on the computer that
has the library. Previews can't be downloaded: the app makes them from thumbnails.

Chitra can't sync or download if your library's folder (`~/.local/share/chitra`) is on a file system
without file locks or sockets, as some network drives are. Chitra then shows the photos it has
downloaded and says so in its iCloud menu, and `export`, `chitra index --fetch`, `--fetch-thumbnails` and the
[agent tools](#use-chitra-from-your-agent) use only what is already downloaded. Keep the library on a local disk.

`--json` prints `{"to", "exported": [{"id", "file", "size", "bytes"}], "missing": [{"id",
"reason"}], "not_found": [id]}`. The exit code is 3 when some or all photos are missing or
not found (any others were exported), 1 when nothing could be done (no library, a folder
that can't be created) and 2 for a mistake in the arguments. A folder is only left behind
when something was exported into it.

To make a photo your wallpaper in Omarchy, export it to a folder where it can stay, and set the file:

```console
$ file=$(chitra export AbC123 --to ~/Pictures/Wallpapers --size medium --json | jq -r '.exported[0].file')
$ omarchy theme bg set "$file"
```

`chitra show <id>` brings the Chitra window forward and opens that photo, starting Chitra
if it isn't running. `Esc` goes back to where you were. An unknown or hidden id is an
error (exit code 1).

### Add photos to iCloud

`chitra import <file or folder>...` adds photos and videos to your iCloud library, as if you
dropped them on the Chitra window. Chitra comes forward (it starts if it isn't running) and you
can press **Undo** there for five seconds. A folder, more than 50 files or a Shared Album asks
first. With `--album` they also go into that album, by title or id:

```console
$ chitra import ~/Pictures/export/*.jpg
$ chitra import beach.heic waves.mov --album "Goa 2026"
```

The command ends once Chitra has the files. It doesn't wait for the upload, which the iCloud
menu shows. If a file can't be read or there is no such album, nothing is added (exit code 1).

### Propose an album

`chitra propose album "<title>" <id>...` suggests a new album, for example from a script or
an AI agent. Chitra comes forward (it starts if it isn't running) and shows the title and the
photos; **nothing is written to iCloud until you press Create Album**. Cancel, `Esc` or
closing Chitra writes nothing. The command waits for your answer:

```console
$ chitra search --place Norway --json | jq -r '.assets[].id' | chitra propose album "Norway" - --json
{"added":42,"album_id":"…","outcome":"created","requested":42,"skipped":[],"title":"Norway"}
```

The sheet opens on the photos: the arrow keys and the wheel look through them, and `Tab`
reaches the buttons. A new album is the only thing that can be proposed; there is no command
that adds photos already in your library to an existing album, or that favorites, hides or deletes photos.

- At most 500 photos and a one-line title of at most 255 characters. `-` reads ids from standard input.
- Photos of your Personal Library and of the Shared Library can be added. Photos in a Shared
  Album and unknown, hidden or deleted ids are left out and reported.
  If none is left, nothing is shown.
- The newest photos of the Shared Library may not be ready to go into an album yet. Chitra adds
  them at a later sync; they are listed in `skipped` with the reason "will be added later, once
  iCloud is ready for it", and `reason` is `waiting` when nothing else went wrong.
- It needs iCloud writes turned on and a signed-in, online Chitra. If the connection fails
  while Chitra asks, the sheet closes and nothing is written.
- One proposal at a time: a second one is refused while the first is open.
- `--timeout <seconds>` stops waiting after that long, also while the album is being created.
  That, or stopping the command (`Ctrl+C`), doesn't stop Chitra: you can still answer the
  sheet, and an album you confirmed is still created.

`--json` prints `{"outcome", "title", "requested", "added", "skipped": [{"id", "reason"}]}`,
with `album_id` once the album exists, and `reason` (a code) and `message` when there is more
to say:

| `outcome` | Exit code | `reason` |
|---|---|---|
| `created` | 0 | `incomplete` when some photos weren't added, `unconfirmed` when iCloud didn't say whether some were (they may be in the album: check it before trying again), `waiting` when every photo sent that isn't in the album yet is added at a later sync (photos left out before sending are only in `skipped`); `skipped` lists them, each with its reason |
| `cancelled` | 3 | `closed` when Chitra quit before an answer |
| `unanswered` | 4 | — (`--timeout` ran out: the sheet is still open, or you pressed Create and the album is still being created; `added` and `skipped` aren't known yet) |
| `failed` | 1 | why iCloud didn't create it, or `interrupted` when Chitra ended while creating it: check whether the album exists |
| `unavailable` | 1 | `busy`, `writes_off`, `not_connected`, `no_photos`, `invalid`, `no_app`, `no_library` |

A mistake in the arguments exits with 2 and prints no JSON.

## Use Chitra from your agent

```console
$ chitra mcp --setup
```

This registers Chitra with Claude Code and Codex, whichever you have installed
(`chitra mcp --setup claude` or `codex` for one of them). **Connect AI agents** in the Chitra
menu does the same for both. Start a new agent session, then ask, for example:

- "Find my photos from Japan in 2019 and export the best 20 thumbnails to ~/japan."
- "Which camera did I use most last year?"
- "How many videos are in my Trip album, and when were they taken?"
- "Show me my latest favorite from Paris."
- "Make an album of the best photos from our Norway trip."

The agent can search and count photos, also by who is in them and where they were taken, list albums, read a photo's details, look at photos,
export files to a folder and open a photo in Chitra. It can also
[propose an album](#propose-an-album): Chitra shows you the title and the photos, and creates
nothing unless you confirm. It can't edit, delete, hide or upload anything.

- Searching and details answer from the catalog on this computer, and say [how current that
  is](#how-current-the-answers-are). Asking may start a sync with iCloud, also while Chitra is closed and you are away, at most
  one every 5 minutes; the `sync` tool waits for it. What the agent reads
  (file names, dates, albums, place names; coordinates if it asks) goes wherever the agent
  sends its conversation, which for a hosted model is that company.
- **`export` and `get` hand your photo files to the agent.** `export` copies them into a
  folder on this computer. `get` sends them through the connection itself, and shows the
  agent small pictures directly (see [below](#an-agent-on-another-computer)). A file that
  isn't cached is downloaded from iCloud first, whether Chitra is open or not, as with
  `chitra export`.
- **For an original over 50 MiB, `get` gives the agent a download link from iCloud.** The link
  appears in the agent's conversation. So does one for a smaller original, if you
  [lower that limit](#an-agent-on-another-computer). It works for about 15 minutes, for anyone who has it,
  and opens that one file only. Chitra can't make it end sooner.
- Hidden and deleted photos are never listed, exported or sent.
- The server uploads nothing and listens on no network port. `export` and `get` can download
  files from iCloud through Chitra's sync program, whether or not the app is open. While it is
  closed, that program only downloads and syncs, and ends when that is done. `show` and `propose_album`
  start or raise the app, which syncs as it always does.

`--setup` runs `claude mcp add` (for every project) or `codex mcp add`, and replaces an
existing `chitra` entry, so run it again if you move Chitra. `chitra mcp --setup --print`
only shows what it would run, and `chitra mcp --remove` undoes it
(`claude mcp remove --scope user chitra`, `codex mcp remove chitra`).

Notes and errors from a tool name its arguments (`no_location`), not the command's options (`--no-location`).

For a description, an agent can ask `search` to `check` the first 20 photos, [as `--check` does](#search-by-what-a-photo-shows). That takes a
few seconds the first time. The server then keeps the model loaded until no search has asked for it for 90 seconds, and the next ones take about a second more.

**For an agent that should only answer questions**, run the server as `chitra mcp --read-only`. It then
has no tool that acts: no `export`, `show` or `propose_album`, whatever the agent makes of the hints that
mark them. `sync` and `get` stay: they read from iCloud into the library and cache here, and `get` sends photos. `--setup`
doesn't take the option; add `"--read-only"` to the `args` below by hand.

For another agent, or by hand, run `chitra mcp` as a stdio server. Use the full path if
the agent doesn't find `chitra`:

```json
{"mcpServers":{"chitra":{"command":"chitra","args":["mcp"]}}}
```

```toml
# ~/.codex/config.toml
[mcp_servers.chitra]
command = "chitra"
args = ["mcp"]
```

### An agent on another computer

`export` writes into a folder, which only helps an agent that can read this computer's
files. An agent that can't (one in a container, or one on another computer that reaches
`chitra mcp` through a bridge such as `mcp-proxy`) asks for files with `get` instead:
"find my photos from the Lisbon trip and send me the originals". Chitra answers with a link
for each photo (`chitra://asset/<id>/<size>`, an MCP resource), and the agent's program
reads each link to receive the file, with its capture time in the name as `export` gives it.
The agent needs a program that supports MCP resources.

- The sizes are `export`'s, smallest first: `preview` (enough to tell photos apart), `thumb`
  (to look at what a photo shows), `medium` and `original`. For `preview` and `thumb` the first
  20 pictures of a request also come back as images the agent sees at once.
- A file larger than 50 MiB can't be sent, because each one travels as a single message.
  That is most videos as originals, and some RAW photos. If Chitra is signed in,
  the agent gets a link instead and downloads the file from iCloud itself, within about
  15 minutes; after that it asks `get` again. A large video isn't downloaded to your computer
  first. Without a link (the sign-in has expired, or the photo is in a Shared Album) the agent is
  told the size and why, and can ask for `medium`.
- Some agent programs accept less than 50 MiB in one message. A read above their limit fails
  on their side, often with an error that doesn't say why, and the agent has no link to fall
  back on. For such a program, start the server with a lower limit, in MiB from 1 to 50:
  `chitra mcp --max-read-mb 7`, or `CHITRA_MCP_MAX_READ_MB=7` in the server's environment.
  Files above it are then handled as files over 50 MiB are. A file grows by a third on its
  way, so set about 70% of what the program accepts: Hermes Agent refuses a response over
  10 MiB, which makes 7. The limit belongs to that one server, so an agent on this computer
  keeps 50 MiB.
- A link is read from Chitra's cache and never starts a download itself. If the file has
  left the cache since, the agent asks `get` again.
- Chitra doesn't have to be open on the computer that has the library, only signed in. When a
  file needs iCloud and the sign-in has expired, or iCloud asks for a code, the agent is told
  to have you open Chitra there. The bridge has to run as you and in your login session: a
  system service without one can't tell whether Chitra is open, and gets only what is cached.
  (A systemd *user* service is fine; it runs from your login until you log out, or always
  after `loginctl enable-linger`.)
- Chitra still opens no network port: the bridge does, and it is yours to secure.
  Whoever can reach it can read every photo `get` can, so keep it on a network you trust
  or put a sign-in in front of it.
- **After you update Chitra, restart the bridge.** It keeps running the `chitra mcp` it
  started, which is the old version until then. If the agent still shows the old tools,
  reload the Chitra server in the agent (turn it off and on again). Chitra gives its version
  and build when an agent connects and asks it to fetch the tools again, but not every bridge
  passes that on and not every agent acts on it.
