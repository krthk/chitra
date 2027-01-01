#!/bin/bash
# Pin an Arch Linux container to one dated snapshot of the official repositories
# (archive.archlinux.org), so every CI job and every local `bin/qa --container` run
# gets the same package versions. Toolchain updates then arrive as a reviewed PR
# that bumps ci/arch-snapshot, not as a surprise on an unrelated PR.
#
# Runs as root inside an archlinux image. Packages already installed are moved to
# the snapshot's versions too (-Suu allows downgrades), so the base image tag only
# affects what is downloaded, not what ends up installed.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
snapshot="$(tr -d '[:space:]' < "$here/arch-snapshot")"
if [[ ! "$snapshot" =~ ^[0-9]{4}/[0-9]{2}/[0-9]{2}$ ]]; then
    echo "ci/arch-snapshot must be YYYY/MM/DD, got: $snapshot" >&2
    exit 1
fi

echo "Server = https://archive.archlinux.org/repos/$snapshot/\$repo/os/\$arch" > /etc/pacman.d/mirrorlist

# The archive sometimes stalls for a few seconds. Only downloads are tried again: what
# already arrived stays in pacman's cache, and the install after it reads from there.
download() {
    local attempt
    for attempt in 1 2 3; do
        pacman "$@" --downloadonly --noconfirm && return
        echo "Download $attempt of 3 from archive.archlinux.org failed." >&2
        if ((attempt < 3)); then sleep $((attempt * 10)); fi
    done
    echo "::error::archive.archlinux.org didn't deliver the packages of $snapshot in 3 tries" >&2
    exit 1
}

# The snapshot may be signed by keys newer than the base image's keyring.
download -Syy --needed archlinux-keyring
pacman -S --noconfirm --needed archlinux-keyring
download -Suu
pacman -Suu --noconfirm
mapfile -t packages < <(grep -vE '^[[:space:]]*(#|$)' "$here/packages.txt")
download -S --needed "${packages[@]}"
pacman -S --noconfirm --needed "${packages[@]}"

sed -i 's/^#en_US.UTF-8/en_US.UTF-8/' /etc/locale.gen
locale-gen > /dev/null

# Read by scripts/qa.py into every scorecard, so two runs can be compared.
printf '%s\n' "$snapshot" > /etc/chitra-ci-snapshot
pacman -Q > /etc/chitra-ci-packages.txt
