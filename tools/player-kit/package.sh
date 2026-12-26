#!/bin/sh
# Builds a game's Windows download:
#   tools/player-kit/package.sh <game> <version> <out.zip>
# (<game>: one of tools/game.conf's GAMES.)
#
# Cross-compiles on Linux with llvm-mingw, then lays out:
#   <Package>/Play <Title>.exe, README.txt, LICENSES/
#   <Package>/kit/  qilin.exe, lib/lib<game>_kit.a, lib/icon.o, include/,
#                   build-flags.txt, game.txt, files.txt, VERSION,
#                   python/ and lift/ (the lifter on its Python: kit-python.sh),
#                   bin/shader_xlate.exe, gpu/, switch/ (the shader translator:
#                   kit-shaders.sh),
#                   toolchain/ (llvm-mingw, trimmed)
# Nothing in it is made from the game: the player's PC extracts the game
# from their own NSP files with their own keys, lifts its code and compiles
# that with the bundled compiler (Play <Title>.exe, the launcher:
# tools/player-kit/launcher, which reads kit/game.txt).
#
# Environment:
#   LLVM_MINGW_CROSS    the Linux-hosted llvm-mingw release, unpacked
#   LLVM_MINGW_WINDOWS  the x86_64 Windows-hosted release of the same version, unpacked
#   PYTHON_ARCHIVE      python-build-standalone's x86_64-pc-windows-msvc
#                       install_only_stripped archive (pinned by the workflow)
#   SHADER_XLATE        tools/gpu/publish_translator.py's output folder (its
#                       win-x64: the shader translator, kit-shaders.sh)
#   BUILD_DIR           where to build (default build-player-kit)
#   CMAKE_EXTRA         more cmake arguments (e.g. -DFETCHCONTENT_SOURCE_DIR_IMGUI=...)
set -eu
unset CDPATH  # (set, a relative cd can go to a folder of that name elsewhere and prints it: $(cd ... && pwd) would hold it twice)
[ $# -eq 3 ] || { echo "usage: tools/player-kit/package.sh <game> <version> <out.zip>" >&2; exit 2; }
game=$1
version=$2
here=$(cd "$(dirname "$0")" && pwd)
. "$here/package-path.sh"
out=$(package_archive_path "$3")
root=$(cd "$here/../.." && pwd)
. "$here/games.sh"
build=${BUILD_DIR:-$root/build-player-kit}
stage=$(mktemp -d)
trap 'rm -rf "$stage"; if [ -n "${archive_stage:-}" ]; then rm -rf "$archive_stage"; fi' EXIT
pkg="$stage/$PACKAGE"

# shellcheck disable=SC2086
"$here/try-again.sh" cmake -S "$root" -B "$build" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$here/mingw-cross.cmake" \
      -DCMAKE_BUILD_TYPE=Release -DQILIN_PLAYER_KIT=ON -DQILIN_WERROR=ON $KIT_CMAKE_ARGS ${CMAKE_EXTRA:-}
cmake --build "$build" --target qilin qilin_launcher "${game}_kit" "${game}_kit_link_check" --parallel
cmake --install "$build" --component "$game" --prefix "$pkg"
python3 "$here/check-kit-includes.py" "$pkg/kit/include"
# (Windows' Python can't run here: its wheels are fetched for win_amd64.)
"$here/kit-python.sh" "${PYTHON_ARCHIVE:?set PYTHON_ARCHIVE}" "$pkg/kit" python "$build" win_amd64
"$here/kit-shaders.sh" "${SHADER_XLATE:?set SHADER_XLATE}" "$pkg/kit" "$build" win-x64

"$here/trim-toolchain.sh" "$LLVM_MINGW_WINDOWS" "$pkg/kit/toolchain"
cp "$build/qilin_launcher.exe" "$pkg/Play $TITLE.exe"
cp "$root/recomplauncher.json" "$pkg/recomplauncher.json"
# What the launcher needs to know about the game (games.sh), and the
# compiler: the bundled llvm-mingw.
GAME_TXT_CRLF=1 write_game_txt "$pkg/kit/game.txt" "$EXE" "toolchain/bin/x86_64-w64-mingw32-clang++.exe"
fill "$here/README.txt.in" | sed 's/$/\r/' > "$pkg/README.txt"
printf '%s\n' "$version" > "$pkg/kit/VERSION"

# Every licence of what's included, by component (games.sh), and llvm-mingw's.
lic="$pkg/LICENSES"
add_licences "$lic" "$build" "$root"
sed 's/$/\r/' "$root/LICENSE" > "$lic/$PACKAGE/LICENSE.txt"  # with Windows line ends
mkdir -p "$lic/llvm-mingw"
mv "$pkg/kit/toolchain/licenses/"* "$lic/llvm-mingw/"
rmdir "$pkg/kit/toolchain/licenses"

# Every file the release holds (itself too): the launcher removes anything
# else from kit\ and LICENSES\, which an older version unpacked over this
# one left behind (tools/player-kit/launcher/tidy.hpp).
# Not recomplauncher.json: the launcher's own update brings no new one of them (those before
# 0.5.0) or not every one, and a name without its file is said to have been taken by an antivirus.
# Build the manifest only after a complete file scan.
(cd "$pkg" && find . -type f) > "$stage/files.raw"
printf '%s\n' './kit/files.txt' >> "$stage/files.raw"
LC_ALL=C sort -u "$stage/files.raw" > "$stage/files.sorted"
sed -e '\|^\./recomplauncher\.json$|d' -e 's|^\./||' -e 's/$/\r/' "$stage/files.sorted" > "$pkg/kit/files.txt"

# Create beside the destination so a failed pack leaves its previous archive intact.
archive_stage=$(mktemp -d "$(dirname "$out")/.qilin-package.XXXXXXXX")
(cd "$stage" && zip -q -r -9 "$archive_stage/package.zip" "$PACKAGE")
mv -fT "$archive_stage/package.zip" "$out"
echo "Packaged $out ($(du -h "$out" | cut -f1))"
