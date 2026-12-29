# Chitra user guide

Everything Chitra does, and how to set it up the way you like. To install it, see
[Installing Chitra](install.md).

- [Try it without signing in](#try-it-without-signing-in)
- [Browse your library](#browse-your-library)
- [Find photos](#find-photos)
- [View photos and videos](#view-photos-and-videos)
- [Get photos out](#get-photos-out)
- [Syncing with iCloud](#syncing-with-icloud)
- [Making changes in iCloud](#making-changes-in-icloud)
- [Look and language](#look-and-language)
- [Keyboard and mouse](#keyboard-and-mouse)
- [Configuration](#configuration)
- [Privacy and account security](#privacy-and-account-security)
- [Troubleshooting and feedback](#troubleshooting-and-feedback)

## Try it without signing in

Choose **Explore Sample Library** on the start screen, or run `chitra --demo`. It opens
a sample library of 51 CC0 photos, Live Photos and a video in a temporary folder, with
no Apple Account and no network. Nothing in it can be changed, and nothing is kept:
closing the window removes it, and **Sign in to iCloud** in its banner closes it and
opens Chitra's sign-in.

## Browse your library

- A date-grouped grid with **Years**, **Months**, **Days** and **All Photos** views
  (`1`–`4`). Resize tiles with `Ctrl`+wheel or a trackpad pinch; zooming out past the
  densest tiles steps into Months and Years.
- **Covers** that are worth showing: the pictures for years, months, days, places and map tiles are chosen by how good
  a cover they make, and cropped around the faces in them. Receipts, screenshots and blurry photos come last, and
  places prefer a photo that shows the place. A country has another cover than its states, if there is a good one. Mark a photo as a favorite to make it the likely cover. New photos are
  judged once they are indexed. Albums keep the cover they have in iCloud
- A timeline scrubber rail beside the grid, in two styles (`T`). Crowded years group
  into decades, and the rail scrolls when even the decades can't fit.
- Albums, folders, Shared Albums and iCloud Shared Library in the sidebar. On first
  sync, album and folder titles appear first, then their photos and memberships fill in.
  The order of the albums is at the end of the **My Albums** heading: Last Updated, Most
  Photos, Name (A–Z or Z–A) or Apple Order. Drag the sidebar’s divider to resize it, or
  `Tab` to the divider and use `Left`/`Right` (`Shift` for larger steps) and `Home`/`End`;
  double-click or press `0`/`Enter` on it to return to automatic sizing.
- The sidebar's **Media Types** and **Utilities** (Edited, Recently Deleted) are folded to
  one row each. A click, or `Enter` with the row focused, opens one in place and Chitra
  remembers it; the row of the view you are in shows even while its section is folded.
- With an iCloud Shared Library, show both libraries, only the Personal Library or only
  the Shared Library (the Library heading in the sidebar, or `Shift+L`). Every view,
  album and count follows the choice, and Chitra remembers it.
- The bar above the photos holds the view's title, the four views, the search field, and icons
  for photo info and, with [changes to iCloud](#making-changes-in-icloud) on, for adding photos.
  Select photos and it shows how many, with **Favorite**, **Copy**, **Export**, **Delete** and a button that clears the selection.
- Point at a photo and click the tick in its corner to select it. While photos are selected, a
  click on another one adds it, or takes it out; a double-click still opens it. In Days, point
  at a day's heading for **Select Day**, which becomes **Deselect Day** once the whole day is
  selected. `Esc` ends selecting.
- `Ctrl+Click` a photo to select it together with the one you clicked, opened or moved to before.
- Photos carry a badge only when there is something to say: a video's length, **LIVE** on a
  Live Photo, a heart on a favorite.
- The new-photos badge jumps to newly added photos. Seen markers clear when you leave
  the view or return to the window.

## Find photos

- **Search** with `/`, `Ctrl+F` or a click in the search field, which widens while you use it:
  type what you are looking for and press `Enter`.
  - Plain words describe the picture: `beach sunset` shows the photos that score as matches, best
    first, at most 200. In a small library nothing shows if nothing matches; in a large one some
    photos that only look alike still do. Several rare words that are in the text of a photo, such as
    the names on a receipt, bring it up too. Of several photos of the same moment that look alike,
    the best comes first and the others a little further down.
    The first description takes a second or so longer than those right after it: what reads it stays in
    memory (about 0.3 GB) until you haven't searched that way for 90 seconds, or close Chitra.
  - The name of someone you named in iCloud Photos finds photos of them. A first name is
    enough; if several people share it, photos of any of them count.
  - A year, a month and year or a full date keeps to those days: `2019`, `June 2021`, and so does a
    stretch of them: `sep 12 2025 to nov 8 2025`, `sep – nov 2025`.
  - A country, state or province where you took photos keeps to those from there: `Japan`, `Bavaria`.
    So does a city or town that photos are named after in **Info**: `Santa Cruz` finds exactly the photos
    Info names that way. Where a country or state has the same name, it is read first and the town is the
    other meaning, shown with where it is: `Tokyo, Japan`. These are the names on Chitra's map, which are in English. Chitra names a library's photos
    by town in the background after it opens and after each sync, so the towns of new photos come a little
    after the photos themselves.
    Below a town's photos, under a heading such as *Near Solvang*, come those taken within 25 km of its edge: the
    closest town first, and the newest first in each. The other chips count for them too. They aren't by date, so the
    timeline and **Go to Date** leave them out.
    A town that none of your photos is named after can still have some near it: `Buellton` is read as plain words, and
    *Near Buellton* is their other meaning, and a picture on the shelf as you type.
    A photo without a location (one a friend sent you, or from a camera without GPS) is in no place:
    with a description too, a line over the photos says how many of those match as well, and
    **Show** (a click, or `Tab` to it and `Enter`) lists them, with a *No location* chip in place of
    the places.
  - The title of one of your albums keeps to its photos (a Shared Album's doesn't: search covers your library).
  - `videos`, `screenshots`, `favorites` and the other **Media Types** keep to those, by their names in
    your language or in English.
  - A camera keeps to the photos it took: `iPhone 15 Pro`.
  - `"Quoted words"` find text in photos, such as signs and receipts. Use them to look for one exact
    word: without quotes, one alone doesn't count. With plain words too,
    none of those photos is left out for scoring low: the words only put them in order.

  While you type, the bar says how it is read, in the place of the count: *Will search: Person: Rose
  Carter, photos of “garden”, Place: Japan*. Names count when they are whole, in capitals or not, with
  accents or without. Where words can mean several things, that part is a button: click it for the next
  meaning, or reach it with `Shift`+`Tab` and press `Enter`. The last meaning is always the
  plain word. `Enter` in the field searches for what the bar says.

  While the field is in use, a shelf of pictures opens under the bar, and the photos move down for it:
  your recent searches of two chips or more (one for each search, as you last left it with photos found), the
  people you named (those in most photos first), places, years and **Dates…**. As many fit as the window is wide, and while you type only the names that start
  with the last word you typed are left. Towns come up only as you type, those your photos are named after before those with photos near them: with nothing typed the places are countries and states. A click adds the chip, in place of the words that found it, and searches at
  once, with the rest of what you typed, and the shelf stays for the next one. People and places keep their places whatever you choose; after someone,
  the people shown are those in photos with them. **Dates…** shows the
  months as pictures in one row across the years (the wheel scrolls it), with a timeline of the whole
  library under it: click a month for its days, or drag across pictures or along the timeline to choose
  a stretch, also over New Year (`Shift`+click extends it). Click a date chip to choose again, or reach it with
  `Shift`+`Tab` and press `Enter`. Remove a
  recent search with `Del` or its right-click menu. Typing while the keyboard is in the shelf goes on in the
  field.

  The open shelf means that what you type is searched for; with it closed, keys are the photos' shortcuts. `Enter`
  searches and goes to the photos. One `Esc`, wherever you are in the search, goes back to them too, and takes back
  what you typed and didn't search for; another `Esc` ends the search. `Tab` or `↓` goes from the field to the shelf
  and on to the photos, `Shift`+`Tab` or `↑` back. A click anywhere outside the bar and the shelf also closes it, and
  does what it does there; a double-click on a photo opens the photo the first click was on. Signing out and removing the library forgets your recent searches too.

  Names, dates and quoted words become chips, and everything has to match: `Anna 2019 snow`. Several
  people must all be in the photo; several places mean any of them. The bar says so: *and* between
  people, *or* between places.
  Remove one with its `×`, or press `Backspace` before the text to turn the last one back
  into words; a name or date turned back this way counts as a plain word until you turn it with `↓`.
  `Esc` ends the search and goes back to where you were. Descriptions, quoted
  words and people need Chitra to look at your photos first, on this computer. It does that
  [by itself](#getting-search-ready). Nothing you search for leaves this computer.
- **People** in the sidebar: everyone you named in iCloud Photos, with their picture and in how
  many photos Chitra finds them, most first. Move with the arrow keys; `Enter` or a click shows
  someone's photos, and `Esc` comes back to the same place.
  - The photos are [found by likeness](#search-by-who-is-in-photos), so a few may be someone else,
    and the numbers differ from Apple Photos. They need [search to be ready](#getting-search-ready); until then People
    shows names and pictures only.
  - The row appears once someone has a name. Name, merge or rename people in Apple Photos on
    your phone or Mac: Chitra changes nothing here. Pets are left out.
- **Go to a date** with `Ctrl+G`: type a year, a month or a day and land on the first
  photo from then.
- **Media Types** in the sidebar: Videos, Live Photos, Portraits, Panoramas, Time-lapse,
  Slo-mo, Bursts, Screenshots and Animated GIFs, as iCloud classifies them, plus
  Recently Added (the last 30 days) and Edited.
- **Places** (`P`): explore photo locations and search places on a bundled offline map.
  Results say which state and country a city is in, to tell places that share a name apart.
- **Recently Deleted**: see what is in iCloud's Recently Deleted, deleted here or on
  another device, with the days left where iCloud says. Restore them from an Apple
  device or iCloud.com.

## View photos and videos

- View HEIC images and zoom to full detail: mouse wheel or pinch to zoom, drag to pan,
  double-click to switch between fit and 100%.
- Play videos and Live Photos.
- The bar above a photo holds the way back, its place and date, and icons for favorite, copy,
  export, photo info and **More**, which opens the same menu as a right-click on
  the photo. The heart is there with [changes to iCloud](#making-changes-in-icloud) on.
- Inspect camera, exposure, location and file information (`I`, or the **i** above the photos).
- Play a fullscreen slideshow of the view, album or Places photos you're in with
  `Shift+S`, crossfading from one photo to the next. Chitra asks the desktop portal to
  keep the screen awake while it runs.

## Get photos out

- Copy photos (`Ctrl+C`), drag them into other apps or onto an album, or export them. With
  several photos selected, all of them go: a copy puts them on the clipboard as files. The bar
  above selected photos has the same actions.
- **Export…** (`Ctrl+S`, or right-click a photo, selection, or sidebar album) saves **JPEG**,
  **PNG**, **TIFF**, **PDF** (one multi-page PDF or one file per photo, fitted to the photo or
  Letter/A4) or **Original**, and lets you pick the size, the quality, and whether the files
  keep the photo’s metadata and location (they do unless you turn it off). Without location, the
  caption and comments inside the file are left out too, as they can hold coordinates.
- `Ctrl+Shift+S` exports unmodified originals, without edits made in Photos.
- **Open With…** (`Ctrl+O`) opens a photo or video in another app, downloading it first
  if needed. The app gets its own temporary copy of the original (as Export saves it,
  without edits made in Photos), so nothing it does changes your library. Chitra removes
  the copy a day after it was last changed: save edits you want to keep somewhere else.

## Syncing with iCloud

Chitra refreshes when its window gets focus or when you press `R`, never with
background polling ([your own timer](#keeping-up-on-a-schedule) can). The sidebar's iCloud menu offers **Sync Now** and
**Pause Sync**. `Shift+R` also pauses syncing, including
across restarts; photos you open still download. While an import of your library runs, a ring round
the cloud and a bar in the menu show how far it is. The menu says when Chitra last checked
iCloud, and if a sync couldn’t finish: the next one tries again, so nothing pops up over your
photos. Connection and sign-in problems show a prominent recovery action in the same menu.

### After you close the window

A sync that is still running, and photos still being added to iCloud, are finished after you close
Chitra. So is [getting search ready](#getting-search-ready), for the photos that are here by then, unless the
battery is [low](#getting-search-ready). Then nothing of it is left running. Opening Chitra meanwhile shows the progress and
restarts nothing. Whatever needs you waits until you open it: signing in, deletions held for you to confirm,
files added within the last seconds, which you could still undo, and photos that couldn't be put in their album,
which you can retry. While syncing is paused,
nothing goes on. New photos in iCloud are only looked for while Chitra is open, or when
[a command or an agent](#how-current-the-answers-are) asks about your library. Such a sync also finishes
what Chitra reads after the photos, such as the people and the faces you confirmed in Apple Photos, and then gets
the new photos ready for search, as after you close the window.

```console
$ chitra status
The Chitra window is closed. Work continues; `chitra stop` stops it.
  Syncing with iCloud (12000 of 48000)
  Uploading: 3 files left
  Indexing: finding faces (52000 of 61000)
Work continues after the window closes (icloud.work_after_close).
```

- `chitra status` shows what goes on and what waits for you. It starts nothing. `--json` prints
  `{"window", "working", "after_close", "sync": {"running", "phase", "done", "total", "pass":
  {"phase", "done", "total"}, "paused"}, "uploads": {"running", "left", "failed"},
  "posting", "index": {"running", "phase", "done", "total", "waiting_for"},
  "held_deletions", "waiting_for": ["sign_in", "deletions"]}`. `posting` is true while photos are posted to a Shared Album. `index` is about getting search ready without the window;
  while that is open, look in its iCloud menu. If photos wait although it isn't running, its `waiting_for` says for
  what: `sync` (indexing waits for the sync to end), `app` (the next start of Chitra), `battery` (it is low), `offline`, `room` (in the cache), `setting` (it may not
  download photos) or `downloads` (they didn't help lately).
- `chitra stop` ends the work, within a few seconds. The next start of Chitra goes on from there,
  except a post to a Shared Album: it ends, so check the album before posting the rest again.
  It leaves alone a sidecar that an open Chitra window is connected to: it then changes nothing, says so,
  and exits with 1.
- To have the work end with the window, turn off **Finish work after closing** in Preferences.

What went wrong meanwhile is in `~/.local/share/chitra/chitra-sync.log`, without your Apple ID or
other private details. For getting search ready it is `index-after-close.log` beside it, of the last time.

### In the background

The cloud stays still. A dot on it shows when Chitra works in the background, or when a sync has run for a few
seconds; most are done sooner. The menu says at what: syncing, adding photos,
[indexing](#getting-search-ready), or, after a sync, updating photo details and people. Indexing and the
rest can take hours: you can go on using Chitra, and **Sync Now** doesn't wait for them.

**Sign Out…** is in that menu too. Chitra asks what to do with the library on this
computer:

- **Keep it** (the default): you can go on browsing it offline, and so can anyone else who
  uses this computer account. Waiting uploads continue when you sign in again.
- **Remove it**: deletes the downloaded photos and videos, thumbnails, face pictures, the
  catalog and its backups, and cancels waiting uploads. Photos in iCloud, photos you exported, the original
  files you picked for upload and your settings are not touched. Signing in again downloads
  the library.

Copies you made with **Open With…** stay until a day after they were last changed, since
the other app may still be editing them.

If you kept the library, the menu offers **Remove Library from This Computer…** while you
are signed out. If Chitra closes before a removal is done, it finishes the next time it
starts.

Chitra caches thumbnails and downloads full-size media on demand. Automatic cache
limits adapt to disk space; adjust them in Preferences (`Ctrl+,`). When the cache is
full, the files unused for longest are removed; iCloud keeps every original. Cached photos
stay available offline.

Photos you delete in iCloud go from Chitra too. If one sync reports an unusually large
number (more than 500 photos and more than 5% of the library), Chitra keeps them and
asks you first: review them, remove them, or choose **Not Now** to decide later.

## Making changes in iCloud

Chitra can change your iCloud library, and every change syncs to your other devices.
To keep Chitra read-only, turn off **Allow changes to iCloud** in Preferences, or set
`writes = false` under `[icloud]` in [Configuration](#configuration). The switch takes
effect at the next start. With writes on, you can:

- **Favorite** or unfavorite photos and videos with `F` or the viewer's heart,
  including in Shared Libraries.
- **Delete**: move them to Recently Deleted (`Del`), after confirmation.
- With several photos selected, both act on all of them, up to 500 at a time. If some aren't
  favorites yet, Favorite adds those; if all are, it removes them. Delete asks first, with the
  number of photos. Chitra can't restore them yet: use Recently Deleted on iCloud.com or an Apple
  device, within 30 days.
- **Put photos in an album**: press `A`, or choose **Add to Album…** in a photo's menu. It works
  on the photo you're on or the selected ones, up to 500 at a time, also in search results.
  Type to narrow the albums down or press `↓`, then press `Enter`, or click an album. Photos that
  can't go into an album, such as those of a Shared Album or one still uploading, are left out,
  and the sheet says how many. iCloud isn't ready to put the newest photos of the Shared Library
  in an album until some hours after they're taken (an Apple device has to see them first). Chitra
  keeps those waiting and adds them at a later sync. The iCloud menu shows how many are waiting,
  and **Cancel Adding** there leaves them out.
- **Drag photos onto an album** in the sidebar: the selected photos if you drag one of them,
  otherwise just the one you drag (also the photo in the viewer). A closed folder opens when you
  hold over it. Originals that aren't on this computer don't need to download for it, and the
  same limit of 500 applies. Dropping them on a Shared Album you may post to asks first, as
  below.
- **Post to a Shared Album**: the same sheet lists the Shared Albums you may post to below your
  own. Choosing one asks first, as everyone in that album will see the photos. What is posted is
  the photo with its Photos edits at about screen size, or the video; a Live Photo goes as a still. The
  location saved in a photo goes with it. The sidebar's iCloud menu shows how far it is, and
  **Stop Posting** there ends it.
- **Remove photos from an album**: open the album and choose **Remove from Album** in a photo's menu, for
  the photo you're on or the selected ones, up to 500 at a time. They stay in your library. **Undo** in
  the message that follows, or `Ctrl+Z`, adds them again; in an album you sorted by hand they may
  end up in another place. `Del` in an album asks whether to delete the photos or only
  remove them from it.
- **Take back a post from a Shared Album**: the same menu item, or `Del`. Chitra asks first, as the photos go for
  everyone in the album and this can't be undone. You can remove what you posted, and anything in an
  album you own. Photos in your library stay.
- **Create an album**: choose **New Album…** in that sheet, or the **+** beside **My Albums**
  for an empty one, which opens once iCloud has made it.
- **Delete an album**: right-click it in the sidebar and choose **Delete Album…**. Chitra asks
  first. Its photos stay in your library, but the album is removed from all your devices, and
  this can't be undone. Folders and Shared Albums can't be deleted in Chitra.
- **Add photos and videos**: drop files or folders anywhere on the window, paste with
  `Ctrl+V`, or use the **+** above the photos (`Ctrl+Shift+I`).
- **Add files to a Shared Album** you may post to: drop them on it in the sidebar, or drop, paste
  or import them while it is open. Chitra asks first, then uploads them to your library, which
  keeps them at full quality, and posts each to the album once it is in iCloud, as above. The
  iCloud menu shows the posts going out.

New files go to the open album, otherwise the Library. To add them to a particular
album, drop on it in the sidebar or use its right-click menu (**Add Photos…**,
**Add Folder…**, **Paste into Album**). Dropping on **New Album**, which appears in the
sidebar while you drag, asks for a name and creates the album first.

Chitra can't rename an album yet: use Photos on an Apple device
or iCloud.com.

Added files appear at once at their capture date and upload one at a time. `Ctrl+Z`
takes a batch back within 5 seconds, and folders or more than 50 files ask first.
Progress and failed uploads (with Retry and Discard) are in the sidebar's iCloud menu,
and the queue survives restarts and lost connections.

Hiding is planned behind the same switch. See the [roadmap and scope](product.md) for
non-goals.

## Look and language

- Chitra follows the live Omarchy theme in light or dark mode, and your desktop's
  light/dark scheme and system locale on other Linux desktops.
- Menus and highlights move briefly, and not at all when your desktop's animations are off.
- Installed as the Arch package on Omarchy, its launcher icon follows the theme's
  colors and the Papercraft or Arcade icon set, like Omarchy's own apps.
- Translations are included for Arabic, Chinese (Simplified & Traditional), Danish,
  Dutch, English, French, German, Hindi, Italian, Japanese, Korean, Portuguese
  (Portugal & Brazil), Russian, and Spanish.

## Keyboard and mouse

Press `?` in the app to see every shortcut, grouped by what you are doing. Type to narrow the list
down, such as `select` or `video`; `Esc` clears what you typed, then closes the panel. Pinch on a trackpad or use `Ctrl`+wheel in the
gallery to resize tiles smoothly and cross between Days, Months, and Years. In the
viewer, use the mouse wheel or pinch to zoom, drag to pan, and double-click to switch
between fit and full detail.

| Shortcut | Action |
|---|---|
| `←` `→` `↑` `↓` / `H` `J` `K` `L` | Navigate photos; pan when a photo is zoomed |
| `PgUp` / `PgDn` / `Home` / `End` | Jump by page or to start/end of the grid |
| `g` `g` / `G` | Go to the top or the bottom of the grid (press `g` twice within a second, without moving in between) |
| `[` / `]` | Go to the month above or below the focused photo (`AltGr+8` / `AltGr+9` on a Danish keyboard) |
| Mouse wheel | Zoom a photo or the map at the cursor (in the viewer, drag pans while zoomed and double-click toggles fit and 100%) |
| `Ctrl`+wheel / trackpad pinch | Resize gallery tiles continuously (zooming out past the densest tiles steps into Months and Years) |
| `+` / `-` / `0` / `1` | Zoom gallery tiles, a photo, or the map: in, out, auto/fit, or 100% (`Ctrl++` / `Ctrl+=` / `Ctrl+-` / `Ctrl+0` also work in the gallery) |
| `1` / `2` / `3` / `4` | Switch Years / Months / Days / All Photos views (in grid) |
| `/` or `Ctrl+F` | [Search](#find-photos) your photos, or places when in Places |
| `↓` or `Tab` in the search field | Go to the suggestions under the bar, and from there to the photos |
| `←` `→`, `Enter`, `↑` in the shelf | Move between suggestions, choose one, go back to the field (typing goes on in the field) |
| `Del` in the shelf | Remove a recent search |
| `←` `→`, `Shift+←` `→`, `Enter` in Dates… | Move between months or days, stretch the chosen dates, choose one (a month shows its days) |
| `Ctrl+G` | Go to a date: type `2019`, `2019-07`, `Jul 2019`, `2019-07-14` or `14 July 2019` |
| `T` | Switch timeline rail style |
| `Enter` / `Space` | Open or close viewer; play/pause video |
| `Shift+Space` / press-and-hold | Play Live Photo motion clip in viewer |
| `←` `→` (while playing) / `,` `.` | Seek video (±5 s) or step frames |
| `M` | Mute or unmute video |
| `X` / `Shift+Click` / `Ctrl+Click` | Select several photos to favorite, add to an album, copy, export or delete together |
| Click the tick on a photo | Select or deselect it; while photos are selected, a click anywhere on a photo does |
| `Shift+X` | Select the whole day of the focused photo, or deselect it when all of it is selected |
| `Ctrl+A` | Select every photo in the view; `X` or `Ctrl+Click` takes one out again |
| `Ctrl+C` | Copy photo to clipboard (a video, or several selected photos, are copied as files) |
| `Ctrl+S` | Export photos as JPEG, PNG, TIFF, PDF, or Original (with quality, size, and EXIF/location privacy options) |
| `Ctrl+Shift+S` | Export unmodified originals (without edits made in Photos) |
| `Ctrl+O` | Open the current photo or video with another app |
| `F` | Favorite/unfavorite the current photo or video, or the selected ones (iCloud writes enabled) |
| `A` | Add the current photo or video to an album, or the selected ones (iCloud writes enabled) |
| `Del` / `Backspace` | Move the current photo or video to iCloud Recently Deleted after confirmation, or the selected ones (iCloud writes enabled). In an album it also offers to only remove them from it |
| `Ctrl+Shift+I` / drop files on the window | Add photos and videos to iCloud (iCloud writes enabled) |
| `Ctrl+V` | Add the copied photo or files to iCloud (iCloud writes enabled) |
| `Ctrl+Z` | Undo adding files, before they upload, or removing photos from an album, while its message shows |
| `Right-click` / `Menu` / `Shift+F10` | Open context menu on a photo in the gallery or viewer |
| `R` | Sync now |
| `Shift+R` | Pause or resume syncing (also in the sidebar's iCloud menu) |
| `P` | Open or close Places |
| `Alt+←` / `Alt+→`, mouse back/forward buttons | Go back or forward, as in a browser: to the photo you opened Places from, the grid position you jumped away from, the album you left |
| `I` | Show or hide photo info (hold to peek) |
| `S` | Show or hide the sidebar |
| `Shift+L` | Switch between both libraries, the Personal Library and the Shared Library (with an iCloud Shared Library) |
| `Shift+S` | Slideshow from the current photo, in the view's order (`Esc` ends, `←` `→` step, `Space` pauses) |
| `D` | Diagnostics and cache usage |
| `!` | Mark that something just felt wrong, while [recording](#recording-how-chitra-performs) is on |
| `Ctrl+,` | Preferences |
| `Esc` | Fit a zoomed photo, then close the viewer, clear selection, or end a search or leave People (in the search field or its suggestions: go back to the photos, and once more to end the search) |
| `?` | Show or hide the shortcuts |
| `Q` | Quit |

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
| `--place <name>` | Anywhere in a country, state or province (English names), or in a park, island, lake or coast; the photos named after a town, without those around it that the search field adds; or within `--radius` km (default 25) of a city. Repeat it for a photo in any of several places |
| `--near <lat>,<lon>` | Within `--radius` km of a point |
| `--no-location` | Only photos without a location, which `--place` and `--near` never find; not together with them |
| `--around <id>` | Only photos taken within `--window-minutes` before or after this photo (excludes it; closest in time first unless `--text`, `--like`, `--ocr`, `--person` or `--oldest` sets the order) |
| `--window-minutes <N>` | Minutes before and after `--around` (1 to 10,080; default 30) |
| `--library personal\|shared\|all` | One library, or both (the default, whatever the window shows) |

`search` covers your iCloud library; Shared Albums are searched only when you name one
with `--album`. `--oldest` turns the date order round, so photos without a date come first;
it can't be used with `--text` or `--like`, which rank by content. Photos still waiting to
upload are left out. Coordinates are printed only with `--with-gps`; the nearest place name, the state or province (`region`) and the
country are always shown. What iCloud doesn't know, such as the date of an undated photo,
is `null`. Add `--json` for one JSON
document:

```console
$ chitra search --camera "iphone 15" --favorite --limit 1 --json
{"assets":[{"captured":"2024-03-10T05:00:00+09:00","country":"France","favorite":true,"filename":"IMG_0001.HEIC","height":3024,"id":"AbC123","kind":["photo","live"],"place":"Paris","region":"Paris","source":"icloud","width":4032}],"limit":1,"offset":0,"total":12}
```

`--place` takes a country first, then a state (the largest of that name), then a city; but a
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
`country`, `state`, `town`, `place` for a city's circle, or the kind of feature), and `also`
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
them and looks at the photos, also [after you close it](#after-you-close-the-window) for those whose thumbnails are here by then.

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
  albums may follow, and getting search ready may go on after it, like [after you close the window](#after-you-close-the-window) and so not on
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
[uv](https://docs.astral.sh/uv/) (on Arch: `sudo pacman -S uv`). It does what
[`chitra index`](#search-by-what-a-photo-shows) does in a terminal.

- **The [iCloud menu](#syncing-with-icloud) says how far it is** while it runs, about how long it still takes, and lets you **Stop Indexing**.
  What is done is kept, and the next time goes on from there. Closing Chitra doesn't stop it: it
  [goes on without the window](#after-you-close-the-window) until it is done or the battery is low. After **Stop**, it
  goes on when you start Chitra the next time, or when you choose **Resume Indexing** there, in Search or in People.
- **It keeps out of the way.** It runs at the lowest priority. On battery it uses about two processor cores, or an NVIDIA
  graphics card at full speed, and it pauses below 20%: the next sync or start with the computer plugged in
  goes on. If something goes wrong, the iCloud menu, Search and People say what, and it
  isn't tried again before the next start unless you choose **Retry Indexing**.
- **It keeps to the [cache limit](#configuration).** Larger images downloaded for this are the first to go when the cache is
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
$ chitra search --like AbC123 --kind photo
```

It needs [uv](https://docs.astral.sh/uv/) (on Arch: `sudo pacman -S uv`). The first run
downloads the models (795 MB) and the software that runs it: 380 MB, and with an NVIDIA GPU
(driver 580 or newer) another 2.4 GB. **Your photos and what you search for never leave
this computer**. The app does [the same by itself](#getting-search-ready) while it is open, unless you turn that off.

| Command | What it does |
|---|---|
| `chitra index` | Indexes the photos that aren't yet, newest first, drops hidden and deleted ones, then [reads text](#search-by-the-text-in-photos) and [finds faces](#search-by-who-is-in-photos). Run it again after new photos arrive. `--limit <n>` stops each of the three after that many, `--cpu` leaves the GPU alone |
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
- **`total` counts the photos ranked**: every indexed photo the filters allow, with at least
  `--min-score`, and for `--text` the JSON also reports `above_floor_total` (how many score at least 0.09).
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

With `--json`, `search` adds `"order": "content"` and each photo's `score`;
`chitra index --json` prints one JSON object per line as it goes. `chitra index` exits with
0 when done (also when `--fetch` could download nothing), 1 when it can't start, 130 when stopped, and otherwise with
[the worker's code](arch/image-index.md#image-index-435-445).

### Search by the text in photos

`chitra index` also reads the text in screenshots, receipts, signs and documents, so `search`
can find them by it:

```console
$ chitra search --ocr "boarding gate"
$ chitra search --ocr '"green market" total' --from 2024-01-01
$ chitra search --ocr invoice --text "a photo of a printed letter" --json
$ chitra info AbC123 --ocr
```

- **All words must be there**, in any order and case, with or without accents. Each matches
  the start of a word (`invoice` finds "invoices"); words in double quotes must stand
  together exactly.
- **Best text match first** (FTS5 `bm25()` relevance, ties newest first; `--oldest` for chronological order, or in the order of `--text`, `--like` or `--person`). All filters work.
  Each photo comes with the text around the match (`ocr` in the JSON), and `chitra info <id>
  --ocr` prints all of it (`ocr`, `ocr_state`, `ocr_read_from`).
- **Not every photo is read**: only screenshots and photos that look like they hold text. A few
  words in the background of an ordinary photo are often missed.
- **Small print needs the medium size.** Chitra reads the medium-sized image if you have opened
  the photo (or a cached original), and its thumbnail otherwise, where letters lower than about
  a hundredth of the picture blur. After you open more photos, `chitra index` reads those again.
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
  `--ocr` work too. `person` in the JSON says how alike the face is, up to 1.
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

`chitra show <id>` brings the Chitra window forward and opens that photo, starting Chitra
if it isn't running. `Esc` goes back to where you were. An unknown or hidden id is an
error (exit code 1).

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
that adds to an existing album, or that favorites, hides or deletes photos.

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

## Configuration

Change settings in **Preferences** (`Ctrl+,`, or **Chitra ▾ → Preferences** in the
sidebar). The Chitra menu holds, in order: Preferences, Keyboard Shortcuts,
[Connect AI Agents](#use-chitra-from-your-agent), Diagnostics, About Chitra (with the
version beside it) and Quit.

Preferences is one page under three headings: **Library** (the cache limit, downloading
previews ahead of time and changes to iCloud), **Viewing** (the view Chitra opens in, muted videos,
the slideshow and dragging photos out) and **Search** (how search gets ready). The list on
the left jumps to a heading and follows as you scroll.

Settings live in `~/.config/chitra/config.toml` (or under `$XDG_CONFIG_HOME`), a TOML
file you can also edit by hand and keep with your dotfiles:

```toml
[cache]
limit_gb = 20
```

- **Precedence:** an environment variable wins over the file, and the file wins over
  the default. A setting an environment variable sets can't be changed in Preferences.
- **When changes apply:** the cache limit, the slideshow interval and how search gets ready apply as soon as
  you save; the other settings take effect at the next start.
- **Mistakes:** a setting Chitra can't use is listed in Diagnostics (`D`) and keeps its
  default. A file with a TOML syntax error isn't used until it's fixed, and the settings
  in force stay. iCloud writes fail safe: if Chitra can't read the file, or can't use
  its `writes` line, it reads writes as off.
- **Editing in Preferences** saves to the same file, changing only the line of the
  setting you changed and keeping your comments. The arrow beside a setting you have
  changed (**Reset to default**) removes its line from the file so the default applies again.
  **Open Config File** opens the file in your text editor, first creating it from
  `chitra config --print-defaults` if you don't have one yet; an existing file is never
  replaced.
- **Older versions:** settings from `settings.ini` move to `config.toml` on the first
  start.

`chitra config --print-defaults` prints a commented `config.toml` with every setting at
its default, what it does and its environment variable, then exits without opening the
window. Every setting in it is commented out, so you can save it as your `config.toml`
and uncomment only what you change: the rest keeps following Chitra's defaults.

| Setting | Environment variable | What it does |
|---|---|---|
| `[cache]` `limit_gb = 20` | | A fixed cache limit in GB instead of Auto. If the disk runs low, Chitra still uses less |
| `[cache]` `prepare_previews = false` | | Don't download small previews ahead of time. They make photos appear faster as you scroll |
| `[slideshow]` `interval_s = 10` | | Seconds each photo stays on screen in a slideshow (`Shift+S`): 5 by default, from 1 to 600 |
| `[icloud]` `writes = false` | `CHITRA_ICLOUD_WRITES=0` | Allow changes to iCloud: favoriting, moving photos to Recently Deleted, uploading photos and editing albums. On by default; `false` makes Chitra read-only |
| `[icloud]` `work_after_close = false` | `CHITRA_WORK_AFTER_CLOSE=0` | [Finish a running sync, uploads and getting search ready](#after-you-close-the-window) after the window closes. On by default |
| `[diagnostics]` `record = true` | `CHITRA_RECORD=1` | [Keep a record](#recording-how-chitra-performs) of what you do in Chitra and how fast it responds, on this computer only. Off by default. Applies at the next start |
| `[viewer]` `videos_start_muted = true` | `CHITRA_VIDEOS_START_MUTED=1` | Start videos and Live Photos muted. If you mute or unmute in the viewer (`M`), that choice lasts until you quit |
| `[grid]` `default_view = "months"` | `CHITRA_GRID_VIEW=months` | The grid view Chitra opens in: `years`, `months`, `days` (default) or `all`. Keys `1`-`4` switch views afterwards without changing it. Applies at the next start |
| `[drag]` `format = "jpeg"` | `CHITRA_DRAG_FORMAT=jpeg` | The file other apps get when you drag a photo out: `auto` (default: the original when browsers and chat apps accept it, that is JPEG, PNG, GIF or WebP, else a JPEG), `jpeg` (always iCloud's JPEG rendition, with edits; on rare occasions iCloud supplies a HEIC instead, which keeps its own name) or `original` (always the original file, without edits). Videos always go out as they are |
| `[search]` `index = "manual"` | `CHITRA_SEARCH_INDEX=manual` | How [search gets ready](#getting-search-ready): `auto` (default: by itself while Chitra is open, downloading the photos it needs for it from iCloud), `local` (by itself, without downloading photos) or `manual` (only when you start it) |
| | `CHITRA_MCP_MAX_READ_MB=7` | The largest file, in MiB, that `chitra mcp` sends an agent through its connection: 50 by default, from 1 to 50. `chitra mcp --max-read-mb 7` sets it for one server and wins. See [An agent on another computer](#an-agent-on-another-computer) |
| | `CHITRA_OFFLINE=1` | Start offline without launching `chitra-sync` |
| | `CHITRA_SYNC_BIN=/path/to/chitra-sync` | Override the path to the `chitra-sync` sidecar binary |

## Privacy and account security

Chitra has no telemetry and requires no Chitra account. Network requests go only to
Apple, through the `chitra-sync` sidecar, which uses Apple's private web services via
[pyicloud](https://github.com/timlaing/pyicloud). Apple can change or block them
without notice, so keep an independent backup of your photos.

The exception is [getting search ready](#getting-search-ready), which downloads the models from Hugging Face and
the software that runs them from PyPI. Nothing about you or your photos is sent to either.
**Preferences → Search → Manual** turns that off.

- Your password is sent only to Apple and is not saved to disk. The sync process can
  retain it in memory until it exits.
- Session cookies live in `~/.local/share/chitra/icloud-session`. Treat this directory
  like a password. Chitra restricts its permissions to your user. Your Apple ID is
  saved there too.
- Photos and metadata, including the names of people and the small face pictures iCloud keeps
  of them, are stored **unencrypted** in `~/.cache/chitra` and
  `~/.local/share/chitra`.
- [Recording how Chitra performs](#recording-how-chitra-performs), when you turn it on, keeps what you
  click, type and search for, with the names of photos and albums, in `~/.local/state/chitra/recording`.
  What you type as your password or a verification code is never kept. The record never leaves your computer
  unless you share it.
- Signing out removes the local session and saved Apple ID. It keeps the library for
  offline browsing unless you choose [Remove it](#syncing-with-icloud).

Report vulnerabilities privately using [SECURITY.md](../SECURITY.md). Before sharing
logs or screenshots, remove account identifiers, personal photos, filenames, album
names and locations. Never share session files.

## Troubleshooting and feedback

In the app, open **Diagnostics & Cache** (`D`) to inspect cache usage or copy redacted
diagnostics for a bug report.

Useful CLI commands:

- `chitra --version`: print the app version and build commit.
- `chitra --demo`: explore the sample library without signing in (nothing is kept).
- `chitra --help`: list CLI commands and probe options (see also
  [Search from the command line](#search-from-the-command-line) and
  [Export and show photos](#export-and-show-photos)).
- `chitra probe` (`--apple-id`, `--recheck`, `--samples`, `--json`): verify
  authentication, two-factor codes, and CloudKit Photos access in a terminal. Probe
  output can contain recent filenames; review it before sharing.

For questions, distro setup help, or early feedback, use
[GitHub Discussions](https://github.com/krthk/chitra/discussions). For bugs,
[open a bug report](https://github.com/krthk/chitra/issues/new/choose) with your
version, desktop environment, and steps to reproduce. Check existing issues first. Use
synthetic photos when possible.

### Recording how Chitra performs

To help find slow spots and bugs, Chitra can keep a record of how you use it and how fast it responds: what
you click and type, each wait for a photo, stutters while scrolling, messages it showed and its memory use. Turn on
**Record how Chitra performs** under **Diagnostics** in Preferences, or set `record = true` under `[diagnostics]`
in [Configuration](#configuration), and restart Chitra. The record stays in `~/.local/state/chitra/recording`
(`$XDG_STATE_HOME/chitra/recording` if you set `XDG_STATE_HOME`, or `$CHITRA_RECORD_DIR` if you set that);
nothing is sent anywhere. While recording is on, files older than 90 days are deleted each time Chitra starts.
Turning it off keeps what was recorded until you delete it. Quit Chitra first, then delete that folder (the one you
set, if you changed it) and what a crash may have left unsaved:
`rm -rf ~/.local/state/chitra/recording "${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/chitra"`.

The record covers sync too: how long each sync took, what iCloud was slow to answer or refused, photos it couldn't
read, and downloads that failed, also while sync and uploads go on after you close the window, and while search is
prepared after it closes. What sync records never includes your password, Apple ID or sign-in.

When something feels wrong, press `!`: the moment is marked, so whoever reads the record looks there first.
`python3 scripts/recording_report.py`, from a copy of Chitra's source, prints a summary of the record.
