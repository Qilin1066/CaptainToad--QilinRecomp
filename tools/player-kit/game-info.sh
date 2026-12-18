#!/bin/sh
# What the workflows (.github/workflows) need to know about this project's
# games, from tools/game.conf (through games.sh), so that they are the same
# in every project:
#   game-info.sh games            the games this run builds, as a JSON array:
#                                 on a release tag, the game whose TAG_PREFIX
#                                 it has (none if no game's); otherwise all
#   game-info.sh env <game>       NAME=value lines for $GITHUB_ENV: GAME,
#                                 PACKAGE, TITLE, DISC, CHANGELOG
#   game-info.sh version <game>   the version to build: a release tag's X.Y.Z,
#                                 which must be the one CMakeLists.txt gives
#                                 the game (what `qilin --version` prints and
#                                 the launcher's updater compares); otherwise git describe's
#                                 (X.Y.Z-N-gHASH) from the game's last tag
#   game-info.sh flag <NAME>      CI_SANITIZE or CI_TSAN (0 or 1)
#   game-info.sh ci-checks        runs the project's own CI checks
# GITHUB_REF and GITHUB_REF_NAME are the run's (GitHub Actions sets them).
set -eu
unset CDPATH  # (set, a relative cd can go to a folder of that name elsewhere and prints it: $(cd ... && pwd) would hold it twice)
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
ref=${GITHUB_REF:-}
ref_name=${GITHUB_REF_NAME:-}
[ $# -ge 1 ] || { echo "usage: tools/player-kit/game-info.sh games | env <game> | version <game> | flag <name> | ci-checks" >&2; exit 2; }

load() {  # <game>: its details (games.sh exits on an unknown game)
    game=$1
    . "$here/games.sh"
}
# Whether this run is the game's release tag (TAG_PREFIX then a digit).
tagged() {
    case "$ref" in refs/tags/*) ;; *) return 1 ;; esac
    case "$ref_name" in "$TAG_PREFIX"[0-9]*) return 0 ;; *) return 1 ;; esac
}

# Whether a game's kit is built in this run: every game, but on a release tag only the tag's.
# (A function, not a case inside $(...): macOS's bash 3.2 can't parse a case's ")" in one.)
picked() {
    case "$ref" in
    refs/tags/*) if tagged; then echo yes; else echo no; fi ;;
    *) echo yes ;;
    esac
}

case "$1" in
games)
    game=; GAMES=
    . "$root/tools/game.conf"
    list=
    for g in $GAMES; do
        pick=$(load "$g"; picked) || exit 1
        if [ "$pick" = yes ]; then list="$list${list:+,}\"$g\""; fi
    done
    echo "[$list]"
    ;;
env)
    load "${2:?game}"
    printf 'GAME=%s\nPACKAGE=%s\nTITLE=%s\nDISC=%s\nCHANGELOG=%s\n' "$game" "$PACKAGE" "$TITLE" "$RELEASE" "$CHANGELOG"
    ;;
version)
    load "${2:?game}"
    if tagged; then
        version=${ref_name#"$TAG_PREFIX"}
        cmake_version=$(tr -d '\r' < "$root/CMakeLists.txt" | sed -nE "$VERSION_SED")
        [ -n "$cmake_version" ] || { echo "game-info: no version for $game in CMakeLists.txt" >&2; exit 1; }
        [ "$version" = "$cmake_version" ] || { echo "game-info: the tag says $game $version, CMakeLists.txt says $cmake_version" >&2; exit 1; }
    else
        version=$(cd "$root" && git describe --tags --always --match "${TAG_PREFIX}[0-9]*")
        version=${version#"$TAG_PREFIX"}
    fi
    echo "$version"
    ;;
flag)
    game=; GAMES=
    . "$root/tools/game.conf"
    load "${GAMES%% *}" >/dev/null
    case "${2:?name}" in
    CI_SANITIZE) echo "$CI_SANITIZE" ;;
    CI_TSAN) echo "$CI_TSAN" ;;
    *) echo "game-info: no flag $2" >&2; exit 2 ;;
    esac
    ;;
ci-checks)
    game=; GAMES=
    . "$root/tools/game.conf"
    load "${GAMES%% *}"
    cd "$root"
    set -x
    ci_checks
    ;;
*)
    echo "game-info: no command $1" >&2; exit 2
    ;;
esac
