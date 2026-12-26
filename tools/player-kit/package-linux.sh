#!/bin/sh
# Builds a game's Linux download, for the processor it runs on (x86-64 or
# ARM64, the Raspberry Pi's):
#   tools/player-kit/package-linux.sh <game> <version> <out.tar.gz>
# (<game>: one of tools/game.conf's GAMES.)
#
# Built with the zig it bundles (zig cc and zig c++ as CMake's compilers),
# so the kit's library has the libc++ the player's compiles link with, for
# the native glibc target: zig links against the glibc it finds here, which
# sets the oldest glibc the download runs on (CI builds on Ubuntu 22.04:
# glibc 2.35), and finds the system's X11, Wayland and sound headers for
# SDL3. Everything is compiled for the processor family's baseline
# (-mcpu=baseline), not this computer's. Then lays out:
#   <Package>/Play <Title>, If nothing opens.sh, README.txt, LICENSES/
#   <Package>/kit/  qilin, lib/lib<game>_kit.a, include/, build-flags.txt,
#                   game.txt, files.txt, VERSION, icon.png,
#                   python/ and lift/ (the lifter on its Python: kit-python.sh),
#                   bin/shader_xlate, gpu/, switch/ (the shader translator:
#                   kit-shaders.sh),
#                   toolchain/zig/ (the zig release, less what other systems need: trim-zig.sh)
# Nothing in it is made from the game: the player's computer extracts the
# game from their own NSP files with their own keys, lifts its code and
# compiles that with the bundled zig (Play <Title>, the launcher,
# tools/player-kit/launcher).
#
# Environment:
#   ZIG_DIR          the unpacked zig release for this processor (pinned by the workflow)
#   PYTHON_ARCHIVE   python-build-standalone's install_only_stripped archive
#                    for this processor (pinned by the workflow)
#   SHADER_XLATE     tools/gpu/publish_translator.py's output folder (its
#                    linux-x64 or linux-arm64, by this processor: kit-shaders.sh)
#   BUILD_DIR      where to build (default build-player-kit-linux)
#   CMAKE_EXTRA    more cmake arguments (e.g. -DFETCHCONTENT_SOURCE_DIR_IMGUI=...)
set -eu
unset CDPATH  # (set, a relative cd can go to a folder of that name elsewhere and prints it: $(cd ... && pwd) would hold it twice)
[ $# -eq 3 ] || { echo "usage: tools/player-kit/package-linux.sh <game> <version> <out.tar.gz>" >&2; exit 2; }
game=$1
version=$2
here=$(cd "$(dirname "$0")" && pwd)
. "$here/package-path.sh"
out=$(package_archive_path "$3")
root=$(cd "$here/../.." && pwd)
. "$here/games.sh"
zig_dir=$(cd "${ZIG_DIR:?set ZIG_DIR to the unpacked zig release}" && pwd -P)
[ -x "$zig_dir/zig" ] && [ -d "$zig_dir/lib" ] && [ -s "$zig_dir/LICENSE" ] ||
    { echo "package-linux.sh: $zig_dir isn't an unpacked zig release (zig, lib/, LICENSE)" >&2; exit 2; }
build=${BUILD_DIR:-$root/build-player-kit-linux}
stage=$(mktemp -d)
trap 'rm -rf "$stage"; if [ -n "${archive_stage:-}" ]; then rm -rf "$archive_stage"; fi' EXIT
pkg="$stage/$PACKAGE"
exe=${EXE%.exe}   # no .exe on Linux

# zig as CMake's compilers and archiver, through wrappers (CMake wants one
# program per tool). In a folder named after the zig they run: under one name for all, a build folder made with another
# release kept its objects, and the library in the download was another compiler's than the one beside it.
mkdir -p "$build"
build=$(cd "$build" && pwd -P)
zig_identity=$(printf '%s\n%s\n' "$zig_dir" "$(sha256sum < "$zig_dir/zig")" | sha256sum | cut -c1-16)
tools="$build/zig-tools/$zig_identity"
fresh=
if [ -f "$build/CMakeCache.txt" ] && [ "$(sed -n 's/^CMAKE_C_COMPILER:[^=]*=//p' "$build/CMakeCache.txt")" != "$tools/zig-cc" ]; then
    fresh=--fresh  # (CMake on its own drops the options given when the compiler changes)
fi
mkdir -p "$tools"
zig_program=$(printf '%s' "$zig_dir/zig" | sed "s/'/'\\\\''/g")
wrap() {
    printf '#!/bin/sh\nexec %s %s "$@"\n' "'$zig_program'" "$2" > "$tools/$1"
    chmod 755 "$tools/$1"
}
wrap zig-cc "cc -mcpu=baseline -g0"      # (-g0: zig writes debug information by default)
wrap zig-c++ "c++ -mcpu=baseline -g0"
wrap zig-ar ar
wrap zig-ranlib ranlib

# shellcheck disable=SC2086
"$here/try-again.sh" cmake $fresh -S "$root" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_C_COMPILER="$tools/zig-cc" -DCMAKE_CXX_COMPILER="$tools/zig-c++" \
      -DCMAKE_AR="$tools/zig-ar" -DCMAKE_RANLIB="$tools/zig-ranlib" \
      -DQILIN_PLAYER_KIT=ON -DQILIN_WERROR=ON $KIT_CMAKE_ARGS ${CMAKE_EXTRA:-}
cmake --build "$build" --target qilin qilin_launcher "${game}_kit" "${game}_kit_link_check" --parallel
cmake --install "$build" --component "$game" --prefix "$pkg"
python3 "$here/check-kit-includes.py" "$pkg/kit/include"
"$here/kit-python.sh" "${PYTHON_ARCHIVE:?set PYTHON_ARCHIVE}" "$pkg/kit" python "$build"
case "$(uname -m)" in aarch64 | arm64) xlate_rid=linux-arm64 ;; *) xlate_rid=linux-x64 ;; esac
"$here/kit-shaders.sh" "${SHADER_XLATE:?set SHADER_XLATE}" "$pkg/kit" "$build" "$xlate_rid"

