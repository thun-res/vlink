#!/usr/bin/env bash

SHELL_DIR=$(cd "$(dirname "${BASH_SOURCE:-$0}")" && pwd)

([ -z "$1" ] || [ "$1" = "-h" ] || [ "$1" = "--help" ]) && echo -e "Usage: \n  update_version.sh {version}" && exit 0

NEW_VER="$1"
ROOT_DIR=$(cd "$SHELL_DIR/.." && pwd)

README_CN="$ROOT_DIR/README.md"
README_EN="$ROOT_DIR/README.en.md"
VERSION_TXT="$ROOT_DIR/version.txt"
VERSION_H="$ROOT_DIR/include/vlink/version.h"
CONANFILE="$ROOT_DIR/conanfile.py"
VCPKG_JSON="$ROOT_DIR/vcpkg.json"
CHANGELOG="$ROOT_DIR/CHANGELOG.md"
DISTRO_DIR="$ROOT_DIR/packup/distro"
ARCH_RECIPE="$DISTRO_DIR/arch/PKGBUILD.in"
DEB_CONTROL="$DISTRO_DIR/debian/control"
DEB_CHANGELOG="$DISTRO_DIR/debian/changelog"
RPM_SPEC="$DISTRO_DIR/fedora/vlink.spec"
YOCTO_DIR="$ROOT_DIR/tools/meta-vlink"
YOCTO_RECIPE="$YOCTO_DIR/recipes-connectivity/vlink/vlink_${NEW_VER}.bb"

function _ver_to_num() {
    local part='(0|[1-9][0-9]{0,2})'
    [[ $1 =~ ^$part\.$part\.$part$ ]] || return 1
    local major=${BASH_REMATCH[1]} minor=${BASH_REMATCH[2]} patch=${BASH_REMATCH[3]}
    (( major <= 255 && minor <= 255 && patch <= 255 )) || return 1
    echo $((major * 1000000 + minor * 1000 + patch))
}

NEW_NUM=$(_ver_to_num "$NEW_VER") || { echo "Error: expected X.Y.Z, each component 0-255 without leading zeros" >&2; exit 1; }
IFS=. read -r NEW_MAJOR NEW_MINOR NEW_PATCH <<< "$NEW_VER"

CUR_VER=$(cat "$VERSION_TXT")
CUR_VER=${CUR_VER%$'\r'}
CUR_NUM=$(_ver_to_num "$CUR_VER") || { echo "Error: malformed current version in $VERSION_TXT" >&2; exit 1; }
CUR_YOCTO_RECIPE="$YOCTO_DIR/recipes-connectivity/vlink/vlink_${CUR_VER}.bb"

for f in "$README_CN" "$README_EN" "$VERSION_TXT" "$VERSION_H" "$CONANFILE" "$CHANGELOG" \
    "$ARCH_RECIPE" "$DEB_CONTROL" "$DEB_CHANGELOG" "$RPM_SPEC" "$CUR_YOCTO_RECIPE" "$YOCTO_DIR/README.md"; do
    [ -f "$f" ] && continue
    echo -e "\nError: file not found: $f\n" && exit 1
done

NEW_RUNTIME="libvlink${NEW_MAJOR}.${NEW_MINOR}"

if [ "$NEW_NUM" -le "$CUR_NUM" ]; then
    echo -e "\n=== WARNING ===\n"
    [ "$NEW_NUM" -eq "$CUR_NUM" ] && echo "new version $NEW_VER is the same as current version $CUR_VER"
    [ "$NEW_NUM" -lt "$CUR_NUM" ] && echo "new version $NEW_VER is lower than current version $CUR_VER (downgrade)"
    read -r -p "continue anyway? [y/N] " ans
    case "$ans" in
        [yY] | [yY][eE][sS]) ;;
        *) echo -e "\nAborted, no files modified.\n" && exit 1 ;;
    esac
fi

TODAY=$(date +%Y/%m/%d)

function _update_file() (
    local file="$1" tmp
    shift
    tmp=$(mktemp "${file}.tmp.XXXXXX") || exit 1
    trap 'rm -f "$tmp"' EXIT
    cp -p "$file" "$tmp" && "$@" < "$file" > "$tmp" && mv -f "$tmp" "$file"
)

echo -e "\n=== UPDATE VERSION ($CUR_VER -> $NEW_VER) ===\n"

