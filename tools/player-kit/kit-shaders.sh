#!/bin/sh
# Puts the shader translator and its scripts into a kit (the player's computer
# translates the game's shaders with them, `qilin shaders`, step 3):
#   tools/player-kit/kit-shaders.sh <published folder> <kit folder> <build folder> <rid>...
#
# <published folder>  tools/gpu/publish_translator.py's --out: <rid>/shader_xlate[.exe]
#                     and <rid>/LICENSES, one self-contained file per platform
# <rid>               win-x64, linux-x64, linux-arm64, or for macOS osx-arm64 and
#                     osx-x64 together (qilin takes its processor's)
#
# Lays out <kit>/bin/shader_xlate (shader_xlate.exe on Windows;
# shader_xlate-arm64 and shader_xlate-x86_64 on macOS), <kit>/gpu (the
# scripts that find the programs and run it) and <kit>/switch/nso_info.py
# (their NSO reader), and the translator's licence in
# <build>/kit-shader-licences/ (Ryubing's, and the bundled .NET runtime's
# licence and notices) for game.conf's game_licences. macOS's
# packaging signs the executables with its other binaries.
set -eu
unset CDPATH  # (set, a relative cd can go to a folder of that name elsewhere and prints it: $(cd ... && pwd) would hold it twice)
[ $# -ge 4 ] || { echo "usage: tools/player-kit/kit-shaders.sh <published folder> <kit> <build folder> <rid>..." >&2; exit 2; }
published=$1
kit=$2
build=$3
shift 3
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)

mkdir -p "$kit/bin" "$kit/gpu" "$kit/switch" "$kit/tools" "$build/kit-shader-licences"
for rid in "$@"; do
    case "$rid" in
    win-x64) from=shader_xlate.exe; to=shader_xlate.exe ;;
    linux-x64 | linux-arm64) from=shader_xlate; to=shader_xlate ;;
    osx-arm64) from=shader_xlate; to=shader_xlate-arm64 ;;
    osx-x64) from=shader_xlate; to=shader_xlate-x86_64 ;;
    *) echo "kit-shaders: unknown platform $rid" >&2; exit 2 ;;
    esac
    [ -s "$published/$rid/$from" ] || { echo "kit-shaders: no $published/$rid/$from (tools/gpu/publish_translator.py)" >&2; exit 1; }
    cp "$published/$rid/$from" "$kit/bin/$to"
    chmod 755 "$kit/bin/$to"
    cp "$published/$rid/LICENSES/Ryubing-LICENSE.txt" "$build/kit-shader-licences/LICENSE.txt"
    cp "$published/$rid/LICENSES/dotnet-runtime-LICENSE.txt" "$build/kit-shader-licences/dotnet-LICENSE.txt"
    cp "$published/$rid/LICENSES/dotnet-runtime-THIRD-PARTY-NOTICES.txt" "$build/kit-shader-licences/dotnet-THIRD-PARTY-NOTICES.txt"
done
cp "$root/tools/gpu/build_shader_cache.py" "$root/tools/gpu/shader_archives.py" "$kit/gpu/"
cp "$root/tools/switch/nso_info.py" "$kit/switch/"
cp "$root/tools/staged_output.py" "$kit/tools/"
