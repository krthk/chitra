# Changelog

All notable changes to Chitra will be documented in this file.

## [Unreleased]

### Added
- Native C++17 / Qt 6 Quick desktop client for iCloud Photos with an out-of-process Python sidecar (`chitra-sync`).
- Chronological grid with Years, Months, Days, and All Photos views, timeline scrubber rail, new-photos badge, albums, folders, Shared Albums, and Shared Library support.
- Full-screen viewer with smooth zoom/pan, tiled HEIC region decoding (`libheif`), video streaming, Live Photo playback, and EXIF info drawer.
- Offline Places map bundled with Natural Earth + GeoNames (`world.cbm`), offline place search, and reverse geocoding.
- Keyboard-first navigation, browser-style back/forward history, multi-select batch export, clipboard copy, drag-out staging, and iCloud favoriting behind the `icloud.writes` switch.
- Two-tier disk cache with automatic disk-aware sizing, offline browsing of cached media, live Omarchy theme/language sync, and light/dark + system locale fallbacks on other Linux desktops.
- Arch Linux `PKGBUILD`, prebuilt Arch package (`.pkg.tar.zst`) & archive, SHA-256 checksums, and SLSA build provenance attestation.
