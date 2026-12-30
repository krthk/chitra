# Browsing, finding, and exporting photos

Part of the [Chitra user guide](../guide.md).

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
  into decades, and the rail scrolls when even the decades can't fit. Press on a month and drag along the rail
  to go through the others.
- Albums, folders, Shared Albums and iCloud Shared Library in the sidebar. On first
  sync, album and folder titles appear first, then their photos and memberships fill in.
  The order of the albums is at the end of the **My Albums** heading: Last Updated, Most
  Photos, Name (A–Z or Z–A) or Apple Order. Drag the sidebar’s divider to resize it, or
  `Tab` to the divider and use `Left`/`Right` (`Shift` for larger steps) and `Home`/`End`;
  double-click or press `0`/`Enter` on it to return to automatic sizing.
  In a window too narrow for the sidebar, the photos and the Info panel, opening the panel
  hides the sidebar, and `S` swaps them back.
- The sidebar's **Media Types** and **Utilities** (Edited, Recently Deleted) are folded to
  one row each. A click, or `Enter` with the row focused, opens one in place and Chitra
  remembers it; the row of the view you are in shows even while its section is folded.
- With an iCloud Shared Library, show both libraries, only the Personal Library or only
  the Shared Library (the Library heading in the sidebar, or `Shift+L`). Every view,
  album and count follows the choice, and Chitra remembers it.
