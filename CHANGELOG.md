# Changelog

The main changes in each release. The [releases page](https://github.com/krthk/chitra/releases)
lists every pull request.

## [Unreleased]

## [0.3.0] - 2026-12-30

### Added
- Search by what a photo shows, the text in it, and who is in it, on this computer. Combine it with places,
  dates, albums, media types and cameras.
- A shelf of people, places, dates and recent searches under the search field.
- People: everyone named in Apple Photos, with their photos.
- `chitra search`, `info`, `albums`, `people`, `stats`, `export`, `show` and `sync` on the command line, and
  `chitra mcp` for AI agents. An agent can propose an album for you to confirm.
- Albums: create and delete them, add and remove library photos, and drag photos onto one in the sidebar.
- Shared Albums: post photos and files to them, and take a post back.
- Find Similar Photos, in a photo's menu.
- Info shows the people and text in a photo, its albums, and who added a Shared Library photo.
  People and albums lead to more photos.
- Export as JPEG, PNG, TIFF or PDF, with size, quality and location options.
- Towns down to about 500 people on the map, and search without accents or despite a typo.
- Better covers for years, months, days and places.

### Changed
- A running sync, uploads and indexing finish after the window closes. Then nothing keeps running.
- `/` over the results of a search starts a new one.
- The Arch package installs `uv`, so search works without setup.
- A simpler top bar, sidebar and Preferences, and shorter text throughout.
- Controls, sheets, menus and side panels fit large monitors and narrow windows.
- Photos stretch while you resize the window and fade into their new columns, without flashing.

### Fixed
- Favorites, deletions and album changes are finished when you close the window right after them.
- Logging out, updating and `Ctrl+C` quit Chitra in order.
- A mistyped command says so instead of opening the window.

## [0.2.0] - 2026-12-20

### Added
- Delete photos, add them by drop, paste or import, and see Recently Deleted. Changes to iCloud are on by default.
- Media Types, Recently Added and Edited in the sidebar, and a switch between the Personal and Shared Library.
- Slideshow, Go to Date, smooth grid zoom, Open With…, Preferences, `config.toml` and a sample library
  (`chitra --demo`).
- Large deletions from iCloud wait for you to confirm them.
- 14 more languages.

## [0.1.0] - 2026-12-14

### Added
- Native C++17 / Qt 6 Quick desktop client for iCloud Photos with an out-of-process Python sidecar (`chitra-sync`).
- Chronological grid with Years, Months, Days, and All Photos views, timeline scrubber rail, new-photos badge, albums, folders, Shared Albums, and Shared Library support.
- Full-screen viewer with smooth zoom/pan, tiled HEIC region decoding (`libheif`), video streaming, Live Photo playback, and EXIF info drawer.
- Offline Places map bundled with Natural Earth + GeoNames (`world.cbm`), offline place search, and reverse geocoding.
- Keyboard-first navigation, browser-style back/forward history, multi-select batch export, clipboard copy, drag-out staging, and iCloud favoriting behind the `icloud.writes` switch.
- Two-tier disk cache with automatic disk-aware sizing, offline browsing of cached media, live Omarchy theme/language sync, and light/dark + system locale fallbacks on other Linux desktops.
- Arch Linux `PKGBUILD`, prebuilt Arch package (`.pkg.tar.zst`) & archive, SHA-256 checksums, and SLSA build provenance attestation.
