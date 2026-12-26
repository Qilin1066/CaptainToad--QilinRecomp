#!/bin/sh
# Builds a game's macOS download (what package.sh is for Windows):
#   tools/player-kit/package-macos.sh <game> <version> <out.dmg>
# (<game>: one of tools/game.conf's GAMES.)
#
# On a Mac with Xcode 16 or newer, universal (arm64 and x86_64), into a disk
# image holding the app, a link to /Applications and README.txt:
#   <Title>.app/Contents/Info.plist
#                       MacOS/Play <Title>            the launcher
#                       Frameworks/libMoltenVK.dylib  Vulkan over Metal
#                       Resources/AppIcon.icns, LICENSES/
#                       Resources/kit/  qilin, lib/lib<game>_kit.a, include/,
#                                       build-flags.txt, game.txt, files.txt,
#                                       VERSION, python-arm64/, python-x86_64/
#                                       and lift/ (the lifter: kit-python.sh),
#                                       bin/shader_xlate-arm64, -x86_64, gpu/,
#                                       switch/ (the shader translator:
#                                       kit-shaders.sh)
#                       Resources/ios-kit/  the iOS kit, for "Play on iPad"
#                                       (package-ios-kit.sh, README-ios.txt)
# No compiler is bundled: Apple's SDK may not be redistributed, so the
# launcher uses Apple's clang from the Command Line Tools (/usr/bin/clang++)
# and offers Apple's installer where it's missing. Nothing in it is made from
# the game: the player's Mac extracts the game from their own NSP files with
# their own keys, and lifts and compiles its code.
# The app is signed ad hoc only (Apple silicon runs nothing unsigned): the
# player allows it once in System Settings, Privacy & Security.
#
# Environment:
#   MOLTENVK          MoltenVK's macOS release (MoltenVK-macos.tar), unpacked
#   MOLTENVK_VERSION  its version (v1.4.2), and MOLTENVK_SHA256 the tar's
#   MOLTENVK_NOTICES  the licences of what MoltenVK's library contains, as
#                     fetched by .github/workflows/player-kit-macos.yml:
#                     SPIRV-Cross-LICENSE, SPIRV-Tools-LICENSE,
#                     SPIRV-Headers-LICENSE, cereal-LICENSE
#   PYTHON_ARCHIVE_ARM64, PYTHON_ARCHIVE_X86_64
#                     python-build-standalone's aarch64-apple-darwin and
#                     x86_64-apple-darwin install_only_stripped archives
#                     (pinned by the workflow); this Mac runs the first
#   IOS_KIT           the iOS kit, built already (package-ios-kit.sh ... device);
#                     if unset, it's built here, with MOLTENVK_IOS_LIB
#   MOLTENVK_IOS_SHA256  MoltenVK-ios.tar's SHA-256 (the iOS kit's MoltenVK)
#   SHADER_XLATE      tools/gpu/publish_translator.py's output folder (its
#                     osx-arm64 and osx-x64: kit-shaders.sh)
#   BUILD_DIR         where to build (default build-player-kit-macos)
#   CMAKE_EXTRA       more cmake arguments (e.g. -DFETCHCONTENT_SOURCE_DIR_IMGUI=...)
set -eu
unset CDPATH  # (set, a relative cd can go to a folder of that name elsewhere and prints it: $(cd ... && pwd) would hold it twice)
[ $# -eq 3 ] || { echo "usage: tools/player-kit/package-macos.sh <game> <version> <out.dmg>" >&2; exit 2; }
game=$1
version=$2
here=$(cd "$(dirname "$0")" && pwd)
. "$here/package-path.sh"
out=$(package_archive_path "$3")
zip_out=$(package_archive_path "${out%.dmg}-universal.zip")
root=$(cd "$here/../.." && pwd)
. "$here/games.sh"
EXE=${EXE%.exe}  # no .exe on macOS
build=${BUILD_DIR:-$root/build-player-kit-macos}
moltenvk="${MOLTENVK:?set MOLTENVK to the unpacked MoltenVK-macos.tar}/MoltenVK"
notices=${MOLTENVK_NOTICES:?set MOLTENVK_NOTICES to the folder of MoltenVK contents licences}
fail() { echo "package-macos.sh: $*" >&2; exit 1; }
# What comes from outside, looked at before the build and not at the end of its hour: a MoltenVK release unpacked in part,
# or for one processor only, and an iOS kit of another version.
moltenvk_library="$moltenvk/MoltenVK/dynamic/dylib/macOS/libMoltenVK.dylib"
for f in "$moltenvk_library" "$moltenvk/LICENSE" "$notices/SPIRV-Cross-LICENSE" "$notices/SPIRV-Tools-LICENSE" \
         "$notices/SPIRV-Headers-LICENSE" "$notices/cereal-LICENSE"; do
    [ -s "$f" ] || fail "missing or empty: $f"
done
moltenvk_archs=$(lipo -archs "$moltenvk_library") || fail "can't read which processors $moltenvk_library is for"
for arch in arm64 x86_64; do
    case " $moltenvk_archs " in *" $arch "*) ;; *) fail "this MoltenVK isn't for $arch (only $moltenvk_archs)" ;; esac
