# Configuration, privacy, and troubleshooting

Part of the [Chitra user guide](../guide.md).

## Configuration

Change settings in **Preferences** (`Ctrl+,`, or **Chitra ▾ → Preferences** in the
sidebar). The Chitra menu holds, in order: Preferences, Keyboard Shortcuts,
[Connect AI Agents](cli.md#use-chitra-from-your-agent), Diagnostics, About Chitra (with the
version beside it) and Quit.

Preferences is one page under four headings: **Library** (the cache limit, downloading
previews ahead of time and changes to iCloud), **Viewing** (the view Chitra opens in, muted videos,
and the slideshow), **Search** (how search gets ready, and [more accurate search](search.md#best-matches)) and
**Diagnostics** ([recording](#recording-how-chitra-performs)). The list on
the left jumps to a heading and follows as you scroll.

Settings live in `~/.config/chitra/config.toml` (or under `$XDG_CONFIG_HOME`), a TOML
file you can also edit by hand and keep with your dotfiles:

```toml
[cache]
limit_gb = 20
```

- **Precedence:** an environment variable wins over the file, and the file wins over
  the default. A setting an environment variable sets can't be changed in Preferences.
- **When changes apply:** the cache limit, the slideshow interval and the search settings apply as soon as
  you save; the other settings take effect at the next start.
- **Mistakes:** a setting Chitra can't use is listed in Diagnostics (`D`) and keeps its
  default. A file with a TOML syntax error isn't used until it's fixed, and the settings
  in force stay. iCloud writes fail safe: if Chitra can't read the file, or can't use
  its `writes` line, it reads writes as off.
- **Editing in Preferences** saves to the same file, changing only the line of the
  setting you changed and keeping your comments. The arrow beside a setting you have
  changed (**Reset to default**) removes its line from the file so the default applies again.
  **Open Config File** opens the file in your text editor, first creating it from
  `chitra config --print-defaults` if you don't have one yet; an existing file is never
  replaced.
- **Older versions:** settings from `settings.ini` move to `config.toml` on the first
  start.

`chitra config --print-defaults` prints a commented `config.toml` with every setting at
its default, what it does and its environment variable, then exits without opening the
window. Every setting in it is commented out, so you can save it as your `config.toml`
and uncomment only what you change: the rest keeps following Chitra's defaults.

| Setting | Environment variable | What it does |
|---|---|---|
| `[cache]` `limit_gb = 20` | | A fixed cache limit in GB instead of Auto. If the disk runs low, Chitra still uses less |
| `[cache]` `prepare_previews = false` | | Don't download small previews ahead of time. They make photos appear faster as you scroll |
| `[slideshow]` `interval_s = 10` | | Seconds each photo stays on screen in a slideshow (`Shift+S`): 5 by default, from 1 to 600 |
| `[icloud]` `writes = false` | `CHITRA_ICLOUD_WRITES=0` | Allow changes to iCloud: favoriting, moving photos to Recently Deleted, uploading photos and editing albums. On by default; `false` makes Chitra read-only |
| `[icloud]` `work_after_close = false` | `CHITRA_WORK_AFTER_CLOSE=0` | [Finish a running sync, uploads and getting search ready](icloud.md#after-you-close-the-window) after the window closes. On by default |
| `[diagnostics]` `record = true` | `CHITRA_RECORD=1` | [Keep a record](#recording-how-chitra-performs) of what you do in Chitra and how fast it responds, on this computer only. Off by default. Applies at the next start |
| `[viewer]` `videos_start_muted = true` | `CHITRA_VIDEOS_START_MUTED=1` | Start videos and Live Photos muted. If you mute or unmute in the viewer (`M`), that choice lasts until you quit |
| `[grid]` `default_view = "months"` | `CHITRA_GRID_VIEW=months` | The grid view Chitra opens in: `years`, `months`, `days` (default) or `all`. Keys `1`-`4` switch views afterwards without changing it. Applies at the next start |
| `[search]` `index = "manual"` | `CHITRA_SEARCH_INDEX=manual` | How [search gets ready](cli.md#getting-search-ready): `auto` (default: by itself while Chitra is open, downloading the photos it needs for it from iCloud), `local` (by itself, without downloading photos) or `manual` (only when you start it) |
| `[search]` `check = true` | `CHITRA_SEARCH_CHECK=1` | [More accurate search](search.md#best-matches): a larger model looks at the best results of a description again, and the clear matches come first. Off by default. Preferences shows it only on a computer with a compatible NVIDIA graphics card (GTX 16 or RTX 20 series or newer, about 4.5 GB of graphics memory, driver 580 or newer) whose photos are indexed, or while it is on. Downloads 4.3 GB, and again if a later Chitra needs another model; turning it off in Preferences deletes that. Here it only turns it off: to remove the download too, or what a deletion left, delete the folder `models/qwen3-vl-reranker-2b` in Chitra's data directory (`~/.local/share/chitra`) |
| | `CHITRA_MCP_MAX_READ_MB=7` | The largest file, in MiB, that `chitra mcp` sends an agent through its connection: 50 by default, from 1 to 50. `chitra mcp --max-read-mb 7` sets it for one server and wins. See [An agent on another computer](cli.md#an-agent-on-another-computer) |
| | `CHITRA_OFFLINE=1` | Start offline without launching `chitra-sync` |
| | `CHITRA_SYNC_BIN=/path/to/chitra-sync` | Override the path to the `chitra-sync` sidecar binary |

## Privacy and account security

Chitra has no telemetry and requires no Chitra account. Network requests go only to
Apple, through the `chitra-sync` sidecar, which uses Apple's private web services via
[pyicloud](https://github.com/timlaing/pyicloud). Apple can change or block them
without notice, so keep an independent backup of your photos.

The exception is [getting search ready](cli.md#getting-search-ready), which downloads the models from Hugging Face and
the software that runs them from PyPI. So does [more accurate search](search.md#best-matches), if you turn that on.
Nothing about you or your photos is sent to either. **Preferences → Search → Manual** turns the first off.

- Your password is sent only to Apple and is not saved to disk. The sync process can
  retain it in memory until it exits.
- Session cookies live in `~/.local/share/chitra/icloud-session`. Treat this directory
  like a password. Chitra restricts its permissions to your user. Your Apple ID is
  saved there too.
- Photos and metadata, including the names of people and the small face pictures iCloud keeps
  of them, are stored **unencrypted** in `~/.cache/chitra` and
  `~/.local/share/chitra`.
- [Recording how Chitra performs](#recording-how-chitra-performs), when you turn it on, keeps what you
  click, type and search for, with the names of photos and albums, in `~/.local/state/chitra/recording`.
  What you type as your password or a verification code is never kept. The record never leaves your computer
  unless you share it.
- Signing out removes the local session and saved Apple ID. It keeps the library for
  offline browsing unless you choose [Remove it](icloud.md#syncing-with-icloud).

Report vulnerabilities privately using [SECURITY.md](../../SECURITY.md). Before sharing
logs or screenshots, remove account identifiers, personal photos, filenames, album
names and locations. Never share session files.

## Troubleshooting and feedback

In the app, open **Diagnostics & Cache** (`D`) to inspect cache usage or copy redacted
diagnostics for a bug report.

Useful CLI commands:

- `chitra --version`: print the app version and build commit.
- `chitra --demo`: explore the sample library without signing in (nothing is kept).
- `chitra --help`: list CLI commands and probe options (see also
  [Search from the command line](cli.md#search-from-the-command-line) and
  [Export and show photos](cli.md#export-and-show-photos)).
- `chitra probe` (`--apple-id`, `--recheck`, `--samples`, `--json`): verify
  authentication, two-factor codes, and CloudKit Photos access in a terminal. Probe
  output can contain recent filenames; review it before sharing.

For questions, distro setup help, or early feedback, use
[GitHub Discussions](https://github.com/krthk/chitra/discussions). For bugs,
[open a bug report](https://github.com/krthk/chitra/issues/new/choose) with your
version, desktop environment, and steps to reproduce. Check existing issues first. Use
synthetic photos when possible.

### Recording how Chitra performs

To help find slow spots and bugs, Chitra can keep a record of how you use it and how fast it responds: what
you click and type, each wait for a photo, stutters while scrolling, messages it showed and its memory use. Turn on
**Record how Chitra performs** under **Diagnostics** in Preferences, or set `record = true` under `[diagnostics]`
in [Configuration](#configuration), and restart Chitra. The record stays in `~/.local/state/chitra/recording`
(`$XDG_STATE_HOME/chitra/recording` if you set `XDG_STATE_HOME`, or `$CHITRA_RECORD_DIR` if you set that);
nothing is sent anywhere. While recording is on, files older than 90 days are deleted each time Chitra starts.
Turning it off keeps what was recorded until you delete it. Quit Chitra first, then delete that folder (the one you
set, if you changed it) and what a crash may have left unsaved:
`rm -rf ~/.local/state/chitra/recording "${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/chitra"`.

The record covers sync too: how long each sync took, what iCloud was slow to answer or refused, photos it couldn't
read, and downloads that failed, also while sync and uploads go on after you close the window, and during
indexing after it closes. What sync records never includes your password, Apple ID or sign-in.

When something feels wrong, press `!`: the moment is marked, so whoever reads the record looks there first.
`python3 scripts/recording_report.py`, from a copy of Chitra's source, prints a summary of the record.