- The bar above the photos holds the view's title, the four views, the search field, and icons
  for photo info and, with [changes to iCloud](icloud.md#making-changes-in-icloud) on, for adding photos.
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
    So does a continent, a part of one, or a nation in a country: `Europe`, `Southeast Asia`, `England`.
    So does a city or town that photos are named after in **Info**: `Santa Cruz` finds exactly the photos
    Info names that way. Where a country or state has the same name, it is read first and the town is the
    other meaning, shown with where it is: `Tokyo, Japan`. These are the names on Chitra's map, which are in English. Chitra names a library's photos
    by town in the background after it opens and after each sync, so the towns of new photos come a little
    after the photos themselves.
    Below a town's photos, under a heading such as *Near Solvang*, come those taken within 25 km of its edge: the
    closest town first, and the newest first in each. The other chips count for them too. They aren't by date, so
    **Go to Date** leaves them out, and the timeline ends in a stop of their own, **Nearby**, below the oldest year.
    A town that none of your photos is named after can still have some near it: `Buellton` is read as plain words, and
    *Near Buellton* is their other meaning, and a picture on the shelf as you type.
    A photo without a location (one a friend sent you, or from a camera without GPS) is in no place:
    with a description too, a line over the photos says how many of those match as well, and
    **Show** (a click, or `Tab` to it and `Enter`) lists them, with a *No location* chip in place of
    the places.
    A country, a continent or other group, or a major city that none of your photos is in is no chip, and its name
    describes the picture like any words. When it is all of the description, or follows a word such as *in*
    (`beach in Zurich`), a line over the photos says *No photos with a location in Zürich*, and that these may
    look like it. It takes the place of the other lines there.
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
  your recent searches, the
  people you named (those in most photos first), places, years and **Dates…**. As many fit as the window is wide, and while you type only the names that start
  with the last word you typed are left. Towns come up only as you type, those your photos are named after before those with photos near them: with nothing typed the places are countries and states. Continents and the like also come up as you type. When what you type begins no name, the closest names are offered (`solvng` offers *Solvang*). A click adds the chip, in place of the words that found it, and searches at
  once, with the rest of what you typed, and the shelf stays for the next one. People and places keep their places whatever you choose; after someone,
  the people shown are those in photos with them. **Dates…** shows the
  months as pictures in one row across the years (the wheel scrolls it), with a timeline of the whole
  library under it: click a month for its days, or drag across pictures or along the timeline to choose
  a stretch, also over New Year (`Shift`+click extends it). Click a date chip to choose again, or reach it with
  `Shift`+`Tab` and press `Enter`.

  Every search that found photos is a recent search: a person, a place or a description is enough. One that only
  narrows the one before (you add a person, or more words) takes its place; another place beside one finds more, so both stay. The last 12 show, newest first, over results
  too, without the one shown, and while you type only those with a word that starts with your last one. A pick brings
  back all of that search, and the tiles stay where they are until the shelf next opens. Remove a
  recent search with `Del` or its right-click menu. Typing while the keyboard is in the shelf goes on in the
  field.

  The open shelf means that what you type is searched for; with it closed, keys are the photos' shortcuts, and
  the current photo has a ring. `Enter` searches and goes to the photos; when none match, you are back in the field to
  try other words. One `Esc`, wherever you are in the search, goes back to the photos too, and takes back
  what you typed and didn't search for; another `Esc` ends the search. `Tab` or `↓` goes from the field to the shelf
  and on to the photos, `Shift`+`Tab` or `↑` back. A click anywhere outside the bar and the shelf also closes it, and
  does what it does there; a double-click on a photo opens the photo the first click was on. Signing out and removing the library forgets your recent searches too.

  When a search takes longer than a moment, the photos from before it dim and the bar says *Searching…*. Until its photos
  are there you can scroll, but clicks and shortcuts don't act on the old ones. `Esc` over the photos stops it: a search you
  were refining comes back as it was.

  Names, dates and quoted words become chips, and everything has to match: `Anna 2019 snow`. Several
  people must all be in the photo; several places mean any of them. The bar says so: *and* between
  people, *or* between places.
  Over results, `/` and `Ctrl+F` select all of the search, as in a browser's address bar: type another, or press
  `Backspace` to empty the field (`Esc` brings the search back). To add to it instead, press `End` or click in the
  field first, or choose from the shelf.
  Remove a chip with its `×`, or press `Backspace` before the text to turn the last one back
  into words; a name or date turned back this way counts as a plain word until you turn it
  back where the bar says how it is read: click it, or reach it with `Shift`+`Tab` and press `Enter`.
  `Esc` ends the search and goes back to where you were. Descriptions, quoted
  words and people need Chitra to look at your photos first, on this computer. It does that
  [by itself](cli.md#getting-search-ready). Nothing you search for leaves this computer.
- **People** in the sidebar: everyone you named in iCloud Photos, with their picture and in how
  many photos Chitra finds them, most first. Move with the arrow keys; `Enter` or a click shows
  someone's photos, and `Esc` comes back to the same place.
  - The photos are [found by likeness](cli.md#search-by-who-is-in-photos), so a few may be someone else,
    and the numbers differ from Apple Photos. They need [search to be ready](cli.md#getting-search-ready); until then People
    shows names and pictures only.
  - The row appears once someone has a name. Name, merge or rename people in Apple Photos on
    your phone or Mac: Chitra changes nothing here. Pets are left out.
- **Go to a date** with `Ctrl+G`: type a year, a month or a day and land on the first
  photo from then.
- **Media Types** in the sidebar: Videos, Live Photos, Portraits, Panoramas, Time-lapse,
  Slo-mo, Bursts, Screenshots and Animated GIFs, as iCloud classifies them, plus
  Recently Added (the last 30 days) and Edited.
- **Places** (`P`): explore photo locations and search places on a bundled offline map. Accents don’t matter (`zurich` finds *Zürich*), places where you have photos come first among those of the same name, and a small typo still finds the closest names. A place you search for is marked with its name.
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
  the photo. The heart is there with [changes to iCloud](icloud.md#making-changes-in-icloud) on.
- Inspect camera, exposure, location and file information (`I`, or the **i** above the photos).
- Play a fullscreen slideshow of the view, album or Places photos you're in with
  `Shift+S`, crossfading from one photo to the next. Chitra asks the desktop portal to
  keep the screen awake while it runs.

## Get photos out

- Copy photos (`Ctrl+C`), drag them into other apps or onto an album, or export them. With
  several photos selected, all of them go: a copy puts them on the clipboard as files. The bar
  above selected photos has the same actions.
- Other apps get the photo as you see it, in a format they accept. Copying one photo puts its
  picture on the clipboard, and its file for pasting into a file manager. Dragging, or copying
  several, gives files: a JPEG with your edits for HEIC, RAW and edited photos, and the original
  for other JPEG, PNG, GIF and WebP photos. Use Export for another format.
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

## Look and language

- Chitra follows the live Omarchy theme in light or dark mode, and your desktop's
  light/dark scheme and system locale on other Linux desktops.
- Menus and highlights move briefly, and not at all when your desktop's animations are off.
- Installed as the Arch package on Omarchy, its launcher icon follows the theme's
  colors and the Papercraft or Arcade icon set, like Omarchy's own apps.
- Translations are included for Arabic, Chinese (Simplified & Traditional), Danish,
  Dutch, English, French, German, Hindi, Italian, Japanese, Korean, Portuguese
  (Portugal & Brazil), Russian, and Spanish.