cp "$build/qilin_launcher" "$pkg/Play $TITLE"
cp "$root/recomplauncher.json" "$pkg/recomplauncher.json"
chmod 755 "$pkg/Play $TITLE" "$pkg/kit/qilin"

# zig, without what compiling for this system doesn't read (trim-zig.sh).
mkdir -p "$pkg/kit/toolchain"
cp -RLp "$zig_dir" "$pkg/kit/toolchain/zig"  # (-L: a zig installed through links would be links to this computer)
z="$pkg/kit/toolchain/zig"
case "$(uname -m)" in aarch64 | arm64) zig_arch=aarch64 ;; *) zig_arch=x86_64 ;; esac
sh "$here/trim-zig.sh" "$z" "$zig_arch"

# What the launcher needs to know about the game (games.sh), and the
# compiler: the bundled zig, run as `zig c++`.
write_game_txt "$pkg/kit/game.txt" "$exe" "toolchain/zig/zig" "c++"
fill "$here/README-linux.txt.in" > "$pkg/README.txt"
fill "$here/nothing-opens.sh.in" > "$pkg/If nothing opens.sh"   # (an older glibc: only a terminal would say so)
chmod 755 "$pkg/If nothing opens.sh"
printf '%s\n' "$version" > "$pkg/kit/VERSION"
python3 "$here/launcher/make_icon.py" --png "$pkg/kit/icon.png"   # the menu entry's

# Every licence of what's included, by component (games.sh), and zig's.
lic="$pkg/LICENSES"
add_licences "$lic" "$build" "$root"
mkdir -p "$lic/zig"
# zig's (MIT) and those of what it bundles, as zig ships them, at their
# places in its folder: libc++, libc++abi and libunwind (the LLVM
# licence), and glibc's notices for its headers and stubs.
(cd "$z" && find . -type f \( -iname 'LICENSE*' -o -iname 'COPYING*' -o -iname 'COPYRIGHT*' -o -iname 'NOTICE*' \)) > "$stage/zig-licenses.raw"
LC_ALL=C sort "$stage/zig-licenses.raw" > "$stage/zig-licenses.txt"
while IFS= read -r f; do   # IFS=: a name's leading or trailing spaces kept
    mkdir -p "$lic/zig/$(dirname "$f")"
    cp "$z/$f" "$lic/zig/$f"
done < "$stage/zig-licenses.txt"
[ -s "$lic/zig/LICENSE" ] && [ -s "$lic/zig/lib/libcxx/LICENSE.TXT" ] || { echo "zig's licences weren't found" >&2; exit 1; }
cat > "$lic/zig/README.txt" <<'EOF'
zig (kit/toolchain/zig) is under the MIT licence: LICENSE.
The zig program contains LLVM, Clang and LLD, under the Apache License 2.0
with LLVM Exceptions: the same text as lib/libcxx/LICENSE.TXT, which also
covers libc++, libc++abi (lib/libcxxabi) and libunwind (lib/libunwind).
lib/libc/glibc/LICENSES covers the C library headers and sources zig bundles
(the game links with this system's glibc).
The other files keep their places in zig's folder.
EOF

# Every file the release holds (itself too): the launcher removes anything
# else from kit/ and LICENSES/, which an older version unpacked over this
# one left behind (tools/player-kit/launcher/tidy.hpp).
# Not recomplauncher.json and "If nothing opens.sh": the launcher's own update brings no new one of them (those before
# 0.5.0) or not every one, and a name without its file is said to have been taken by an antivirus.
# Build the manifest only after a complete file scan.
(cd "$pkg" && find . -type f) > "$stage/files.raw"
printf '%s\n' './kit/files.txt' >> "$stage/files.raw"
LC_ALL=C sort -u "$stage/files.raw" > "$stage/files.sorted"
sed -e '\|^\./recomplauncher\.json$|d' -e '\|^\./If nothing opens\.sh$|d' -e 's|^\./||' "$stage/files.sorted" > "$pkg/kit/files.txt"

# Readable by everyone, writable by the owner; programs stay runnable.
chmod -R u+rwX,go+rX,go-w "$pkg"
# Let tar check creation and compressor status before replacing the previous archive.
archive_stage=$(mktemp -d "$(dirname "$out")/.qilin-package.XXXXXXXX")
(cd "$stage" && tar --owner=0 --group=0 --numeric-owner -I 'gzip -9' -cf "$archive_stage/package.tar.gz" "$PACKAGE")
mv -fT "$archive_stage/package.tar.gz" "$out"
echo "Packaged $out ($(du -h "$out" | cut -f1))"
