#!/bin/bash
# Build, test and install the Arch package from a source archive of this commit, the way
# a user's makepkg does. The release and nightly workflows both run this, so a change that
# breaks the package shows up the next night and not on release day.
#
# Runs as root in a throwaway Arch container with ci/packages.txt installed: it INSTALLS the
# package. makepkg refuses root, so it runs as the user named in the first argument.
# Leaves the source archive, the PKGBUILD and the package in dist/.
set -euo pipefail

builder="${1:?usage: packaging/build_arch_package.sh USER [OWNER/REPO]}"
repo="${2:-krthk/chitra}"
cd "$(dirname "$0")/.."
version=$(sed -nE 's/^project\(chitra[[:space:]]+VERSION[[:space:]]+([^[:space:])]+).*/\1/p' CMakeLists.txt | head -n 1)

mkdir -p dist
archive="dist/chitra-$version-src.tar.gz"
git archive --format=tar.gz --prefix="chitra-$version/" -o "$archive" HEAD
sed -e "s|@VERSION@|$version|g" \
    -e "s|@REPO@|$repo|g" \
    -e "s|@SHA256@|$(sha256sum "$archive" | awk '{print $1}')|g" \
    packaging/PKGBUILD.in > dist/PKGBUILD

# makepkg uses the source archive next to the PKGBUILD instead of downloading it.
# Outside the checkout, so check() sees a tree without a repository, as users do.
dir=$(su "$builder" -c 'mktemp -d')
cp dist/PKGBUILD "$dir/"
cp "$archive" "$dir/chitra-$version.tar.gz"
su "$builder" -c "cd '$dir' && makepkg"
package=$(echo "$dir/chitra-$version-"*.pkg.tar.zst)
cp "$package" dist/

pacman -U --noconfirm "$package"
chitra --version | grep -qF "chitra $version"
chitra-sync --version | grep -qF "chitra-sync $version"
chitra probe --help > /dev/null
test -f /usr/share/omarchy/icons/papercraft/chitra.svg.tpl
test -f /usr/share/omarchy/icons/arcade/chitra.svg.tpl

# AUR helpers resolve dependencies from .SRCINFO, so it may only list what the package needs.
srcinfo=$(su "$builder" -c "cd '$dir' && makepkg --printsrcinfo" | sed -n 's/^\tdepends = //p' | sort -u)
built=$(bsdtar -xOf "$package" .PKGINFO | sed -n 's/^depend = //p' | sort -u)
extra=$(comm -23 <(echo "$srcinfo") <(echo "$built"))
if [ -n "$extra" ]; then echo "::error::.SRCINFO lists dependencies the package lacks: $extra"; exit 1; fi
# uv is on this machine for the build either way, so only the list shows that users get it for search.
grep -qx uv <<< "$built" || { echo "::error::the package doesn't depend on uv, which search runs"; exit 1; }
