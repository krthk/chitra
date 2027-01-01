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
  densest tiles steps into Months and Years, and zooming back in returns to the photo you left.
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
  Live Photo, the number of photos on a burst, a heart on a favorite.
- A **burst** is one tile with its top photo. Move the mouse across it, or press `,` and `.` on it, to
  flip through its frames; a frame that isn't downloaded yet shows once you stay on it. Open it, and the frame
  on show opens, with [all of them under it](#view-photos-and-videos). Frames you picked in Apple Photos, and
  favorites, have tiles of their own.
- The new-photos badge jumps to newly added photos. Seen markers clear when you leave
  the view or return to the window.

## Find photos

- **Search** with `/`, `Ctrl+F` or a click in the search field: describe a photo, or type a person, a place, a date,
  a camera or the words in it. [Searching your photos](search.md) has the details.
- **Find Similar Photos** in the right-click menu of a photo or video, and under **More** in the viewer: those that
  look most like it, best first, at most 200. It opens as a search with a *Similar to this photo* chip, so you can add
  people, places and dates to it. Plain words put photos in an order of their own and take the chip's place. Go back
  (`Alt`+`Left`) for the photo you came from. It is there once Chitra has begun to index your photos, but not in Shared
  Albums or Recently Deleted. These searches aren't kept as recent ones.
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
  Recently Added (the last 30 days) and Edited. **Bursts** has one tile for each burst, with all its
  frames in it. Elsewhere your favorites and the frames you picked have tiles of their own too, and albums show every frame.
- **Places** (`P`): explore photo locations and search places on a bundled offline map. Accents don’t matter (`zurich` finds *Zürich*), places where you have photos come first among those of the same name, and a small typo still finds the closest names. A place you search for is marked with its name.
  Results say which state and country a city is in, to tell places that share a name apart.
- **Recently Deleted**: see what is in iCloud's Recently Deleted, deleted here or on
  another device, with the days left where iCloud says. Restore them from an Apple
  device or iCloud.com.

## View photos and videos

- View HEIC images and zoom to full detail: mouse wheel or pinch to zoom, drag to pan,
  double-click to switch between fit and 100%.
- Play videos, Live Photos and animated GIFs. A GIF moves once its original is downloaded, which starts when you open it.
- A burst has its frames in a row under the photo. Click one, or step with `,` and `.`; the arrow keys go to
  the next photo as ever. What you do, such as favorite, export or delete, is done to the frame on show.
- The bar above a photo holds the way back, its place and date, and icons for favorite, copy,
  export, photo info and **More**, which opens the same menu as a right-click on
  the photo, with [**Find Similar Photos**](#find-photos). The heart is there with [changes to iCloud](icloud.md#making-changes-in-icloud) on.
- See what is known about a photo in the Info panel (`I`, or the **i** above the photos):
  - Where and when it was taken, and for a photo of a Shared Library who added it. In a library synced before Chitra
    could show that, the names come in over the next syncs.
  - **People** Chitra found in it, once photos are indexed. Point at a name to see whose face it is; click it
    for all photos of that person, or **Together** for those with everyone in this one. People in videos aren't shown.
  - **Albums** it is in; click one to open it.
  - **Place**: a map with the direction the camera looked in, the other photos from there that day, and the other years you
    were there.
  - **Camera** and exposure, and under **Details** the file's size, format and dates.
  - **Text** in the photo, to select and copy, with buttons for the web and email addresses in it.

  With several photos selected, it sums up their dates and places, and for up to 10,000 photos the most common people,
  albums and cameras.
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
