# Chitra

![Chitra screenshot](docs/screenshot.png)

A lightweight, native iCloud Photos client for Linux (built for Omarchy / Arch / Hyprland / Wayland).

Chitra opens in under half a second, syncs your iCloud Photos library (`PrimarySync` + iCloud Shared Libraries) newest-first using an Optimize Storage model, and lets you browse 50,000+ photos smoothly, including offline from what's already on disk.

## Features (v0.1 MVP)

- **Loading prototype:** uncached grid photos show a quiet photo placeholder;
  delayed thumbnails fade in while cached ones remain immediate. Uncached videos
  try medium-quality playback before the full file arrives, with buffering
  feedback and complete-download fallback. Streamed clips are not automatically
  cached for offline playback; Live Photos and original export keep their existing paths.

- **Native C++ / Qt Quick UI:** GPU-accelerated Scene Graph, virtualized date-grouped flattened row model built for 50k+ items, right-edge year/month scrubber, and live Omarchy theme, window rounding, and language integration.
- **Direct iCloud Photos Sync (`chitra-sync`):** Isolated Python sidecar over stdio JSON-lines + SQLite WAL. Supports Apple SRP-6a login, 2FA + trusted sessions, `PrimarySync` + `SharedSync-*` Shared Libraries, newest-first initial crawl, and `changes/zone` incremental updates with tombstones.
- **iCloud Albums & Shared Albums:** Syncs your personal iCloud albums (including nested folders via `CPLAlbum` / `CPLContainerRelation`) and iCloud Shared Albums (`sharedstreams`), shown in the sidebar with cover thumbnails, counts, and collapsible folders without mixing Shared Album items into `All Photos`. Albums default to Last Updated order; the Sort menu also offers photo count, alphabetical order, and Apple order, and remembers your choice.
- **Interactive Places Map:** Lazy-loaded Apple Photos / Google Photos–style clustered photo map (`P`) with mouse-wheel zoom, retained tiles while zoom levels load, a viewport-aware zoom-out limit of one world across and vertical panning bounded by the poles, photo thumbnail pins with count badges, a floating overlay cluster photo tray with reverse-geocoded place titles that opens directly into the viewer, offline place search, a metric scale bar, a bundled offline light/dark Natural Earth + GeoNames world basemap (bathymetry, shaded relief, glaciers, countries, states/provinces, highways, and ~33k city/ocean/landform labels with zero network requests), and optional custom tile server support (`map/tile_url` in `settings.ini` or `CHITRA_MAP_TILE_URL`).
- **Photo info:** the viewer's title shows where and when a photo was taken (place, date and time). Press `I` or the Info button for a drawer beside the grid or viewer with the place on a small offline map (click it to open Places there), GPS coordinates with Copy, camera, lens and exposure, file details, library and albums. In the grid it follows the focused photo, and summarises a multi-selection (count, dates, places). Hold `I` to peek and let go to hide it again. Camera and exposure come from the EXIF Apple keeps in the cached thumbnail, so nothing is downloaded. The drawer remembers whether it was open.
- **Two-Tier Disk Cache:** Keeps grid thumbnails in sharded directories and the display images, videos and originals you open in a separate LRU tier, so scrolling never evicts what you just viewed.
- **Native HEIC, Video & Live Photo Playback:** Uses Apple's edited JPEG derivatives for viewing/clipboard, decodes local HEIC/HEIF natively via `kimageformats` + `libheif` with Display P3 to sRGB conversion, distinguishes photos and videos with glyphs, adds a LIVE badge to Live Photos and each video's runtime beside its glyph, and plays iCloud/local videos and Live Photos in-app via a lazy-loaded Qt Multimedia (FFmpeg) player with zero startup or idle cost.
- **Cache limit, sized from your disk.** One limit covers every cached photo file. On **Auto** (the default) it is 10% of the disk the cache lives on (about 49 GB on a 500 GB disk, never below 2 GB). When other files fill the disk, the limit shrinks so that 10% of the disk stays free, down to 2 GB, and it grows back as space is freed. Thumbnails may use up to three quarters of the limit (about 100 KB each, so roughly 5 GB per 50,000 photos, which fits on most disks and keeps scrolling instant offline). The photos and videos you open get the rest. Over their share, Chitra keeps the newest photos' thumbnails (always the newest year) and removes the oldest; they download again when you scroll to them, and show an empty tile while offline. The catalog is never touched. To set a fixed limit, turn off Auto in Diagnostics (`D`), or set `limit_gb=20` under `[cache]` in `~/.local/share/chitra/settings.ini`; the low-disk rule still applies. Diagnostics shows the disk use and the limit in force. This setting moves to `config.toml` with F0.4.
- **Quick Linux Workflows:** Copy to clipboard (`Ctrl+C`; photos as images, videos as files, downloading first if needed), export originals via `xdg-desktop-portal` (`Ctrl+S`, single or multi-select batch), and drag photos out of the grid or viewer into browsers, file managers and chat apps (a plain drag; a selected photo drags the whole selection; HEIC photos arrive as JPEGs under their real names, downloading first if needed).
- **Experimental: local folders (off by default).** Browsing local folders is parked while Chitra focuses on iCloud. To turn it back on, set `CHITRA_EXPERIMENTAL_LOCAL_FOLDERS=1`, or add `local_folders=true` under `[experimental]` in `~/.local/share/chitra/settings.ini`. That brings back `O`, the sidebar's local folders and `chitra /path/to/folder`. Turning it off only hides local folders; it never deletes them or their cached files.
- **Pause Sync.** `Shift+R` or the ❚❚ button beside the sidebar's sync status stops the running iCloud sync at its next checkpoint and keeps it from starting on focus or `R`; `▶` resumes where it left off. Thumbnails and photos still download as you browse. The pause is saved (`sync_paused` under `[icloud]` in `settings.ini`), so it lasts until you resume.
- **iCloud writes switch (off by default).** Every change Chitra will make in iCloud (favorite, hide, delete, upload, albums) sits behind one switch: `CHITRA_ICLOUD_WRITES=1`, or `writes=true` under `[icloud]` in `~/.local/share/chitra/settings.ini`. Chitra only offers a write when this switch is on, you are signed in, and the sync helper supports it. No write is available yet, so the switch changes nothing today. This setting moves to `config.toml` with F0.4.

