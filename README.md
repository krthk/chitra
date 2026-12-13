# Chitra

**An unofficial, native iCloud Photos client for Linux.** Browse your library,
view photos and videos, and copy or export originals from a keyboard-first Qt app.
Cached photos remain available offline.

[Install](#install-a-release) · [Contributing](CONTRIBUTING.md) ·
[Report a bug](https://github.com/krthk/chitra/issues/new/choose) ·
[Security](SECURITY.md)

![Chitra browsing a synthetic photo library](docs/screenshot.png)

> **Alpha software.** Developed and tested on Arch Linux with
> [Omarchy](https://omarchy.org), Hyprland and Wayland. Other desktop environments
> and distributions are untested.

## Features

- Browse a date-grouped grid with year and month navigation, albums, folders,
  Shared Albums and iCloud Shared Library support.
- Jump to newly added photos with the new-photos badge. Seen markers clear when
  you leave the view or return to the window.
- View HEIC images, zoom to image detail, and play videos and Live Photos.
- Explore photo locations and search places using a bundled offline map.
- Inspect camera, exposure, location and file information.
- Copy photos, drag media into other apps, or export originals.
- Cache thumbnails and download full-size media on demand. Automatic cache limits
  adapt to disk space; adjust them in Diagnostics (`D`).
- Follow the live Omarchy theme in light or dark mode. English and Danish
  translations are included.

Chitra is built in C++17 and Qt 6 Quick, with a Python sidecar for iCloud access.
It is designed for large libraries and refreshes on window focus or an explicit
request, without background polling. The sidebar's iCloud menu offers Check now
and Pause/Resume library updates. `Shift+R` also pauses library updates, including
across restarts; photos you open can still download. Connection and sign-in
problems show a prominent recovery action in the same menu.

**Chitra is read-only by default.** Enable iCloud writes in [Configuration](#configuration)
to favorite or unfavorite photos and videos with `F` or the viewer's heart,
including in Shared Libraries. Hiding, deleting and uploading are planned behind
the same switch. See the [roadmap and scope](docs/product.md) for non-goals.

## Getting started

You need an Apple Account with iCloud Photos enabled. If you use Advanced Data
Protection, enable **Access iCloud Data on the Web** in your iCloud settings.

Chitra uses Apple's private web services through
[pyicloud](https://github.com/timlaing/pyicloud). Apple can change or block them
without notice. Keep an independent backup of your photos.

### Install a release

Downloads are on the [Releases page](https://github.com/krthk/chitra/releases). If none
is listed yet, [build from source](#build-from-source). They are for an up-to-date
Arch Linux or Omarchy on x86_64. Pick one of the two, and download into an empty directory.

**Arch package.** Download `PKGBUILD`, then build and install the package. This also
runs Chitra's tests, which takes a few minutes; add `--nocheck` to skip them.

```bash
sudo pacman -S --needed base-devel
makepkg -si
```

**Prebuilt archive, for your user only.** Download the `linux-x86_64` archive and
`SHA256SUMS.txt`. The installer puts Chitra in `~/.local` and downloads the Python
packages for iCloud sync.

```bash
sudo pacman -S --needed sqlite python uv \
  qt6-base qt6-declarative qt6-svg qt6-wayland qt6-imageformats \
  qt6-multimedia qt6-multimedia-ffmpeg kimageformats libheif libde265

sha256sum --ignore-missing -c SHA256SUMS.txt
tar -xf chitra-*-linux-x86_64.tar.gz
./chitra-*-linux-x86_64/install.sh
```

Open Chitra from the app launcher or run `chitra` (the archive needs `~/.local/bin` on
your `PATH`), then choose **Sign in to iCloud**.

### Update or remove

To update, install the new release the same way. Your settings, sign-in and cached
photos stay.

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

On Arch Linux or Omarchy, install the build and runtime dependencies
(Python 3.14 or newer is required):

```bash
sudo pacman -S --needed git base-devel cmake sqlite \
  qt6-base qt6-declarative qt6-svg qt6-wayland qt6-imageformats \
  qt6-multimedia qt6-multimedia-ffmpeg \
  kimageformats libheif libde265 python uv

git clone https://github.com/krthk/chitra.git
cd chitra
(cd sync && uv sync --frozen)
./bin/build
```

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

Chitra has no telemetry and requires no Chitra account. Network requests go to
Apple unless you configure a custom map tile server, which can see the map areas
you request.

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

Press `?` in the app for shortcut help. Use the mouse wheel to zoom, drag to pan,
and double-click to switch between fit and full detail.

<details>
<summary>All keyboard shortcuts</summary>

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
| `F` | Favorite/unfavorite the current photo or video (iCloud writes enabled) |
| `R` | Refresh library (incremental sync) |
| `Shift+R` | Pause or resume library updates (also in the sidebar's iCloud menu) |
| `P` | Open or close Places map |
| `Alt+←` / `Alt+→`, mouse back/forward buttons | Go back or forward, as in a browser: to the photo you opened Places from, the grid position you jumped away from, the album you left |
| `I` | Show or hide photo info (hold to peek) |
| `S` | Toggle sidebar |
| `O` | Add local folder (only with experimental local folders on) |
| `D` | Diagnostics and cache usage |
| `Esc` | Fit a zoomed photo, then close the viewer, or clear selection |
| `?` | Show or hide shortcuts overlay |
| `Q` | Quit |

</details>

## Configuration

Settings live in `~/.local/share/chitra/settings.ini`. They will move to `~/.config/chitra/config.toml` ([#6](https://github.com/krthk/chitra/issues/6)).

| Setting | Environment variable | What it does |
|---|---|---|
| `[cache]` `limit_gb=20` | | A fixed cache limit instead of Auto. If the disk runs low, Chitra still uses less |
| `[map]` `tile_url=…` | `CHITRA_MAP_TILE_URL` | Use your own map tile server instead of the bundled map |
| `[icloud]` `writes=true` | `CHITRA_ICLOUD_WRITES=1` | Allow changes to iCloud: favoriting for now. Off by default |
| `[experimental]` `local_folders=true` | `CHITRA_EXPERIMENTAL_LOCAL_FOLDERS=1` | Browse local folders too (`O`, or `chitra /path/to/folder`). Unfinished and on hold |

## Troubleshooting

For sign-in problems, `chitra probe` checks authentication, two-factor codes and
photo access in a terminal. `chitra probe --recheck` tests the saved session.
Probe output can contain recent filenames; review it before sharing.

For other problems, [open a bug report](https://github.com/krthk/chitra/issues/new/choose)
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
under CC BY 4.0; Natural Earth data is public domain. Qt and other dependencies
retain their own licenses. See [third-party notices](THIRD_PARTY_NOTICES.md) for
attribution and distribution information.

Chitra is not affiliated with, endorsed by, or supported by Apple. Apple, iCloud,
iPhone and Apple Photos are trademarks of Apple Inc.
