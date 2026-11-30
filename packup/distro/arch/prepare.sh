#!/usr/bin/env bash
set -euo pipefail

if [ "$#" -ne 1 ]; then
    echo "Usage: prepare.sh <AUR checkout or output directory>" >&2
    exit 1
fi

recipe_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
source "$recipe_dir/PKGBUILD.in"
checksum=$(curl --fail --silent --show-error --location "${source[0]#*::}" | sha256sum)

stage_dir=$(mktemp -d)
trap 'rm -rf "$stage_dir"' EXIT
sed "s/@SHA256@/${checksum%% *}/" "$recipe_dir/PKGBUILD.in" > "$stage_dir/PKGBUILD"
(cd "$stage_dir" && makepkg --printsrcinfo > .SRCINFO)
mkdir -p "$1"
cp "$stage_dir/PKGBUILD" "$stage_dir/.SRCINFO" "$1/"