See [docs/architecture.md](docs/architecture.md) for the full architecture, Mermaid diagrams, SQLite schema, and sidecar protocol.

## Shortcuts

| Shortcut | Action |
|---|---|
| `←` `→` `↑` `↓` / `H` `J` `K` `L` | Navigate photos; pan when a photo is zoomed |
| Mouse wheel | Zoom a photo at the cursor (drag pans while zoomed; double-click toggles fit and 100%) |
| `+` / `-` / `0` / `1` | Zoom a photo or the map: in, out, fit, or 100% |
| `Enter` / `Space` | Open or close viewer; play/pause video |
| `Shift+Space` / press-and-hold | Play Live Photo motion clip in viewer |
| `←` `→` (while playing) / `,` `.` | Seek video (±5 s) or step frames |
| `M` | Mute or unmute video |
| `X` / `Shift+Click` / `Ctrl+Click` | Multi-select photos for batch export |
| `Ctrl+C` | Copy photo to clipboard (a video is copied as a file) |
| `Ctrl+S` | Export original photo(s) |
| `R` | Refresh library (incremental sync) |
| `Shift+R` | Pause or resume iCloud sync (also the ❚❚ / ▶ button beside the sync status in the sidebar) |
| `P` | Open or close Places map |
| `Alt+←` / `Alt+→`, mouse back/forward buttons | Go back or forward, as in a browser: to the photo you opened Places from, the grid position you jumped away from, the album you left |
| `I` | Show or hide photo info (hold to peek) |
| `S` | Toggle sidebar |
| `O` | Add local folder (only with experimental local folders on) |
| `D` | Diagnostics and cache usage |
| `Esc` | Fit a zoomed photo, then close the viewer, or clear selection |
| `?` | Show or hide shortcuts overlay |
| `Q` | Quit |

## Build & Install

### Dependencies (Arch Linux / Omarchy)

```bash
sudo pacman -S --needed base-devel cmake sqlite \
  qt6-base qt6-declarative qt6-svg qt6-wayland qt6-imageformats \
  qt6-multimedia qt6-multimedia-ffmpeg \
  kimageformats libheif libde265 python uv
```

### Build, Test, and Install Locally

