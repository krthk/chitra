<p align="center">
  <img src="share/chitra.svg" width="112" height="112" alt="Chitra icon">
</p>

<h1 align="center">Chitra</h1>

<p align="center">
  <strong>Your iCloud Photos library, native on Linux.</strong><br>
  A fast, keyboard-first photo browser made for Omarchy and Hyprland.
</p>

<p align="center">
  <a href="#install">Install</a> ·
  <a href="docs/guide.md">User guide</a> ·
  <a href="https://github.com/krthk/chitra/discussions">Discussions</a> ·
  <a href="https://github.com/krthk/chitra/issues/new/choose">Report a bug</a>
</p>

![Chitra's photo grid, with the sidebar on the left and the timeline rail on the right](docs/screenshot.png)

Your photos come from an iPhone and live in iCloud, but you spend your day on Linux.
Chitra puts that library on your desktop: scroll back through years of photos without
waiting, jump to any day in a keystroke, and drag a picture straight into another app.

It is a native C++ and Qt app, not a web page in a wrapper. It is built for libraries
of 300,000+ photos, uses no CPU when it has nothing to do, and keeps working offline with the
photos it has already cached.

> [!NOTE]
> **Chitra is alpha software**, developed and tested on Arch Linux with
> [Omarchy](https://omarchy.org), Hyprland and Wayland. Other desktops and
> distributions are untested. It is unofficial and not affiliated with Apple.

## Highlights

- **Your whole library at a glance.** Years, Months, Days and All Photos views, with
  a timeline to fly through a decade and smooth `Ctrl`+wheel or pinch zoom.
- **Find any photo in seconds.** Type what it shows (“boats on a canal”), a person you
  named in Apple Photos, a place, a date or the words in it, or mix them. The searching
  happens on your computer.
- **Ask your AI agent.** Chitra has a built-in [MCP server](docs/guide/cli.md#use-chitra-from-your-agent):
  Claude Code, Codex and other agents can search your library, look at photos and export
  them. They can suggest an album too, and Chitra creates it only if you confirm.
- **See where you’ve been.** **Places** puts your photos on a map that works offline.
- **A viewer worth using.** HEIC, zoom to full detail, videos and Live Photos, camera
  and exposure info, and a fullscreen slideshow.
- **Get photos out, fast.** Copy, drag into any app, or **Open With…** your editor of
  choice. Export as JPEG, PNG, TIFF, PDF or the original, at the size you pick and
  without the location if you like.
- **Tidy up without reaching for your phone.** Favorite and delete photos, make albums
  and drag photos into them, post to Shared Albums, and add new photos by dropping files
  on the window. Changes sync to iCloud.
- **Scriptable.** Search, export and sync from the
  [command line](docs/guide/cli.md), with JSON output.
- **Keyboard-first.** Everything has a key (`H` `J` `K` `L` included); press `?` for the
  full list. Works just as well with a mouse.
- **At home on your desktop.** Follows the live Omarchy theme in light and dark, and
  its icon changes with the theme. Available in 16 languages, including Arabic.

The [user guide](docs/guide.md) covers each of these in detail.

| Search by description | Viewer and photo info |
|:---:|:---:|
| ![Photos of canals and harbors, found by searching for “boats on a canal”](docs/screenshot-search.png) | ![The photo viewer with its information panel open](docs/screenshot-viewer.png) |
| **Places, an offline map** | **Light theme** |
| ![The Places map with clusters of photos](docs/screenshot-map.png) | ![Chitra in the light theme](docs/screenshot-light.png) |

## Install

**Omarchy / Arch Linux, x86_64:** paste this into a terminal.

```bash
curl -fsSL https://raw.githubusercontent.com/krthk/chitra/master/install.sh | bash
```

The [installer](install.sh) fetches the newest release (including alpha prereleases),
verifies its checksum, and installs it with `pacman`. Then open **Chitra** from your
app launcher and choose **Sign in to iCloud**. Run the same command again to update.

You need an Apple Account with iCloud Photos. If you use Advanced Data Protection,
turn on **Access iCloud Data on the Web** in your iCloud settings first.

Search needs no setup: Chitra [downloads its models](docs/guide/cli.md#getting-search-ready),
1.2 GB or more, and indexes your photos in the background.

For a per-user install, manual downloads, updating, removing, or building on Fedora,
Debian and Ubuntu, see the [install guide](docs/install.md).

**Just want a look?** Choose **Explore Sample Library** on the start screen, or run
`chitra --demo`. It opens 51 sample photos, Live Photos and a video with no Apple
Account and no network, and keeps nothing when you close it.

## Your photos stay yours

- **No telemetry and no Chitra account.** Chitra talks only to Apple, and
  downloads the models and software for search once, from Hugging Face and PyPI, unless you
  [turn that off](docs/guide/cli.md#getting-search-ready).
- **Your password goes only to Apple** and is never saved to disk.
- **iCloud stays the home of your photos.** Chitra is a cache, and an expired sign-in
  or an outage never wipes it: you can keep browsing offline. Signing out keeps it too,
  unless you choose to remove it.
- **Mass deletions wait for you.** If a sync would delete an unusually large number of
  photos, Chitra asks before removing them. Prefer it read-only? Set `writes = false`
  under `[icloud]` in its [settings](docs/guide/settings.md#configuration).
- **No background daemon.** Chitra checks for new photos when you switch to its window,
  press `R` or ask it through an agent or a command, and never polls. Work still running when you close the window
  is finished first ([or not, if you prefer](docs/guide/icloud.md#after-you-close-the-window)).

Chitra reaches iCloud through Apple's private web services (via
[pyicloud](https://github.com/timlaing/pyicloud)), which Apple can change or block
without notice. Keep an independent backup of your photos. Cached photos are stored
unencrypted on disk; the [privacy details](docs/guide/settings.md#privacy-and-account-security)
say exactly what is kept where.

## Learn more

- **[User guide](docs/guide.md):** every feature, the full list of
  [keyboard shortcuts](docs/guide/shortcuts.md#keyboard-and-mouse),
  [settings](docs/guide/settings.md#configuration) and
  [troubleshooting](docs/guide/settings.md#troubleshooting-and-feedback).
- **[Install guide](docs/install.md):** all the ways to install, update and remove
  Chitra, and how to [build from source](docs/install.md#build-from-source).
- **Questions and ideas:** [GitHub Discussions](https://github.com/krthk/chitra/discussions).
  Found a bug? [Report it](https://github.com/krthk/chitra/issues/new/choose).
  Security issue? Follow [SECURITY.md](SECURITY.md).

## Contributing

Bug reports, documentation fixes and focused contributions are welcome. Please discuss
code changes in an issue first; issues marked
[`help wanted`](https://github.com/krthk/chitra/labels/help%20wanted) are ready to pick
up. Start with [CONTRIBUTING.md](CONTRIBUTING.md), then the
[architecture](docs/architecture.md) and [product scope](docs/product.md).

## License

Chitra is [MIT licensed](LICENSE). Bundled GeoNames data is licensed under
[CC BY 4.0](https://creativecommons.org/licenses/by/4.0/); Natural Earth data is public
domain. Screenshots and the sample library use
[CC0 1.0](https://creativecommons.org/publicdomain/zero/1.0/) photographs and videos
listed in [fixtures/cc0/manifest.json](fixtures/cc0/manifest.json). The portraits in the
guide are [public domain paintings](fixtures/portraits/manifest.json). Qt, `libheif` and
other dependencies keep their own licenses; see the
[third-party notices](THIRD_PARTY_NOTICES.md).

Chitra is not affiliated with, endorsed by, or supported by Apple. Apple, iCloud,
iPhone and Apple Photos are trademarks of Apple Inc.
