# Chitra

![Chitra screenshot](docs/screenshot.png)

A lightweight, native iCloud Photos client for Linux (built for Omarchy / Arch / Hyprland / Wayland).

Chitra opens in under half a second, syncs your iCloud Photos library (`PrimarySync` + iCloud Shared Libraries) newest-first using an Optimize Storage model, and lets you browse 50,000+ photos smoothly, including offline from what's already on disk.

## Features (v0.1 MVP)

- **Native C++ / Qt Quick UI:** GPU-accelerated Scene Graph, virtualized date-grouped flattened row model built for 50k+ items, right-edge year/month scrubber, and live Omarchy theme, window rounding, and language integration.
- **Direct iCloud Photos Sync (`chitra-sync`):** Isolated Python sidecar over stdio JSON-lines + SQLite WAL. Supports Apple SRP-6a login, 2FA + trusted sessions, `PrimarySync` + `SharedSync-*` Shared Libraries, newest-first initial crawl, and `changes/zone` incremental updates with tombstones.
- **Two-Tier Disk Cache:** Keeps grid thumbnails pinned in sharded directories while capping downloaded display/original files under a configurable LRU budget.
- **Native HEIC & Color Management:** Uses Apple's edited JPEG derivatives for viewing/clipboard, decodes local HEIC/HEIF natively via `kimageformats` + `libheif`, and converts Display P3 to sRGB.
- **Quick Linux Workflows:** Copy to clipboard (`Ctrl+C`), export originals via `xdg-desktop-portal` (`Ctrl+S`, single or multi-select batch), and drag-and-drop file URLs out of the viewer or grid.
- **Experimental: local folders (off by default).** Browsing local folders is parked while Chitra focuses on iCloud. To turn it back on, set `CHITRA_EXPERIMENTAL_LOCAL_FOLDERS=1`, or add `local_folders=true` under `[experimental]` in `~/.local/share/chitra/settings.ini`. That brings back `O`, the sidebar's local folders and `chitra /path/to/folder`. Turning it off only hides local folders; it never deletes them or their cached files.

See [docs/architecture.md](docs/architecture.md) for the full architecture, Mermaid diagrams, SQLite schema, and sidecar protocol.

## Shortcuts

| Shortcut | Action |
|---|---|
| `←` `→` `↑` `↓` / `H` `J` `K` `L` | Navigate photos (grid or viewer) |
| `Enter` / `Space` | Open or close full-window viewer |
| `X` / `Shift+Click` / `Ctrl+Click` | Multi-select photos for batch export |
| `Ctrl+C` | Copy photo to clipboard |
| `Ctrl+S` | Export original photo(s) |
| `R` | Refresh library (incremental sync) |
| `S` | Toggle sidebar |
| `O` | Add local folder (only with experimental local folders on) |
| `D` | Diagnostics and cache usage |
| `Esc` | Close viewer or clear selection |
| `?` | Show or hide shortcuts overlay |
| `Q` | Quit |

## Build & Install

### Dependencies (Arch Linux / Omarchy)

```bash
sudo pacman -S --needed base-devel cmake sqlite \
  qt6-base qt6-declarative qt6-svg qt6-wayland qt6-imageformats \
  kimageformats libheif libde265 python uv
```

### Build, Test, and Install Locally

```bash
cd sync && uv sync --frozen && cd ..
./bin/build
./bin/test -V
./bin/qa pr  # repeatable offline gate, scorecard, logs and UI screenshots

# Install into ~/.local (shows up in the Omarchy app launcher)
cmake --install build --prefix ~/.local
ln -sf "$PWD/sync/.venv/bin/chitra-sync" ~/.local/bin/chitra-sync
```

### Verify iCloud Access (CLI Probe)

```bash
chitra probe
chitra probe --recheck   # verify unattended cached session reuse
```

See [the development QA workflow](docs/qa.md) for planning, regression coverage,
release checks, desktop integration, and sanitizer runs. Agents start with [AGENTS.md](AGENTS.md).

## Shipping a Release

Pull requests and pushes to main/master run the standard QA and sanitizer profiles on Arch Linux ([.github/workflows/test.yml](.github/workflows/test.yml)). CI saves logs, JUnit results and screenshots even on failure. Tagged releases run the automated release profile before packaging; complete the additional [release checks](.agents/skills/chitra-qa/checklists/release.md) before tagging.

To publish a release tarball, stamped Arch `PKGBUILD`, and `SHA256SUMS.txt` via [.github/workflows/release.yml](.github/workflows/release.yml):

```bash
git tag v0.1.0
git push origin v0.1.0
```

## License

MIT — see [LICENSE](LICENSE).