```bash
cd sync && uv sync --frozen && cd ..
./bin/build
./bin/test -V
./bin/qa --container pr  # offline QA gate in CI's pinned container (podman): scorecard, logs, screenshots
./bin/qa ci  # optional: everything PR CI runs, including sanitizer and bench
./bin/qa try # optional native preview, synthetic library and private storage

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

## Benchmarking

`bin/bench` measures Chitra against a deterministic synthetic iCloud library of **300k assets** (mixed aspect ratios, ~8% video, Live Photos, `PrimarySync` + `SharedSync-*`, 14 years of clustered dates, Display P3 thumbnails like an iPhone's, 24 albums of 12 to ~28k photos with a folder, and 3 Shared Albums) and prints one JSON document. The library is generated by `build/chitra_bench_fixture` in a few seconds and cached in `build/bench-fixtures/` per generator version; each run works on a throwaway copy in a temp dir, with `HOME` and every XDG dir redirected, so it never touches your library, never starts `chitra-sync` and never uses the network.

```bash
bin/bench                        # full run (about 2 minutes), JSON on stdout
bin/bench --compare              # ...and gate against bench/baseline.json (exit 1 on regression)
bin/bench --startup-modules      # shared libraries loaded at startup
bin/bench --update-baseline      # record this run as the new baseline
bin/bench --platform wayland     # real compositor frame pacing (opens windows)
./bin/qa bench                   # the same gate as a QA profile with a scorecard (CI runs it)
```

It reports cold start to the first grid frame with thumbnails (median of 3 starts after a warm-up), fling frame intervals and per-frame cost (p50/p95/p99), viewer next/prev latency from the display cache, the time from a fast wheel spin to every visible thumbnail drawn from the disk cache, album open and back-to-library latency plus how long an album switch or sort change blocks the GUI thread, row-layout recompute and resize-to-frame time, RSS after startup and at steady state, idle CPU and context switches over 30 s unfocused plus 30 s hidden, and the startup module list. The instrumentation lives in `src/benchprobe.cpp` and only runs when `CHITRA_BENCH` is set; a normal launch pays one environment lookup.

**Offscreen vs. a real session.** By default the bench runs with `QT_QPA_PLATFORM=offscreen` and the software scene graph, the same on every machine. Memory, idle CPU and wakeups, layout and viewer decode times and the module list are meaningful there. Frame intervals offscreen follow Qt's 16 ms animation timer rather than a display's vsync, and frame cost is CPU rasterization, so neither tells you about real frame pacing or GPU cost: use `--platform wayland` on a real session for that.

**What the CI gate fails on** (`bench/benchlib.py`): steady RSS more than 10% + 12.5 MB above the baseline (180 MB today; the decoded-image caches swing a few MB with runner timing), idle wakeups (context switches of threads alive for the whole idle window, so thread-pool workers retiring after 30 s don't count) more than 10% (+10) above it, idle CPU above 0.5%, any new Qt module or Qt/QML plugin at startup (listed one second after the first grid frame; `qml/QtQuick/Controls/impl` is ignored because Qt loads it in only some runs), a run that starts a child process, thumbnails/viewer images that fail to load, a library without albums, or album switches or sort changes whose median call blocks the GUI thread for more than 250 ms on any machine (the bug it guards took 4–5 s per call at 300k; healthy CI medians are 11–42 ms, and the single slowest call is reported but not gated because shared runners preempt it). Timings (cold start, fling, viewer, layout, scroll-to-thumbnails, album open) fail past +10% (plus a small absolute slack) only on the machine that recorded the baseline; on any other machine, such as CI runners, they warn past +50% because a different CPU says nothing about a regression. Constitution budgets from `docs/product.md` are flagged as `OVER BUDGET` in the report but don't fail a run by themselves.

## Shipping a Release

Pull requests and pushes to main/master run the standard QA, sanitizer and bench profiles on Arch Linux ([.github/workflows/test.yml](.github/workflows/test.yml)). CI saves logs, JUnit results and screenshots even on failure. Tagged releases run the automated release profile before packaging; complete the additional [release checks](.agents/skills/chitra-qa/checklists/release.md) before tagging.

To publish a release tarball, stamped Arch `PKGBUILD`, and `SHA256SUMS.txt` via [.github/workflows/release.yml](.github/workflows/release.yml):

```bash
git tag v0.1.0
git push origin v0.1.0
```

## License

MIT — see [LICENSE](LICENSE).
