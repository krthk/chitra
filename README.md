<p align="center">
  <img src="share/chitra.svg" width="112" height="112" alt="Chitra icon">
</p>

<h1 align="center">Chitra</h1>

<p align="center">
  <strong>Your iCloud Photos library, native on Linux.</strong><br>
  A fast, keyboard-first photo app made for Omarchy and Hyprland.
</p>

<p align="center">
  <a href="#install">Install</a> ·
  <a href="docs/guide.md">User guide</a> ·
  <a href="https://github.com/krthk/chitra/discussions">Discussions</a> ·
  <a href="https://github.com/krthk/chitra/issues/new/choose">Report a bug</a>
</p>

![Chitra's photo grid, with albums on the left and a timeline on the right](docs/screenshot.png)

You take photos on an iPhone and work on Linux. Chitra brings your iCloud library to that
desktop, from the picture you just took to the ones from ten years ago. It is a native C++
and Qt app, built for libraries of 300,000 photos and more.

> [!NOTE]
> **Chitra is alpha software**, developed and tested on Arch Linux with
> [Omarchy](https://omarchy.org), Hyprland and Wayland. Other desktops and
> distributions are untested. It is unofficial and not affiliated with Apple.

## Describe a photo to find it

![Nine photos of canals and harbors, found by searching for “boats on a canal”](docs/screenshot-search.png)

Type what you remember. Add a person, a place or a year to narrow it down
(`Anna Japan 2019 snow`), or use quotes to find the words on a sign, a receipt or a
screenshot. Search runs on your computer, and your photos and searches stay there.
[More about search](docs/guide/search.md)

| Start from a person, a place or a date | Browse a map that works offline |
|---|---|
| ![People, places and years to choose from, under the search field](docs/screenshot-shelf.png) | ![The Places map with groups of photos](docs/screenshot-map.png) |

## Open it, then use it anywhere

Zoom into HEIC photos at full detail, and play videos and Live Photos. Copy a photo, drag it
into another app, or export it as a JPEG, PNG, TIFF, PDF or the original. Everything works
from the keyboard. Chitra follows your Omarchy theme and comes in 16 languages.

| Camera, exposure and location | Light themes too |
|---|---|
| ![The photo viewer with its information panel open](docs/screenshot-viewer.png) | ![Chitra in a light theme](docs/screenshot-light.png) |

## Tidy up without your phone

Favorite photos, delete them, sort them into albums, and drop files on the window to upload
them. The changes sync to your iPhone and your other devices. You can also
[make Chitra read-only](docs/guide/icloud.md#making-changes-in-icloud).

## Ask your AI agent

Connect Claude Code or Codex with `chitra mcp --setup`, then ask for “an album of our spring
in Japan”. Chitra shows you the agent's picks and creates nothing until you agree. Agents
can't edit or delete photos. What they read goes to the company that runs the model.
[More about agents](docs/guide/cli.md#use-chitra-from-your-agent)

![Chitra asking whether to create an album an agent proposed](docs/screenshot-album.png)

## Install

**Omarchy / Arch Linux, x86_64:** paste this into a terminal.

```bash
curl -fsSL https://raw.githubusercontent.com/krthk/chitra/master/install.sh | bash
```

The [installer](install.sh) downloads the newest release (alpha prereleases included), verifies
its checksum and installs it with `pacman`. Open **Chitra** from your app launcher and choose **Sign in to
iCloud**. If you use Advanced Data Protection, first turn on **Access iCloud Data on the Web**
in your iCloud settings.

To search by description, text or person, also install `uv` (`sudo pacman -S uv`). Chitra then
[downloads the search models](docs/guide/cli.md#getting-search-ready), 1.2 GB or more, and indexes
your photos in the background.

**Just want a look?** Run `chitra --demo`, or choose **Explore Sample Library** on the start
screen. It needs no Apple Account and keeps nothing when you close it.

The [install guide](docs/install.md) covers updating, removing, and building on Fedora, Debian
and Ubuntu.

## Your photos stay yours

- **No telemetry and no Chitra account.** Your password goes only to Apple and is never saved
  to disk.
- **iCloud stays the home of your photos.** An outage or an expired sign-in doesn't remove what
  Chitra has downloaded, and you can browse it offline. If a sync would delete an unusually
  large number of photos, Chitra asks you first.
- **No background daemon.** Chitra syncs when you switch to its window or an agent reads your
  library, never on a timer. When you close it, it finishes the work under way and exits.

Chitra uses Apple's private web services (via
[pyicloud](https://github.com/timlaing/pyicloud)), which Apple can change or block without
notice, so keep an independent backup. Downloaded photos are stored unencrypted on your disk.
[What is kept where](docs/guide/settings.md#privacy-and-account-security)

## Help and contributing

The [user guide](docs/guide.md) covers every feature,
[shortcut](docs/guide/shortcuts.md#keyboard-and-mouse) and
[setting](docs/guide/settings.md#configuration). Ask questions in
[Discussions](https://github.com/krthk/chitra/discussions), and
[report bugs](https://github.com/krthk/chitra/issues/new/choose) as issues. For security
problems, follow [SECURITY.md](SECURITY.md).

Please discuss code changes in an issue before you write them. Start with
[CONTRIBUTING.md](CONTRIBUTING.md), then the [architecture](docs/architecture.md) and
[product scope](docs/product.md).

## License

Chitra is [MIT licensed](LICENSE). Bundled GeoNames data is licensed under
[CC BY 4.0](https://creativecommons.org/licenses/by/4.0/); Natural Earth data is public
domain. Screenshots and the sample library use
[CC0 1.0](https://creativecommons.org/publicdomain/zero/1.0/) photographs and videos
listed in [fixtures/cc0/manifest.json](fixtures/cc0/manifest.json); the portraits are
[public domain paintings](fixtures/portraits/manifest.json). Qt, `libheif` and
other dependencies keep their own licenses; see the
[third-party notices](THIRD_PARTY_NOTICES.md).

Chitra is not affiliated with, endorsed by, or supported by Apple. Apple, iCloud,
iPhone and Apple Photos are trademarks of Apple Inc.
