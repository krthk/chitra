#!/usr/bin/env bash
# Install a verified prebuilt release on Omarchy / Arch Linux x86_64.
# Keep execution inside main so a partial download cannot start installation.
set -euo pipefail

die() { printf 'Chitra: %s\n' "$*" >&2; exit 1; }

main() {
    local mode=package
    if [[ ${1:-} == --help ]]; then
        printf '%s\n' 'Install the newest Chitra release (including alpha prereleases), or update to it.' \
            'Requires Omarchy / Arch Linux x86_64, curl, python3 and an interactive terminal.' \
            'Usage: bash install.sh [--user]' \
            'Default: install the prebuilt package with pacman, or update a per-user install.' \
            '--user: install the archive under ~/.local; pacman supplies system dependencies.'
        return
    fi
    if [[ ${1:-} == --user ]]; then mode=user; shift; fi
    [[ $# == 0 ]] || die 'Unknown argument. Use --help for usage.'
    [[ $(uname -s) == Linux && $(uname -m) == x86_64 ]] || \
        die 'Prebuilt releases require Linux x86_64. See https://github.com/krthk/chitra/blob/master/docs/install.md#build-from-source'
    command -v pacman >/dev/null && pacman -Q archlinux-keyring >/dev/null 2>&1 || \
        die 'This installer requires Omarchy / Arch Linux. See https://github.com/krthk/chitra/blob/master/docs/install.md#build-from-source'
    [[ $(id -u) != 0 ]] || die 'Run this installer as your normal user; it uses sudo only for pacman.'
    for tool in curl python3 sha256sum sudo; do
        command -v "$tool" >/dev/null || die "Missing $tool. Install it with pacman, then run this command again."
    done
    # The release archive was installed here with --user: update that, not add a second copy.
    if [[ -f ${PREFIX:-$HOME/.local}/lib/chitra/sync/uv.lock ]] && ! pacman -Q chitra >/dev/null 2>&1; then
        mode=user
    fi
    if [[ $mode == user ]]; then
        command -v tar >/dev/null || die 'Missing tar. Install it with pacman, then retry.'
    fi

    local workdir release tag artifact base file
    workdir=$(mktemp -d)
    # Quote the path now: this local is no longer in scope when EXIT runs.
    trap "$(printf 'rm -rf -- %q' "$workdir")" EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM

    printf '%s\n' 'Finding the newest Chitra release (including alpha prereleases)…'
    curl --fail --silent --show-error --location --proto '=https' --proto-redir '=https' \
        --connect-timeout 15 --max-time 60 \
        'https://api.github.com/repos/krthk/chitra/releases?per_page=100' \
        --output "$workdir/releases.json" || die 'Could not fetch releases. Check your connection and try again.'
    release=$(python3 - "$workdir/releases.json" "$mode" <<'PY'
import json
import re
import sys

try:
    releases = json.load(open(sys.argv[1], encoding="utf-8"))
    published = [r for r in releases if not r["draft"] and r.get("published_at")]
    if not published:
        raise ValueError("No published release is available. See https://github.com/krthk/chitra/releases")
    release = max(published, key=lambda r: r["published_at"])
    tag = release["tag_name"]
    if not re.fullmatch(r"v[0-9]+\.[0-9]+\.[0-9]+", tag):
        raise ValueError("Unsupported release tag. See https://github.com/krthk/chitra/releases")
    names = [a["name"] for a in release["assets"]]
    if sys.argv[2] == "user":
        artifacts = [n for n in names if n == f"chitra-{tag[1:]}-arch-x86_64.tar.gz"]
    else:
        artifacts = [n for n in names if re.fullmatch(
            r"chitra-" + re.escape(tag[1:]) + r"-[0-9]+-x86_64\.pkg\.tar\.zst", n)]
    if len(artifacts) != 1 or "SHA256SUMS.txt" not in names:
        raise ValueError("Release has no unique Arch x86_64 download and checksums. See https://github.com/krthk/chitra/releases")
    print(tag, artifacts[0])
except (ValueError, KeyError, TypeError) as error:
    sys.exit(f"Chitra: Could not select a release: {error}")
PY
    ) || die 'Release lookup failed; nothing was installed.'
    read -r tag artifact <<< "$release"
    base="https://github.com/krthk/chitra/releases/download/$tag"
    printf 'Downloading Chitra %s…\n' "$tag"
    for file in "$artifact" SHA256SUMS.txt; do
        curl --fail --silent --show-error --location --proto '=https' --proto-redir '=https' \
            --connect-timeout 15 --max-time 600 "$base/$file" \
            --output "$workdir/$file" || die 'Download failed; nothing was installed. Run this command again to retry.'
    done

    # Verify only the selected download; the manifest also lists other artifacts.
    python3 - "$workdir/SHA256SUMS.txt" "$artifact" > "$workdir/download.sha256" <<'PY'
import re
import sys

lines = [line.rstrip("\n") for line in open(sys.argv[1], encoding="utf-8")]
entries = [line for line in lines if re.fullmatch(
    r"[0-9a-fA-F]{64} [ *]" + re.escape(sys.argv[2]), line)]
if len(entries) != 1:
    sys.exit("Chitra: Missing or ambiguous download checksum; nothing was installed.")
print(entries[0])
PY
    (cd "$workdir" && sha256sum --strict --check download.sha256) || \
        die 'Checksum verification failed; nothing was installed. Run this command again to retry.'

    # curl | bash consumes stdin. Give sudo/pacman the terminal for their prompts.
    if [[ $mode == package ]]; then
        printf '%s\n' 'Installing with pacman. Review its dependency and install confirmation below.'
        sudo pacman -U -- "$workdir/$artifact" </dev/tty || \
            die 'pacman did not complete. Resolve the reported error and run this command again.'
        # Omarchy draws app icons in the theme's colors only when the theme or icon set
        # changes; draw Chitra's now. Best effort: the packaged icon shows if this fails.
        if command -v omarchy-theme-set-icons >/dev/null; then
            omarchy-theme-set-icons >/dev/null 2>&1 || true
        fi
        printf '%s\n' 'Installed Chitra. Open it from your app launcher or run: chitra'
    else
        printf '%s\n' 'Installing system dependencies with pacman, then Chitra for your user.'
        sudo pacman -S --needed -- hicolor-icon-theme sqlite python uv \
            qt6-base qt6-declarative qt6-svg qt6-wayland qt6-imageformats \
            qt6-multimedia qt6-multimedia-ffmpeg kimageformats libheif libde265 </dev/tty || \
            die 'Dependency installation did not complete. Resolve the reported error and retry.'
        tar -xzf "$workdir/$artifact" -C "$workdir" || die 'Could not extract the release archive.'
        bash "$workdir/chitra-${tag#v}-arch-x86_64/install.sh" || \
            die 'Per-user installation did not complete. Resolve the reported error and retry.'
        printf 'Installed Chitra. Open it from your app launcher or run: %s/bin/chitra\n' "${PREFIX:-$HOME/.local}"
        printf '%s\n' 'For the chitra command, add that bin directory to your PATH.'
    fi
    printf '%s\n' 'Choose Sign in to iCloud in the app when you are ready.'
}

main "$@"
