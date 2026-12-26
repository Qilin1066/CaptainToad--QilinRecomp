#!/bin/sh
# Attaches a game's downloads to the GitHub Release of the tag this run is for:
#   tools/player-kit/attach-release.sh <game> <version> <file>...
# The Windows, Linux and macOS workflows each run it when their download is
# built and checked: the first of them makes the release, with every system's
# steps (release-notes.md.in), and the others add their files to it.
#
# Environment: GITHUB_REF_NAME (the tag) and GITHUB_REPOSITORY, which GitHub
# Actions sets, and GH_TOKEN. ATTACH_PAUSE: the seconds before the one retry (20).
set -eu
unset CDPATH
[ $# -ge 3 ] || { echo "usage: tools/player-kit/attach-release.sh <game> <version> <file>..." >&2; exit 2; }
game=$1
version=$2
shift 2
tag=${GITHUB_REF_NAME:?set GITHUB_REF_NAME to the release tag}
GH_REPO=${GITHUB_REPOSITORY:?set GITHUB_REPOSITORY to owner/name}
export GH_REPO
here=$(cd "$(dirname "$0")" && pwd)
. "$here/games.sh"
[ "$tag" = "$TAG_PREFIX$version" ] || { echo "attach-release: the tag is $tag, the version $version" >&2; exit 1; }
for file in "$@"; do
    [ -s "$file" ] || { echo "attach-release: no $file, or an empty one" >&2; exit 1; }
    case ${file##*/} in
    "$PACKAGE-$version-"*) ;;
    *) echo "attach-release: $file isn't a $PACKAGE $version download" >&2; exit 1 ;;
    esac
done
notes=$(mktemp)
trap 'rm -f "$notes"' EXIT
fill "$here/release-notes.md.in" > "$notes"

attach() {
    if gh release view "$tag" > /dev/null 2>&1; then
        gh release upload "$tag" "$@" --clobber
    else
        gh release create "$tag" "$@" --verify-tag --title "$TITLE QilinRecomp $version" --notes-file "$notes"
    fi
}
# Once more after a pause: another workflow may have made the release between the two commands.
attach "$@" || { sleep "${ATTACH_PAUSE:-20}"; attach "$@"; }
