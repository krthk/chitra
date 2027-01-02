# Searching your photos

Part of the [Chitra user guide](../guide.md).

Press `/` or `Ctrl+F`, or click the search field. Type what you are looking for and press `Enter`.

![Photos of canals and harbors, found by searching for “boats on a canal”](../screenshot-search.png)

Descriptions, quoted words and people need Chitra to index your photos first. It does that
[by itself](cli.md#getting-search-ready), on this computer. Places, dates, albums, media
types, cameras and file names work without it. Nothing you search for leaves this computer.

## What you can type

| Type | To find |
|---|---|
| `beach sunset` | Photos that show it, best match first, at most 200 |
| `Anna` | Photos of someone you named in Apple Photos. A first name is enough; if several people share it, photos of any of them count |
| `Japan`, `Bavaria`, `Europe`, `Santa Cruz` | Photos taken in a country, state, continent, city or town ([more about places](#places)) |
| `2019`, `June 2021`, `sep 12 2025 to nov 8 2025`, `sep – nov 2025` | Photos from those days |
| `yesterday`, `last week`, `this month`, `last year` | Photos from those days. Also `today`, `this week`, `last month` and `this year`, in your language or in English |
| `"green market"` | Photos with those words in them, such as signs, receipts, screenshots and the print on a shirt |
| `videos`, `screenshots`, `favorites` | Those **Media Types**, by their names in your language or in English |
| `iPhone 15 Pro` | Photos taken with that camera |
| `IMG_1234`, `sunset.jpg` | Photos with that file name, with or without its ending. Several names find photos with any of them |
| The title of an album | Photos in that album. Shared Albums aren't searched |

Put them together to narrow a search: `Anna 2019 snow`. Everything has to match, except that several
places or file names mean any of them. Several people must all be in the photo.

**Descriptions are a best guess.** A large library may show some photos that only look alike, and a small one
shows nothing if nothing matches. When several photos of one moment look alike, the best comes first and
the others a little further down. Several rare words from the text of a photo, such as the names on a receipt,
find it without quotes too; a single word needs them. With quoted words and a description together, the
description only sets the order.

**Quoted words find photos with exactly those words** first. Under **Partial matches** come the photos that have them
apart and, for three words or more, those with all but one, as one may be hidden or hard to read. The timeline has a
stop for them, **Partial**, unless no photo has exactly those words: then there is no timeline.

**People are found by likeness,** so a few photos may show someone else.
[How that works](cli.md#search-by-who-is-in-photos)

The part of Chitra that reads a description uses about 0.3 GB of memory until you haven't searched that way for 90 seconds.

## Best matches

With an NVIDIA graphics card, Chitra can look at the first 20 photos a description finds once more, with a second model that is much
better at telling whether a photo shows what you typed. Turn on **More accurate search** in **Preferences → Search**. It is off at first, and shows only
on a computer with a graphics card that can do it, once your photos are indexed.

- **Best matches** are the photos it confirms. **More matches** are all the others, in their usual order. It makes
  mistakes too, so nothing is left out.
- ***No clear match. These photos come closest.*** means that it confirmed none. Chances are that you have no such photo.

**What it needs:** a GTX 16 or RTX 20 series card or newer, with driver 580 or newer and about 4.5 GB of graphics memory. Without them
Preferences doesn't have the setting, unless it is on already: then it says what is missing. Chitra downloads 4.3 GB and keeps 2.3 GB of it, in the background; the line under the switch
shows how far it is. A later Chitra may need to download it again. If you close Chitra meanwhile, it goes on the next time you open it, but not
while the battery is low. If something goes wrong the line says what, and **Retry** goes on with what is there. If you haven't
[indexed with the graphics card](cli.md#search-by-what-a-photo-shows) before, the software for that is another 2.4 GB.

**What it uses:** until 90 seconds after the last search it holds about 2.3 GB of graphics memory and 1.4 GB of memory. Your photos and what you
search for never leave this computer.

Turning it off in Preferences deletes the download. Turning it off [in `config.toml`](settings.md#configuration) keeps it.

## How Chitra reads your words

While you type, the bar says how your words are read: *Will search: Person: Rose Carter, photos of “garden”,
Place: Japan*. Names count when they are whole. Capitals and accents don't matter.

Where a word can mean several things, that part is a button. Click it for the next meaning, or reach it with
`Shift`+`Tab` and press `Enter`. The last meaning is always the plain word.

A file name is recognized by its shape: a word with an ending like `.jpg`, or one that looks like a camera's or an app's,
such as `IMG_1234` or `DSC01234`. If yours isn't, add its ending. Put a name
with spaces in quotes, with its ending: `"Screenshot 2015.png"`.

After you search, names, dates and quoted words become chips. Remove one with its `×`, or press `Backspace` before
the text to turn the last one back into words. It then counts as a plain word until you change that in the bar.

## Searching again

Over results, `/` and `Ctrl+F` select the whole search, as in a browser's address bar. Type another one to replace it,
or press `Backspace` to empty the field; `Esc` brings the search back. To add to the search instead, press `End` or
click in the field first, or choose from the suggestions.

## Suggestions

While the field is in use, a shelf of pictures opens under it: your recent searches, the people you named,
places, years and **Dates…**. A click adds one to your search, and the shelf stays open for the next.

![People, places and years to choose from, under the search field](../screenshot-shelf.png)

- **As you type,** the shelf keeps the names that start with your last word. Towns and continents appear only
  then. If nothing starts that way, it offers the closest names: `solvng` finds *Solvang*.
- **After you choose someone,** the people shown are those in photos with them.
- **Dates…** shows the months as pictures, over a timeline of your library. Click a month for its days, or drag across
  pictures or along the timeline to choose a stretch. `Shift`+click extends it. Click a date chip to choose again.
- **Recent searches** are the last 12 that found photos. Choosing one brings back the whole search. Remove one with
  `Del` or its right-click menu. Signing out and removing the library forgets them all.

## Places

- **Countries, states, continents** and parts of them work by name: `Japan`, `Southeast Asia`, `England`. The names are
  in English, as on Chitra's map. If a country or state shares its name with a town, it comes first, and the
  town is the other meaning.
- **A city or town** finds the photos that **Info** names after it. Below them, under a heading such as *Near Solvang*,
  come those taken within 25 km of its edge, closest town first. The timeline has a stop for them, **Nearby**, below
  the oldest year. **Go to Date** leaves them out. A town with no photos of its own can still have some near it.
- **New photos** get their town a little after they arrive, as Chitra names them in the background.
- **Photos without a location** are in no place. If you also typed a description, a line over the photos says how many of
  those match too, and **Show** lists them.
- **A place where you have no photos** is read as part of the description. A line over the photos then says
  *No photos with a location in Zürich*.

## Moving around with the keyboard

| Key | What it does |
|---|---|
| `Enter` | Searches and goes to the photos. If none match, you stay in the field |
| `Tab` or `↓` | From the field to the shelf, then to the photos |
| `Shift`+`Tab` or `↑` | Back again |
| `Esc` | Goes back to the photos and drops what you hadn't searched for. A second `Esc` ends the search |

Typing while you are in the shelf goes on in the field. When the shelf is closed, keys are the photos'
[shortcuts](shortcuts.md#keyboard-and-mouse) again.

If a search takes longer than a moment, the photos dim and the bar says *Searching…*. You can scroll meanwhile, and
`Esc` stops it.

You can also [search from the command line](cli.md#search-from-the-command-line), or
[let an AI agent do it](cli.md#use-chitra-from-your-agent).
