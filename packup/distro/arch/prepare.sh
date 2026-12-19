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
while read -r sha256 path; do
    file=${path//\//-}
    printf "source+=('%s::https://github.com/%s')\nnoextract+=('%s')\nsha256sums+=('%s')\n" "$file" "$path" "$file" "$sha256"
done < "$recipe_dir/../cpm.sha256" > "$stage_dir/cpm"
sed -e "s/@SHA256@/${checksum%% *}/" -e "/^sha256sums=/r $stage_dir/cpm" "$recipe_dir/PKGBUILD.in" > "$stage_dir/PKGBUILD"
(cd "$stage_dir" && makepkg --printsrcinfo > .SRCINFO)
mkdir -p "$1"
cp "$stage_dir/PKGBUILD" "$stage_dir/.SRCINFO" "$1/"