done
check_ios_kit() {
    [ -s "$1/lib/lib${game}_ios_kit.a" ] || fail "no iOS kit in $1"
    [ -f "$1/VERSION" ] && [ "$(cat "$1/VERSION")" = "$version" ] || fail "the iOS kit in $1 isn't $version's"
}
ios_kit=${IOS_KIT:-}
if [ -n "$ios_kit" ]; then check_ios_kit "$ios_kit"; fi
stage=$(mktemp -d)
trap 'rm -rf "$stage"; if [ -n "${archive_stage:-}" ]; then rm -rf "$archive_stage"; fi' EXIT
image="$stage/image"
app="$image/$TITLE.app"
contents="$app/Contents"
kit="$contents/Resources/kit"
launcher="Play $TITLE"

# shellcheck disable=SC2086
"$here/try-again.sh" cmake -S "$root" -B "$build" -DCMAKE_BUILD_TYPE=Release "-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64" \
      -DQILIN_PLAYER_KIT=ON -DQILIN_WERROR=ON $KIT_CMAKE_ARGS ${CMAKE_EXTRA:-}
cmake --build "$build" --target qilin qilin_launcher "${game}_kit" "${game}_kit_link_check" --parallel "$(sysctl -n hw.ncpu)"  # (make starts all at once without a number)
mkdir -p "$contents/MacOS" "$contents/Frameworks" "$contents/Resources"
cmake --install "$build" --component "$game" --prefix "$contents/Resources"
python3 "$here/check-kit-includes.py" "$contents/Resources/kit/include"
"$here/kit-python.sh" "${PYTHON_ARCHIVE_ARM64:?set PYTHON_ARCHIVE_ARM64}" "$kit" python-arm64 "$build"
"$here/kit-python.sh" "${PYTHON_ARCHIVE_X86_64:?set PYTHON_ARCHIVE_X86_64}" "$kit" python-x86_64 "$build" macosx_11_0_x86_64
"$here/kit-shaders.sh" "${SHADER_XLATE:?set SHADER_XLATE}" "$kit" "$build" osx-arm64 osx-x64
# The iOS kit: built for iPadOS and iOS (a CMake build of its own), as it is.
if [ -z "$ios_kit" ]; then
    ios_kit="$stage/ios-kit"
    "$here/package-ios-kit.sh" "$game" "$version" "$ios_kit" device
fi
check_ios_kit "$ios_kit"
cp -R "$ios_kit" "$contents/Resources/ios-kit"
cp "$build/qilin_launcher" "$contents/MacOS/$launcher"
cp "$moltenvk_library" "$contents/Frameworks/"
python3 "$here/launcher/make_icns.py" "$contents/Resources/AppIcon.icns"

# The bundle's version: the release's X.Y.Z (an untagged build's describe
# text starts with the last tag's).
short=$(printf '%s\n' "$version" | sed -n 's/^\([0-9][0-9]*\.[0-9][0-9]*\.[0-9][0-9]*\).*/\1/p')
[ -n "$short" ] || short=0.0.0
# The values as XML text: a title with '&' or '<' would make Info.plist
# unreadable (plutil -lint refuses it), and the app with it.
xml_text() { printf '%s' "$1" | sed -e 's/&/\&amp;/g' -e 's/</\&lt;/g' -e 's/>/\&gt;/g'; }
title_xml=$(xml_text "$TITLE")
launcher_xml=$(xml_text "$launcher")
version_xml=$(xml_text "$version")
cat > "$contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleDevelopmentRegion</key>
	<string>en</string>
	<key>CFBundleDisplayName</key>
	<string>$title_xml</string>
	<key>CFBundleExecutable</key>
	<string>$launcher_xml</string>
	<key>CFBundleIconFile</key>
	<string>AppIcon</string>
	<key>CFBundleIdentifier</key>
	<string>io.github.qilin1066.$game-qilinrecomp</string>
	<key>CFBundleInfoDictionaryVersion</key>
	<string>6.0</string>
	<key>CFBundleName</key>
	<string>$title_xml</string>
	<key>CFBundlePackageType</key>
	<string>APPL</string>
	<key>CFBundleShortVersionString</key>
	<string>$short</string>
	<key>CFBundleVersion</key>
	<string>$short</string>
	<key>LSApplicationCategoryType</key>
	<string>public.app-category.games</string>
	<key>LSMinimumSystemVersion</key>
	<string>14.5</string>
	<key>NSHighResolutionCapable</key>
	<true/>
	<key>NSHumanReadableCopyright</key>
	<string>$title_xml QilinRecomp $version_xml, All rights reserved. Built from your own game files; no game data included.</string>
</dict>
</plist>
EOF
plutil -lint "$contents/Info.plist"

# What the launcher needs to know about the game (games.sh), and the
# compiler: Apple's, from the Command Line Tools.
write_game_txt "$kit/game.txt" "$EXE" "/usr/bin/clang++"
fill "$here/README-macos.txt.in" > "$image/README.txt"
printf '%s\n' "$version" > "$kit/VERSION"

