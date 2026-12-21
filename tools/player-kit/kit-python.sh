#!/bin/sh
# Puts the lifter and the Python it runs on into a kit (the player's
# computer lifts the game's code with them, `qilin lift`):
#   tools/player-kit/kit-python.sh <python archive> <kit folder> <python folder name> <build folder> [<pip platform>]
#
# <python archive>  a pinned python-build-standalone "install_only_stripped"
#                   release (the workflow checks its SHA-256): CPython 3.12
# <python folder>   python (Windows, Linux), or python-arm64 / python-x86_64
#                   (macOS: one per processor; qilin takes its own)
# <pip platform>    for a Python this computer can't run (macOS's other
#                   processor): pip's --platform, wheels installed by this
#                   computer's own Python into its site-packages
#
# Lays out <kit>/<python folder>/ (the interpreter and its standard library,
# without Tcl/Tk, IDLE, the tests, ensurepip and pip), with capstone and lz4
# (what the lifter imports) in its site-packages, and <kit>/lift/recomp (the
# lifter). The licences go to <build>/kit-python-licences/{Python,capstone,
# python-lz4} for game.conf's game_licences.
set -eu
unset CDPATH  # (set, a relative cd can go to a folder of that name elsewhere and prints it: $(cd ... && pwd) would hold it twice)
[ $# -ge 4 ] && [ $# -le 5 ] || { echo "usage: tools/player-kit/kit-python.sh <python archive> <kit> <python folder name> <build folder> [<pip platform>]" >&2; exit 2; }
name=$3
platform=${5:-}
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
. "$here/package-path.sh"
case $name in
    ''|.|..|*/*|*\\*) echo "kit-python: the Python folder name must be a single component" >&2; exit 2 ;;
    lift) echo "kit-python: choose a Python folder name other than lift" >&2; exit 2 ;;
esac
archive=$(package_path "$1")
kit=$2
build=$4
[ -n "$kit" ] && [ -n "$build" ] || { echo "kit-python: choose named kit and build folders" >&2; exit 2; }
case $kit in /*|[A-Za-z]:/*) ;; *) kit="$PWD/$kit" ;; esac
case $build in /*|[A-Za-z]:/*) ;; *) build="$PWD/$build" ;; esac
[ -f "$archive" ] || { echo "kit-python: no Python archive at $archive" >&2; exit 1; }
CAPSTONE_VERSION=5.0.7
LZ4_VERSION=4.4.5

mkdir -p "$kit"
stage=$(mktemp -d "$kit/.kit-python-XXXXXX")
trap 'rm -rf "$stage"' EXIT
# (Not share/: terminfo, its many links, and manual pages, none of which the lifter reads.)
tar -xzf "$archive" -C "$stage" --exclude="python/share"
[ -d "$stage/python" ] || { echo "kit-python: $archive holds no python folder" >&2; exit 1; }
py="$stage/python"

# Where its standard library and site-packages are.
if [ -f "$py/python.exe" ]; then
    stdlib="$py/Lib"
    site="$py/Lib/site-packages"
    exe="$py/python.exe"
    licence="$py/LICENSE.txt"
else
    stdlib=$(ls -d "$py"/lib/python3.*)
    site="$stdlib/site-packages"
    exe="$py/bin/python3"
    licence="$stdlib/LICENSE.txt"
fi
[ -s "$licence" ] || { echo "kit-python: no CPython LICENSE.txt in $archive" >&2; exit 1; }

# The lifter's packages: binary wheels only (no compiler on the player's side).
if [ -z "$platform" ]; then
    "$exe" -m pip install --quiet --disable-pip-version-check --no-cache-dir --only-binary=:all: \
        "capstone==$CAPSTONE_VERSION" "lz4==$LZ4_VERSION"
else
    # (Into a folder of its own: a system Python's "externally managed" guard doesn't apply.)
    PIP_BREAK_SYSTEM_PACKAGES=1 python3 -m pip install --quiet --disable-pip-version-check --no-cache-dir --only-binary=:all: \
        --platform "$platform" --python-version 3.12 --implementation cp --target "$site" \
        "capstone==$CAPSTONE_VERSION" "lz4==$LZ4_VERSION"
fi

# What the lifter doesn't need: about half the size, and the parts with
# licences of their own (Tcl/Tk) or that install things (pip, ensurepip).
rm -rf "$stdlib/tkinter" "$stdlib/idlelib" "$stdlib/turtledemo" "$stdlib/test" "$stdlib/ensurepip" \
       "$stdlib/lib2to3" "$stdlib/turtle.py" "$site"/pip "$site"/pip-*.dist-info
# Tcl/Tk: lib/tcl8.6, tk8.6, itcl4.*, thread2.* (Linux, macOS), tcl/ and DLLs (Windows).
# (Named exactly: on Windows, lib is the standard library's Lib.)
if [ -f "$py/python.exe" ]; then
    rm -rf "$py"/tcl "$py"/DLLs/_tkinter.pyd "$py"/DLLs/tcl8*.dll "$py"/DLLs/tk8*.dll
else
    rm -rf "$py"/lib/tcl8* "$py"/lib/tk8* "$py"/lib/itcl4* "$py"/lib/thread2* "$py"/lib/libtcl* "$py"/lib/libtk*
fi
find "$stdlib" -name '_tkinter*' -exec rm -f {} + 2>/dev/null || true
rm -rf "$py"/include "$py"/share "$py"/libs "$py"/Scripts "$py"/bin/pip* "$py"/bin/idle* "$py"/bin/pydoc* "$py"/bin/2to3*
find "$py" -name '__pycache__' -type d -prune -exec rm -rf {} +

# The lifter, as a package beside it.
mkdir -p "$stage/lift/recomp"
cp "$root"/recomp/*.py "$stage/lift/recomp/"
# main's functions the runtime takes over, reached through the dispatch table (qilin lift --dispatched).
cp "$root/runtime/game/data/v130_dispatched.txt" "$stage/lift/"

# The licences.
lic="$stage/licences"
mkdir -p "$lic/Python" "$lic/capstone" "$lic/python-lz4"
cp "$licence" "$lic/Python/LICENSE.txt"
cat > "$lic/Python/ABOUT.txt" <<'EOF'
kit/python (or kit/python-arm64 and kit/python-x86_64 on macOS) is CPython 3.12
from python-build-standalone (https://github.com/astral-sh/python-build-standalone,
release 20261210), unchanged but for the parts removed (Tcl/Tk and tkinter,
IDLE, the tests, ensurepip, lib2to3, pip). CPython is under the Python Software
Foundation License: LICENSE.txt, which also lists the software CPython
incorporates. The interpreter is built with OpenSSL (Apache-2.0), SQLite
(public domain), XZ Utils' liblzma (0BSD), zlib (zlib), bzip2 (bzip2), libffi
(MIT), mpdecimal (BSD-2-Clause), libexpat (MIT), libuuid (BSD-3-Clause) and, on
Linux and macOS, ncurses (MIT-X11) and libedit (BSD-3-Clause); their licence
texts are part of python-build-standalone's release (its "full" archives).
On Windows it comes with Microsoft's Visual C++ runtime (vcruntime140.dll,
vcruntime140_1.dll), redistributable with programs built by Visual Studio.
It runs the lifter (kit/lift/recomp) and nothing else.
EOF
for pkg in capstone lz4; do
    dest=$lic/capstone
    [ "$pkg" = lz4 ] && dest=$lic/python-lz4
    # The wheel's licence (capstone: LICENSE.TXT; lz4: licenses/LICENSE), as
    # LICENSE.txt: renamed through another name, for a case-blind file system.
    first=
    for f in "$site"/"$pkg"-*.dist-info/LICENSE* "$site"/"$pkg"-*.dist-info/licenses/*; do
        [ -f "$f" ] && { first=$f; break; }
    done
    [ -n "$first" ] || { echo "kit-python: no licence file for $pkg" >&2; exit 1; }
    cp "$first" "$dest/licence.tmp"
    mv "$dest/licence.tmp" "$dest/LICENSE.txt"
done
mkdir -p "$build"
publish_folder() (
    target=$2
    if [ ! -e "$target" ] && [ ! -L "$target" ]; then
        mv "$1" "$target"
        exit $?
    fi
    previous=$(mktemp -d "$(dirname "$target")/.kit-python-old-XXXXXX")
    if ! mv "$target" "$previous/contents"; then
        rmdir "$previous"
        exit 1
    fi
    if [ ! -e "$target" ] && [ ! -L "$target" ] && mv "$1" "$target"; then
        rm -rf "$previous"
    elif [ ! -e "$target" ] && [ ! -L "$target" ] && mv "$previous/contents" "$target"; then
        rmdir "$previous"
        exit 1
    else
        printf 'kit-python: could not publish %s. Its previous contents are at %s.\n' "$target" "$previous/contents" >&2
        exit 1
    fi
)
publish_folder "$py" "$kit/$name"
publish_folder "$stage/lift" "$kit/lift"
publish_folder "$lic" "$build/kit-python-licences"
py="$kit/$name"
echo "kit-python: $name ($(du -sh "$py" | cut -f1)), the lifter, capstone $CAPSTONE_VERSION and lz4 $LZ4_VERSION"
