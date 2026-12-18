# Chitra

**An unofficial, native iCloud Photos client for Linux.** Browse your library,
view photos and videos, and copy or export originals from a keyboard-first Qt app.
Cached photos remain available offline.

[Install](#install-a-release) · [Discussions](https://github.com/krthk/chitra/discussions) · [Contributing](CONTRIBUTING.md) ·
[Report a bug](https://github.com/krthk/chitra/issues/new/choose) ·
[Security](SECURITY.md)

![Chitra browsing a CC0 photography library](docs/screenshot.png)

> **Alpha software.** Developed and tested on Arch Linux with
> [Omarchy](https://omarchy.org), Hyprland and Wayland. Other desktop environments
> and distributions are untested.

| Viewer & EXIF Info | Places Offline Map | Light Theme |
|---|---|---|
| ![Viewer and EXIF info drawer](docs/screenshot-viewer.png) | ![Places offline map with photo clusters](docs/screenshot-map.png) | ![Chitra in light theme](docs/screenshot-light.png) |

## Features

- Browse a date-grouped grid with Years, Months, Days, and All Photos views,
  a switchable timeline scrubber rail that groups crowded years into decades,
  albums, folders, Shared Albums, and iCloud Shared Library support. The rail
  scrolls when even the decade groups cannot fit.
- With an iCloud Shared Library, show both libraries, only the Personal Library or
  only the Shared Library (the Library heading in the sidebar, or `Shift+L`). Every
  view, album and count follows the choice, and Chitra remembers it.
- Go straight to a date with `Ctrl+G`: type a year, a month or a day and land
  on the first photo from then.
- Find Videos, Live Photos, Portraits, Panoramas, Time-lapse, Slo-mo, Bursts,
  Screenshots and Animated GIFs under Media Types in the sidebar, as iCloud
  classifies them, plus Recently Added (the last 30 days) and Edited.
- See what is in iCloud's Recently Deleted, deleted here or on another device, with
  the days left where iCloud says. Restore them from an Apple device or iCloud.com.
- Jump to newly added photos with the new-photos badge. Seen markers clear when
  you leave the view or return to the window.
- View HEIC images, zoom to image detail, and play videos and Live Photos.
- Play a fullscreen slideshow of the view, album or Places photos you're in with
  `Shift+S`, crossfading from one photo to the next. Chitra asks the desktop portal to
  keep the screen awake while it runs.
- Explore photo locations and search places using a bundled offline map.
- Inspect camera, exposure, location and file information.
- Copy photos, drag media into other apps, or export originals.
- Open a photo or video in another app with **Open with…** (`Ctrl+O`), downloading it first
  if needed. The app gets its own temporary copy of the original (as Export saves it,
  without edits made in Photos), so nothing it does changes your library. Chitra removes the copy a day after it was last
  changed: save edits you want to keep somewhere else.
- Show album and folder titles first on initial sync, then fill in photos and memberships.
- Cache thumbnails and download full-size media on demand. Automatic cache limits
  adapt to disk space; adjust them in Diagnostics (`D`).
- Follow the live Omarchy theme in light or dark mode (and your desktop's
  light/dark scheme and system locale on other Linux desktops). Translations are
  included for Arabic, Chinese (Simplified & Traditional), Danish, Dutch,
  English, French, German, Hindi, Italian, Japanese, Korean, Portuguese
  (Portugal & Brazil), Russian, and Spanish.
- Installed as the Arch package on Omarchy, its launcher icon follows the theme's
  colors and the Papercraft or Arcade icon set, like Omarchy's own apps.

Chitra is built in C++17 and Qt 6 Quick, with a Python sidecar for iCloud access.
It is designed for large libraries and refreshes on window focus or an explicit
request, without background polling. The sidebar's iCloud menu offers Check now
and Pause/Resume library updates. `Shift+R` also pauses library updates, including
across restarts; photos you open can still download. Connection and sign-in
problems show a prominent recovery action in the same menu.

Photos you delete in iCloud go from Chitra too. If one sync reports an unusually large
number (more than 500 photos and more than 5% of the library), Chitra keeps them and
asks you first: review them, apply the deletions, or ignore them for now.

**Chitra is read-only by default.** Enable iCloud writes in [Configuration](#configuration)
to favorite or unfavorite photos and videos with `F` or the viewer's heart,
including in Shared Libraries, and to move them to Recently Deleted. The same switch
lets you add photos and videos to iCloud: drop files or folders anywhere on the
window, paste with `Ctrl+V`, or choose **Import…** (`Ctrl+Shift+I`). They go to the open
album, otherwise the Library; drop on a sidebar album, or use its right-click menu
(**Add Photos…**, **Add Folder…**, **Paste into Album**), to add to that album. Dropping
on **New Album**, which appears in the sidebar while you drag, asks for a name and creates
the album first. They appear at
once at their capture date and upload one at a time; `Ctrl+Z` takes a batch back
within 5 seconds, and folders or more than 50 files ask first. Progress and failed
uploads (with Retry and Discard) are in the sidebar's iCloud menu, and the queue
survives restarts and lost connections. Hiding is planned behind the same switch.
See the [roadmap and scope](docs/product.md) for non-goals.

## Getting started

To look around before signing in, choose **Explore Sample Library** on the start
screen or run `chitra --demo`. It opens a sample library of 51 CC0 photos, Live
Photos and a video in a temporary folder, with no Apple Account and no network.
Nothing in it can be changed, and nothing is kept: closing the window removes it,
and **Sign in to iCloud** in its banner closes it and opens Chitra's sign-in.

You need an Apple Account with iCloud Photos enabled. If you use Advanced Data
Protection, enable **Access iCloud Data on the Web** in your iCloud settings.

Chitra uses Apple's private web services through
[pyicloud](https://github.com/timlaing/pyicloud). Apple can change or block them
without notice. Keep an independent backup of your photos.

### Install a release

**Omarchy / Arch Linux, x86_64:** paste this into a terminal:

```bash
curl -fsSL https://raw.githubusercontent.com/krthk/chitra/master/install.sh | bash
```

The [installer](install.sh) downloads the newest release, **including alpha
prereleases**, verifies its SHA-256 checksum, and uses `sudo pacman -U` to install
Chitra and its runtime dependencies. Review pacman's confirmation when prompted.
Use an up-to-date system with `curl`, `python3` and `sudo` available.

**Prefer a per-user install?** On the same systems, use:

```bash
curl -fsSL https://raw.githubusercontent.com/krthk/chitra/master/install.sh | bash -s -- --user
```

This verifies the release archive, uses pacman for system dependencies, then
installs Chitra in `~/.local`. Add `~/.local/bin` to your `PATH` to use `chitra`
from a terminal.

Open **Chitra** from your app launcher or run `chitra`, then choose **Sign in to
iCloud**. The installer leaves sign-in to you. Launching Chitra while it is already
running brings the open window forward instead of starting a second copy.

Other distributions and CPU architectures: [build from source](#build-from-source).
The prebuilt packages target Arch Linux x86_64.

**Let your coding agent install it.** Copy this prompt into Codex, Claude Code,
or your preferred coding agent:

```text
Install the newest release of Chitra from https://github.com/krthk/chitra/releases (including alpha prereleases). Check my Linux distribution and CPU architecture, choose a compatible package, verify it against the release's SHA256SUMS.txt, install it with its runtime dependencies, and tell me how to launch it. Preserve an existing per-user install location. If no release supports my system, explain the source-build option before proceeding. Leave iCloud sign-in to me.
```

<details>
<summary>Manual download, local package build, or per-user install</summary>

Downloads are on the [Releases page](https://github.com/krthk/chitra/releases).
Download each artifact and `SHA256SUMS.txt` from the same release into an empty
directory. If no release is available, [build from source](#build-from-source).

**Prebuilt Arch package (fastest on Omarchy / Arch).** Download the `.pkg.tar.zst`
package and `SHA256SUMS.txt` into an empty directory, verify, and install with `pacman`:

```bash
sha256sum --ignore-missing -c SHA256SUMS.txt
sudo pacman -U chitra-*-x86_64.pkg.tar.zst
```

**Build the Arch package locally (`PKGBUILD`).** Download `PKGBUILD` into an empty
directory, then build and install. This also runs Chitra's tests, which takes a few
minutes; add `--nocheck` to skip them.

```bash
sudo pacman -S --needed base-devel
makepkg -si
```

**Prebuilt Arch archive, for your user only.** Download the `arch-x86_64` archive and
`SHA256SUMS.txt`. The installer puts Chitra in `~/.local` and downloads the Python
packages for iCloud sync.

```bash
sudo pacman -S --needed sqlite python uv \
  qt6-base qt6-declarative qt6-svg qt6-wayland qt6-imageformats \
  qt6-multimedia qt6-multimedia-ffmpeg kimageformats libheif libde265

sha256sum --ignore-missing -c SHA256SUMS.txt
tar -xf chitra-*-arch-x86_64.tar.gz
./chitra-*-arch-x86_64/install.sh
```

Open Chitra from the app launcher or run `chitra` (the archive needs `~/.local/bin` on
your `PATH`), then choose **Sign in to iCloud**. On Omarchy, a package built with
`makepkg` takes the theme's colors at the next theme change, or right away with
`omarchy-theme-set-icons`; the archive keeps Chitra's own colors.

</details>

### Update or remove

To update, run the same one-line command again (keep `--user` for a per-user
install), or repeat your manual install.
Your settings, sign-in and cached photos stay. The installer does not add an
automatic update service.

Chitra's sync only works with the Python minor version it was installed with, such as
3.14. When Arch moves to the next one:

- **Arch package:** `pacman` stops the system update because `chitra` needs the older
  Python. Run `sudo pacman -R chitra`, update the system, then run `makepkg -sifC` next
  to the `PKGBUILD`.
- **Archive:** run `install.sh` again after the update.

To remove the Arch package, run `sudo pacman -Rs chitra`. To remove an archive install:

```bash
rm -rf ~/.local/bin/chitra ~/.local/bin/chitra-sync ~/.local/lib/chitra \
  ~/.local/share/licenses/chitra ~/.local/share/applications/chitra.desktop \
  ~/.local/share/icons/hicolor/scalable/apps/chitra.svg
```

Both keep your data. To delete that too, sign out in Chitra before removing it, then run
`rm -rf ~/.local/share/chitra ~/.cache/chitra`. Photos in iCloud are not affected.

### Build from source

Chitra requires Qt 6 (6.4 or newer; 6.9+ recommended), SQLite 3, Python 3.12 or newer,
and [`uv`](https://docs.astral.sh/uv/). On Arch Linux or Omarchy:

```bash
sudo pacman -S --needed git base-devel cmake sqlite tomlplusplus \
  qt6-base qt6-declarative qt6-svg qt6-wayland qt6-imageformats \
  qt6-multimedia qt6-multimedia-ffmpeg \
  kimageformats libheif libde265 python uv

git clone https://github.com/krthk/chitra.git
cd chitra
(cd sync && uv sync --frozen)
./bin/build
```

Optional runtime packages: `xdg-desktop-portal` with a backend for your desktop, such as
`xdg-desktop-portal-gtk` or `-kde` (for the Export, Import… and Open with… dialogs), and a Secret Service keyring such as `gnome-keyring` or `kwallet`.
To build only the application without the test suite, pass
`cmake -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF && cmake --build build`.

<details>
<summary>Dependencies on other Linux distributions (community-tested)</summary>

**Fedora 41+:**
```bash
sudo dnf install git gcc-c++ cmake pkgconf-pkg-config sqlite-devel \
  qt6-qtbase-devel qt6-qtdeclarative-devel qt6-qtsvg-devel qt6-qtmultimedia \
  qt6-qtimageformats qt6-qtwayland kf6-kimageformats libheif-devel python3
# For HEIC/H.265 video decoding, also install libheif-freeworld and ffmpeg from RPM Fusion.
```

**Debian 13 / Ubuntu 24.04+:**
```bash
sudo apt install git build-essential cmake pkg-config libsqlite3-dev \
  qt6-base-dev qt6-declarative-dev qt6-svg-dev qt6-wayland \
  qml6-module-qtquick-controls qml6-module-qtquick-layouts qml6-module-qtmultimedia \
  qt6-image-formats-plugins kimageformat6-plugins libheif-dev python3
# Ubuntu 24.04 ships libheif 1.17 (tiled HEIC zoom uses whole-image decode); install uv from astral.sh.
```

On GNOME Wayland, installing `qadwaitadecorations-qt6` (if packaged by your distro)
gives Qt windows a matching titlebar.

</details>

To run directly from the checkout:

```bash
PATH="$PWD/sync/.venv/bin:$PATH" ./build/chitra
```

To install that build for your user:

```bash
cmake --install build --prefix ~/.local
mkdir -p ~/.local/bin
ln -sf "$PWD/sync/.venv/bin/chitra-sync" ~/.local/bin/chitra-sync
```

Keep the checkout in place: the sync launcher links to its Python environment.
Ensure `~/.local/bin` is on your `PATH`, then run `chitra`. For development and
verification, see [Contributing](CONTRIBUTING.md) and the [QA guide](docs/qa.md).

## Privacy and account security

Chitra has no telemetry and requires no Chitra account. Network requests go only
to Apple, through the `chitra-sync` sidecar.

- Your password is sent only to Apple and is not saved to disk. The sync process
  can retain it in memory until it exits.
- Session cookies live in `~/.local/share/chitra/icloud-session`. Treat this
  directory like a password. Chitra restricts its permissions to your user.
  Your Apple ID is saved in the system keyring, or in this directory when no
  keyring is available.
- Photos and metadata are stored **unencrypted** in `~/.cache/chitra` and
  `~/.local/share/chitra`.
- Signing out removes the local session and saved Apple ID while preserving
  cached photos for offline browsing.

Report vulnerabilities privately using [SECURITY.md](SECURITY.md). Before sharing
logs or screenshots, remove account identifiers, personal photos, filenames,
album names and locations. Never share session files.

## Keyboard and mouse

Press `?` in the app for shortcut help. Pinch on a trackpad or use `Ctrl`+wheel in the gallery to resize tiles smoothly and cross between Days, Months, and Years. In the viewer, use the mouse wheel or pinch to zoom, drag to pan, and double-click to switch between fit and full detail.

<details>
<summary>All keyboard shortcuts</summary>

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
| `Ctrl+G` | Go to a date: type `2019`, `2019-07`, `Jul 2019`, `2019-07-14` or `14 July 2019` |
| `T` | Switch timeline rail style |
| `Enter` / `Space` | Open or close viewer; play/pause video |
| `Shift+Space` / press-and-hold | Play Live Photo motion clip in viewer |
| `←` `→` (while playing) / `,` `.` | Seek video (±5 s) or step frames |
| `M` | Mute or unmute video |
| `X` / `Shift+Click` / `Ctrl+Click` | Multi-select photos for batch export |
| `Ctrl+A` | Select every photo in the view; `X` or `Ctrl+Click` takes one out again |
| `Ctrl+C` | Copy photo to clipboard (a video is copied as a file) |
| `Ctrl+S` | Export original photo(s) |
| `Ctrl+O` | Open the current photo or video with another app |
| `F` | Favorite/unfavorite the current photo or video (iCloud writes enabled) |
| `Del` / `Backspace` | Move the current photo or video to iCloud Recently Deleted after confirmation (iCloud writes enabled) |
| `Ctrl+Shift+I` / drop files on the window | Add photos and videos to iCloud (iCloud writes enabled) |
| `Ctrl+V` | Add the copied photo or files to iCloud (iCloud writes enabled) |
| `Ctrl+Z` | Take back the files just added, before they upload |
| `Right-click` / `Menu` / `Shift+F10` | Open context menu on a photo in the gallery or viewer |
| `R` | Refresh library (incremental sync) |
| `Shift+R` | Pause or resume library updates (also in the sidebar's iCloud menu) |
| `P` | Open or close Places map |
| `Alt+←` / `Alt+→`, mouse back/forward buttons | Go back or forward, as in a browser: to the photo you opened Places from, the grid position you jumped away from, the album you left |
| `I` | Show or hide photo info (hold to peek) |
| `S` | Toggle sidebar |
| `Shift+L` | Switch between both libraries, the Personal Library and the Shared Library (with an iCloud Shared Library) |
| `Shift+S` | Slideshow from the current photo, in the view's order (`Esc` ends, `←` `→` step, `Space` pauses) |
| `D` | Diagnostics and cache usage |
| `Ctrl+,` | Preferences |
| `Esc` | Fit a zoomed photo, then close the viewer, or clear selection |
| `?` | Show or hide shortcuts overlay |
| `Q` | Quit |

</details>

## Configuration

Change settings in **Preferences** (`Ctrl+,`, or **Chitra ▾ → Preferences** in the
sidebar). The Chitra menu also opens Keyboard Shortcuts, Diagnostics and About Chitra.
Settings live in `~/.config/chitra/config.toml` (or under `$XDG_CONFIG_HOME`), a
TOML file you can also edit by hand and keep with your dotfiles. An environment variable
wins over the file, and the file wins over the default. Chitra applies the cache limit
and the slideshow interval as soon as you save; the other settings take effect at the
next start.
A setting Chitra can't use is listed in Diagnostics (`D`) and keeps its default; a
file with a TOML syntax error isn't used until it's fixed, and the settings in force
stay. Preferences saves to the same file, changing only the line of the setting you
changed and keeping your comments. A setting an environment variable sets can't be
changed in Preferences. Settings from older versions' `settings.ini` move there
on the first start. **Reset** next to a setting, or **Reset all** for a section, removes
its line from the file so the default applies again. **Open config file** opens the file
in your text editor, first creating it from `chitra config --print-defaults` if you don't
have one yet; an existing file is never replaced.

```toml
[cache]
limit_gb = 20
```

`chitra config --print-defaults` prints a commented `config.toml` with every setting at
its default, what it does and its environment variable, then exits without opening the
window. Every setting in it is commented out, so you can save it as your `config.toml`
and uncomment only what you change: the rest keeps following Chitra's defaults.

| Setting | Environment variable | What it does |
|---|---|---|
| `[cache]` `limit_gb = 20` | | A fixed cache limit in GB instead of Auto. If the disk runs low, Chitra still uses less |
| `[cache]` `prepare_previews = false` | | Disable background low-res preview preparation for uncached photos |
| `[slideshow]` `interval_s = 10` | | Seconds each photo stays on screen in a slideshow (`Shift+S`): 5 by default, from 1 to 600 |
| `[icloud]` `writes = true` | `CHITRA_ICLOUD_WRITES=1` | Allow changes to iCloud: favoriting, moving a photo to Recently Deleted, and adding photos. Off by default |
| `[viewer]` `videos_start_muted = true` | `CHITRA_VIDEOS_START_MUTED=1` | Start videos and Live Photos muted. If you mute or unmute in the viewer (`M`), that choice lasts until you quit |
| `[grid]` `default_view = "months"` | `CHITRA_GRID_VIEW=months` | The grid view Chitra opens in: `years`, `months`, `days` (default) or `all`. Keys `1`-`4` switch views afterwards without changing it. Applies at the next start |
| `[drag]` `format = "jpeg"` | `CHITRA_DRAG_FORMAT=jpeg` | The file other apps get when you drag a photo out: `auto` (default: the original when browsers and chat apps accept it, else a JPEG), `jpeg` (always iCloud's JPEG rendition, with edits) or `original` (always the original file, without edits). Videos always go out as they are |
| | `CHITRA_OFFLINE=1` | Start offline without launching `chitra-sync` |
| | `CHITRA_SYNC_BIN=/path/to/chitra-sync` | Override the path to the `chitra-sync` sidecar binary |

## Troubleshooting and feedback

Useful CLI commands:
- `chitra --version` — print app version and build commit
- `chitra --demo` — explore the sample library without signing in (nothing is kept)
- `chitra --help` — list CLI commands and probe options
- `chitra probe` (`--apple-id`, `--recheck`, `--samples`, `--json`) — verify authentication, two-factor codes, and CloudKit Photos access in a terminal. Probe output can contain recent filenames; review it before sharing.

In the app, open **Diagnostics & Cache** (`D`) to inspect
cache usage, copy redacted diagnostics for a bug report, or sign out.

For questions, distro setup help, or early feedback, use
[GitHub Discussions](https://github.com/krthk/chitra/discussions).
For bugs, [open a bug report](https://github.com/krthk/chitra/issues/new/choose)
with your version, desktop environment, and steps to reproduce. Check existing
issues first. Use synthetic photos when possible.

## Contributing

Bug reports, documentation improvements and focused contributions are welcome.
Please discuss code changes in an issue before starting; issues marked
[`help wanted`](https://github.com/krthk/chitra/labels/help%20wanted) are ready to pick up.
[CONTRIBUTING.md](CONTRIBUTING.md) explains the workflow and checks.

For technical context, read the [architecture](docs/architecture.md),
[product scope](docs/product.md), and [development conventions](AGENTS.md).

## License and acknowledgments

Chitra's code is licensed under [MIT](LICENSE). Bundled GeoNames data is licensed
under [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/); Natural Earth data
is public domain. Showcase screenshots use verified [CC0 1.0](https://creativecommons.org/publicdomain/zero/1.0/)
photographs and videos recorded in [fixtures/cc0/manifest.json](fixtures/cc0/manifest.json);
the demo's sample library (`share/chitra/demo`) is a subset of them. Qt, `libheif`, and other dependencies retain their own licenses.
See [third-party notices](THIRD_PARTY_NOTICES.md) for attribution and distribution
information.

Chitra is not affiliated with, endorsed by, or supported by Apple. Apple, iCloud,
iPhone and Apple Photos are trademarks of Apple Inc.