# Every licence of what's included, by component (games.sh), and MoltenVK's.
lic="$contents/Resources/LICENSES"
add_licences "$lic" "$build" "$root"
# MoltenVK (Apache-2.0) ships its own licence; its library also contains
# SPIRV-Cross and SPIRV-Tools (Apache-2.0), SPIRV-Headers' tables (MIT-style)
# and cereal (BSD-3-Clause), whose licences are taken at the revisions
# MoltenVK's release names (ExternalRevisions).
mkdir -p "$lic/MoltenVK"
cp "$moltenvk/LICENSE" "$lic/MoltenVK/LICENSE.txt"
for f in SPIRV-Cross SPIRV-Tools SPIRV-Headers cereal; do cp "$notices/$f-LICENSE" "$lic/MoltenVK/$f-LICENSE.txt"; done
cat > "$lic/MoltenVK/ABOUT.txt" <<EOF
Contents/Frameworks/libMoltenVK.dylib is MoltenVK ${MOLTENVK_VERSION:?set MOLTENVK_VERSION}
(https://github.com/KhronosGroup/MoltenVK), Vulkan over Apple's Metal, from
its release's MoltenVK-macos.tar (SHA-256 ${MOLTENVK_SHA256:?set MOLTENVK_SHA256}),
unchanged but for its code signature: it is signed again, ad hoc, with the
rest of the app. Its licence is LICENSE.txt (Apache-2.0). The library also
contains SPIRV-Cross and SPIRV-Tools (Apache-2.0), tables from SPIRV-Headers
and cereal (BSD-3-Clause), at the revisions MoltenVK names in its
ExternalRevisions folder: their licences are the other files here.

Contents/Resources/ios-kit/lib/lib${game}_ios_kit.a (the iOS kit, for "Play
on iPad") contains MoltenVK ${MOLTENVK_VERSION} too, built for iPadOS and iOS:
the static library (MoltenVK.xcframework, ios-arm64) from its release's
MoltenVK-ios.tar (SHA-256 ${MOLTENVK_IOS_SHA256:?set MOLTENVK_IOS_SHA256}),
unchanged, with the same contents and licences. The iOS kit's other parts
(SDL3, Dear ImGui, Vulkan-Headers, volk, AMD FidelityFX FSR 1 and SMAA) are
the ones whose licences are beside this folder.
EOF

# Every file the release holds (itself too), relative to the app: the
# launcher removes anything else from Resources/kit and Resources/LICENSES
# (tools/player-kit/launcher/tidy.hpp).
# Build the manifest only after a complete file scan.
(cd "$app" && find . -type f) > "$stage/files.raw"
printf '%s\n' './Contents/Resources/kit/files.txt' >> "$stage/files.raw"
LC_ALL=C sort -u "$stage/files.raw" > "$stage/files.sorted"
sed -e 's|^\./||' "$stage/files.sorted" > "$app/Contents/Resources/kit/files.txt"

# Signed ad hoc, the parts inside first, then the whole app (which seals
# every file in it). Not notarised: that needs a paid Apple developer account.
codesign --force --sign - "$contents/Frameworks/libMoltenVK.dylib"
codesign --force --sign - "$kit/qilin"
codesign --force --sign - "$kit/bin/shader_xlate-arm64"
codesign --force --sign - "$kit/bin/shader_xlate-x86_64"
# The kit's Pythons: their programs and native modules, inner ones first.
find "$kit/python-arm64" "$kit/python-x86_64" -type f \( -name '*.so' -o -name '*.dylib' -o -perm -u+x \) -print |
while IFS= read -r f; do
    if file "$f" | grep -q 'Mach-O'; then codesign --force --sign - "$f"; fi
done
codesign --force --sign - "$app"
codesign --verify --deep --strict --verbose=2 "$app"

# The disk image: the app, a link to /Applications to drag it onto, the readme.
cp "$root/recomplauncher.json" "$image/recomplauncher.json"
ln -s /Applications "$image/Applications"
if [ -d "$out" ]; then
    echo "Archive output path must be a file: $out" >&2
    exit 1
fi
# Create beside the destination so a failed build leaves its previous image intact.
archive_stage=$(mktemp -d "$(dirname "$out")/.qilin-package.XXXXXXXX")
made=no
for attempt in 1 2 3; do
    # hdiutil is known to fail now and then on a busy machine ("Resource busy").
    if hdiutil create -volname "$TITLE" -srcfolder "$image" -fs HFS+ -format UDZO -ov "$archive_stage/package.dmg"; then made=yes; break; fi
    echo "hdiutil create failed (attempt $attempt)" >&2
    sleep 5
done
[ "$made" = yes ] || { echo "can't make the disk image" >&2; exit 1; }
# Package both files before replacing the previous downloads.
rm "$image/Applications"
ditto -c -k "$image" "$archive_stage/package.zip"
python3 - "$archive_stage" "$zip_out" "$out" <<'PY'
import os
import sys
from pathlib import Path

staging, zip_path, dmg_path = map(Path, sys.argv[1:])
os.replace(staging / "package.zip", zip_path)
os.replace(staging / "package.dmg", dmg_path)
PY
echo "Packaged $out ($(du -h "$out" | cut -f1))"