(
    set -e
    if ! grep -qxF "pkgver=$NEW_VER" "$ARCH_RECIPE"; then
        _update_file "$ARCH_RECIPE" sed -E "s/^pkgver=.*/pkgver=$NEW_VER/; s/^pkgrel=.*/pkgrel=1/"
    fi
    _update_file "$DEB_CONTROL" sed -E "s/(^|[[:space:],])libvlink[0-9]+\.[0-9]+([[:space:],]|$)/\1$NEW_RUNTIME\2/g"
    if ! head -n 1 "$DEB_CHANGELOG" | grep -qF "vlink ($NEW_VER-"; then
        _update_file "$DEB_CHANGELOG" awk -v ver="$NEW_VER" -v date="$(LC_ALL=C date '+%a, %d %b %Y %T %z')" '
            BEGIN {
                printf "vlink (%s-1) unstable; urgency=medium\n\n  * New upstream release.\n\n", ver
                printf " -- Thun Lu <thun.lu@zohomail.cn>  %s\n\n", date
            }
            { print }'
    fi
    if [ "$(awk '/^Version:/ {print $2}' "$RPM_SPEC")" != "$NEW_VER" ]; then
        _update_file "$RPM_SPEC" awk -v ver="$NEW_VER" -v date="$(LC_ALL=C date '+%a %b %d %Y')" '
            /^Version:/ { sub(/[^[:space:]]+$/, ver) }
            /^Release:/ { sub(/[^[:space:]]+$/, "1%{?dist}") }
            { print }
            /^%changelog$/ { printf "* %s Thun Lu <thun.lu@zohomail.cn> - %s-1\n- New upstream release\n\n", date, ver }'
    fi
    if [ "$CUR_VER" != "$NEW_VER" ]; then
        mv "$CUR_YOCTO_RECIPE" "$YOCTO_RECIPE"
        _update_file "$YOCTO_DIR/README.md" sed "s/VLink ${CUR_VER//./\\.} 层/VLink $NEW_VER 层/"
    fi
    grep -qF "VLink $NEW_VER 层" "$YOCTO_DIR/README.md"
    grep -qxF "pkgver=$NEW_VER" "$ARCH_RECIPE"
    grep -qxF "Package: $NEW_RUNTIME" "$DEB_CONTROL"
    head -n 1 "$DEB_CHANGELOG" | grep -qF "vlink ($NEW_VER-"
    grep -q "^Version:[[:space:]]*${NEW_VER//./\\.}$" "$RPM_SPEC"
)
[ $? -eq 0 ] || exit 1
echo "  $ARCH_RECIPE"
echo "  $DEB_CONTROL"
echo "  $DEB_CHANGELOG"
echo "  $RPM_SPEC"
echo "  $YOCTO_RECIPE"
echo "  $YOCTO_DIR/README.md"

for r in "$README_CN" "$README_EN"; do
    _update_file "$r" sed -E "s#(badge/version-v)[0-9]+\.[0-9]+\.[0-9]+(-[a-z]+\.svg)#\1${NEW_VER}\2#g" || exit 1
    grep -qE "badge/version-v${NEW_VER//./\\.}-[a-z]+\.svg" "$r"
    [ $? -ne 0 ] && echo -e "\nError: failed to update badge in $r\n" && exit 1
    echo "  $r"
done

_update_file "$VERSION_H" sed -E \
    -e "s/(#define[[:space:]]+VLINK_VERSION_MAJOR[[:space:]]+)[0-9]+/\1${NEW_MAJOR}/" \
    -e "s/(#define[[:space:]]+VLINK_VERSION_MINOR[[:space:]]+)[0-9]+/\1${NEW_MINOR}/" \
    -e "s/(#define[[:space:]]+VLINK_VERSION_PATCH[[:space:]]+)[0-9]+/\1${NEW_PATCH}/" \
    -e "s/(#define[[:space:]]+VLINK_VERSION[[:space:]]+)\"[0-9]+\.[0-9]+\.[0-9]+\"/\1\"${NEW_VER}\"/" || exit 1
grep -qE "^#define[[:space:]]+VLINK_VERSION_MAJOR[[:space:]]+$NEW_MAJOR[[:space:]]*$" "$VERSION_H" &&
    grep -qE "^#define[[:space:]]+VLINK_VERSION_MINOR[[:space:]]+$NEW_MINOR[[:space:]]*$" "$VERSION_H" &&
    grep -qE "^#define[[:space:]]+VLINK_VERSION_PATCH[[:space:]]+$NEW_PATCH[[:space:]]*$" "$VERSION_H" &&
    grep -qF "#define VLINK_VERSION \"$NEW_VER\"" "$VERSION_H"
[ $? -ne 0 ] && echo -e "\nError: failed to update $VERSION_H\n" && exit 1
echo "  $VERSION_H"

_update_file "$CONANFILE" sed -E "s/^([[:space:]]*version[[:space:]]*=[[:space:]]*)\"[0-9]+\.[0-9]+\.[0-9]+\"/\1\"${NEW_VER}\"/" || exit 1
grep -qF "version = \"${NEW_VER}\"" "$CONANFILE"
[ $? -ne 0 ] && echo -e "\nError: failed to update $CONANFILE\n" && exit 1
echo "  $CONANFILE"

if [ -f "$VCPKG_JSON" ]; then
    _update_file "$VCPKG_JSON" sed -E "s/^([[:space:]]*\"version\"[[:space:]]*:[[:space:]]*)\"[0-9]+\.[0-9]+\.[0-9]+\"/\1\"${NEW_VER}\"/" || exit 1
    grep -qF "\"version\": \"${NEW_VER}\"" "$VCPKG_JSON"
    [ $? -ne 0 ] && echo -e "\nError: failed to update $VCPKG_JSON\n" && exit 1
    echo "  $VCPKG_JSON"
else
    echo "  skip  $VCPKG_JSON (not present)"
fi

if grep -qE "^## v${NEW_VER//./\\.}( |\$)" "$CHANGELOG"; then
    echo "  skip  $CHANGELOG (v$NEW_VER already present)"
elif grep -qE '^## 未发布[[:space:]]*$' "$CHANGELOG"; then
    _update_file "$CHANGELOG" sed -E "s|^## 未发布([[:space:]]*)$|## v$NEW_VER ($TODAY)\1|" || exit 1
    echo "  $CHANGELOG"
else
    if [ -s "$CHANGELOG" ]; then
        _update_file "$CHANGELOG" awk -v version="$NEW_VER" -v today="$TODAY" '
            NR == 1 {
                print
                printf "\n## v%s (%s)\n", version, today
                next
            }
            { print }
        ' || exit 1
    else
        _update_file "$CHANGELOG" printf '## v%s (%s)\n' "$NEW_VER" "$TODAY" || exit 1
    fi
    echo "  $CHANGELOG"
fi

_update_file "$VERSION_TXT" printf '%s\n' "$NEW_VER" || exit 1
echo "  $VERSION_TXT"
echo -e "\nVersion updated: $CUR_VER -> $NEW_VER\n"
