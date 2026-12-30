# Installing Chitra

Prebuilt releases are for **Arch Linux and Omarchy on x86_64**. On other
distributions and CPU architectures, [build from source](#build-from-source).

Before you sign in, you need an Apple Account with iCloud Photos turned on. If you use
Advanced Data Protection, turn on **Access iCloud Data on the Web** in your iCloud
settings.

- [Install a release](#install-a-release)
- [Set up search](#set-up-search)
- [Update](#update)
- [Remove](#remove)
- [Build from source](#build-from-source)

## Install a release

**Omarchy / Arch Linux, x86_64:** paste this into a terminal:

```bash
curl -fsSL https://raw.githubusercontent.com/krthk/chitra/master/install.sh | bash
```

The [installer](../install.sh) downloads the newest release, **including alpha
prereleases**, verifies its SHA-256 checksum, and uses `sudo pacman -U` to install
Chitra and its runtime dependencies. Review pacman's confirmation when prompted.
Use an up-to-date system with `curl`, `python3` and `sudo` available.

Open **Chitra** from your app launcher or run `chitra`, then choose **Sign in to
iCloud**. The installer leaves sign-in to you. Launching Chitra while it is already
running brings the open window forward instead of starting a second copy.

### Per-user install

On the same systems, this installs Chitra in `~/.local` instead. It verifies the
release archive and uses pacman only for system dependencies:

```bash
curl -fsSL https://raw.githubusercontent.com/krthk/chitra/master/install.sh | bash -s -- --user
```

Add `~/.local/bin` to your `PATH` to run `chitra` from a terminal.

### Let your coding agent install it

Copy this prompt into Codex, Claude Code, or your preferred coding agent:

```text
Install the newest release of Chitra from https://github.com/krthk/chitra/releases (including alpha prereleases). Check my Linux distribution and CPU architecture, choose a compatible package, verify it against the release's SHA256SUMS.txt, install it with its runtime dependencies, and tell me how to launch it. Preserve an existing per-user install location. If no release supports my system, explain the source-build option before proceeding. Leave iCloud sign-in to me.
```

### Manual download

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

## Set up search

To search by description, by the text in photos or by person, Chitra needs
[`uv`](https://docs.astral.sh/uv/). The per-user install includes it. For the Arch package, add it:

```bash
sudo pacman -S --needed uv
```

Chitra then gets search ready in the background. It downloads about 1.2 GB of models and software, and up to
2.4 GB more with an NVIDIA graphics card. Indexing a large library can take hours, and you can use
Chitra meanwhile. [Getting search ready](guide/cli.md#getting-search-ready) says what it downloads and how to
limit it.

## Update

Run the same one-line command again, or repeat your manual install. It updates the Chitra you
have, also a per-user install. Your settings, sign-in and cached photos stay. The installer does
not add an automatic update service.

Chitra's sync only works with the Python minor version it was installed with, such as
3.14. When Arch moves to the next one:

- **Arch package:** `pacman` stops the system update because `chitra` needs the older
  Python. Run `sudo pacman -R chitra`, update the system, then install Chitra again. If the newest
  release still needs the older Python, [build the package](#manual-download) from its `PKGBUILD`.
- **Archive:** run `install.sh` again after the update.

## Remove

To remove the Arch package, run `sudo pacman -Rs chitra`. To remove an archive install:

```bash
rm -rf ~/.local/bin/chitra ~/.local/bin/chitra-sync ~/.local/lib/chitra \
  ~/.local/share/licenses/chitra ~/.local/share/applications/chitra.desktop \
  ~/.local/share/icons/hicolor/scalable/apps/chitra.svg \
  ~/.local/share/chitra/demo ~/.local/share/chitra/index
```

Both keep your data. To delete that too, sign out in Chitra first (the cloud in the sidebar, **Sign Out…**), then run
`rm -rf ~/.local/share/chitra ~/.cache/chitra ~/.local/state/chitra "${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/chitra"`. Photos in iCloud are not affected.

## Build from source

Chitra requires Qt 6 (6.5 or newer; 6.9+ recommended), SQLite 3, Python 3.12 or newer,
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

Optional runtime package: `xdg-desktop-portal` with a backend for your desktop, such as
`xdg-desktop-portal-gtk` or `-kde`, for the Export, Import… and Open with… dialogs.

To build only the application without the test suite:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF && cmake --build build
```

### Other Linux distributions

These dependency lists are community-tested.

**Fedora 41+:**

```bash
sudo dnf install git gcc-c++ cmake pkgconf-pkg-config sqlite-devel \
  qt6-qtbase-devel qt6-qtdeclarative-devel qt6-qtsvg-devel qt6-qtmultimedia \
  qt6-qtimageformats qt6-qtwayland kf6-kimageformats libheif-devel tomlplusplus-devel python3
# For HEIC/H.265 video decoding, also install libheif-freeworld and ffmpeg from RPM Fusion.
# Install uv from astral.sh.
```

**Debian 13 / Ubuntu 24.04+:**

```bash
sudo apt install git build-essential cmake pkg-config libsqlite3-dev \
  qt6-base-dev qt6-declarative-dev qt6-svg-dev qt6-wayland \
  qml6-module-qtquick-controls qml6-module-qtquick-layouts qml6-module-qtmultimedia \
  qt6-image-formats-plugins kimageformat6-plugins libheif-dev libtomlplusplus-dev python3
# Ubuntu 24.04 ships libheif 1.17 (tiled HEIC zoom uses whole-image decode); install uv from astral.sh.
```

On GNOME Wayland, installing `qadwaitadecorations-qt6` (if packaged by your distro)
gives Qt windows a matching titlebar.

### Run or install your build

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
verification, see [Contributing](../CONTRIBUTING.md) and the [QA guide](qa.md).
