# Chitra

**An unofficial, native iCloud Photos client for Linux.** Fast, keyboard-first, and usable offline from what's already on disk.

![The Chitra photo grid, with a synthetic library](docs/screenshot.png)

> **Alpha.** Chitra is developed and tested on Arch Linux with [Omarchy](https://omarchy.org) (Hyprland, Wayland). Other setups are untested. There are no releases yet; build it from source.
>
> **Not affiliated with, endorsed by or supported by Apple.** Chitra signs in through the same private web services as icloud.com, using [pyicloud](https://github.com/timlaing/pyicloud). Apple can change or block them at any time, and using them is at your own risk. Don't make Chitra the only copy of your photos. Apple, iCloud, iPhone and Apple Photos are trademarks of Apple Inc.

## What it does

- **Opens fast and stays fast.** Built in C++ and Qt Quick for libraries of 300,000 photos: instant grid, smooth scrolling, a year/month timeline, and no CPU use while idle.
- **Syncs your iCloud library newest first**, including iCloud Shared Library, albums, folders and Shared Albums. It syncs when you focus the window or press `R`, never in the background. `Shift+R`, or the switch behind the sidebar's sync icon, pauses it, and it stays paused after a restart.
- **Shows what's new.** Photos added to iCloud since you last looked get a dot and an "N new" badge; click it to jump to the newest. The marks clear the next time you switch views or return to the window after seeing them.
- **Plays everything in the app:** HEIC, Live Photos and videos, with zoom down to the original's pixels.
- **Places map** (`P`) with photo clusters and place search, drawn from a bundled offline map.
- **Photo info** (`I`): place, camera, lens, exposure and file details.
- **Gets photos out quickly:** copy, drag into other apps, or export originals.
- **Optimize Storage cache.** Thumbnails stay on disk; full-size photos and videos download when you open them. The cache takes 10% of your disk by default and shrinks when space runs low. Change it in Diagnostics (`D`).
- **Follows your Omarchy theme and language**, light or dark. English and Danish so far.

**Chitra is read-only by default:** it can't change or delete anything in iCloud. If you turn on iCloud writes ([Settings](#settings)), you can favorite or unfavorite photos and videos with `F` or the viewer's heart, including in Shared Libraries. Hiding, deleting and uploading are planned behind the same switch. Photo editing and syncing with other services are [not planned](docs/product.md#non-goals-to-prevent-bloat).

## Privacy and your Apple account

- **Your password** goes only to Apple and is never saved to disk. The sync process holds it in memory until it exits.
- **Your session** (the cookies that keep you signed in) is stored in `~/.local/share/chitra/icloud-session`, readable only by your user. Treat that folder like a password. Your Apple ID is saved in the system keyring if there is one. Signing out deletes both and keeps the photos already on disk.
- **Your photos and their details** stay on your computer, unencrypted, in `~/.cache/chitra` and `~/.local/share/chitra`.
- **No telemetry, accounts or third-party servers.** Chitra contacts only Apple, unless you set your own map tile server; that server then sees which map areas you view.
- **If you use Advanced Data Protection,** turn on *Access iCloud Data on the Web* in your iPhone's iCloud settings, or Chitra can't read your photos.

To report a security problem, see [SECURITY.md](SECURITY.md).

## Install

On Arch Linux or Omarchy (Python 3.14 or newer):

```bash
sudo pacman -S --needed base-devel cmake sqlite \
  qt6-base qt6-declarative qt6-svg qt6-wayland qt6-imageformats \
  qt6-multimedia qt6-multimedia-ffmpeg \
  kimageformats libheif libde265 python uv

git clone https://github.com/krthk/chitra.git && cd chitra
(cd sync && uv sync --frozen)
./bin/build

# Install into ~/.local, so Chitra shows up in your app launcher
cmake --install build --prefix ~/.local
mkdir -p ~/.local/bin && ln -sf "$PWD/sync/.venv/bin/chitra-sync" ~/.local/bin/chitra-sync
```

The last line links to this checkout, so keep it where it is. Start Chitra from the launcher and choose **Sign in to iCloud**.

If signing in fails, `chitra probe` checks your login, two-factor code and photo access in a terminal, and `chitra probe --recheck` checks the saved session. Its output includes recent filenames, so look it over before sharing it.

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
| `F` | Favorite/unfavorite the current photo or video (iCloud writes enabled) |
| `R` | Refresh library (incremental sync) |
| `Shift+R` | Pause or resume iCloud sync (also in the popup of the sidebar's sync icon) |
| `P` | Open or close Places map |
| `Alt+←` / `Alt+→`, mouse back/forward buttons | Go back or forward, as in a browser: to the photo you opened Places from, the grid position you jumped away from, the album you left |
| `I` | Show or hide photo info (hold to peek) |
| `S` | Toggle sidebar |
| `O` | Add local folder (only with experimental local folders on) |
| `D` | Diagnostics and cache usage |
| `Esc` | Fit a zoomed photo, then close the viewer, or clear selection |
| `?` | Show or hide shortcuts overlay |
| `Q` | Quit |

## Settings

Settings live in `~/.local/share/chitra/settings.ini`. They will move to `~/.config/chitra/config.toml` ([#6](https://github.com/krthk/chitra/issues/6)).

| Setting | Environment variable | What it does |
|---|---|---|
| `[cache]` `limit_gb=20` | | A fixed cache limit instead of Auto. If the disk runs low, Chitra still uses less |
| `[map]` `tile_url=…` | `CHITRA_MAP_TILE_URL` | Use your own map tile server instead of the bundled map |
| `[icloud]` `writes=true` | `CHITRA_ICLOUD_WRITES=1` | Allow changes to iCloud: favoriting for now. Off by default |
| `[experimental]` `local_folders=true` | `CHITRA_EXPERIMENTAL_LOCAL_FOLDERS=1` | Browse local folders too (`O`, or `chitra /path/to/folder`). Unfinished and on hold |

## Contributing

Bug reports and ideas are welcome. Please ask on an issue before writing a pull request; [CONTRIBUTING.md](CONTRIBUTING.md) explains why and how. To learn how Chitra works, start with [docs/architecture.md](docs/architecture.md).

## License

[MIT](LICENSE). The bundled map data and the code Chitra started from are credited in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
