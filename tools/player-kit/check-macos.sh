#!/bin/sh
# Checks a game's macOS download as a player's Mac would see it (CI's smoke
# test, on Apple silicon and on Intel):
#   tools/player-kit/check-macos.sh <game> <download.dmg>
# Mounts the disk image; checks the app's layout (the iOS kit's too), that
# its programs and libraries are universal, its signature and files.txt
# (which lists the iOS kit's files too); and builds a program
# as the launcher builds the game, with the kit's build-flags.txt and Apple's
# /usr/bin/clang++ (tools/player-kit/link_check.cpp, the lifted code's
# stand-in, linked with the kit's library), then runs it.
set -eu
unset CDPATH  # (set, a relative cd can go to a folder of that name elsewhere and prints it: $(cd ... && pwd) would hold it twice)
[ $# -eq 2 ] || { echo "usage: tools/player-kit/check-macos.sh <game> <download.dmg>" >&2; exit 2; }
game=$1
here=$(cd "$(dirname "$0")" && pwd)
. "$here/package-path.sh"
dmg=$(package_path "$2")
. "$here/games.sh"
. "$here/smoke-flags.sh"
EXE=${EXE%.exe}
fail() { echo "check-macos: $*" >&2; exit 1; }
MACOS_MINIMUM=14.5   # the README's (Xcode 16's command line tools need it), and Info.plist's
IOS_MINIMUM=16.0     # package-ios-kit.sh's
[ -f "$dmg" ] || fail "no download image at $dmg"

# Whether version $1 is newer than $2 (dotted numbers, 14.5 < 14.10 < 15).
version_newer() {
    LC_ALL=C awk -v a="$1" -v b="$2" 'BEGIN {
        split(a, x, "."); split(b, y, ".")
        for (i = 1; i <= 3; i++) if (x[i] + 0 != y[i] + 0) exit !(x[i] + 0 > y[i] + 0)
        exit 1
    }'
}
# The newest minimum OS any part of a Mach-O program, library or archive is built for: every
# processor's slice and every object in an archive (LC_BUILD_VERSION's minos, or an older
# file's LC_VERSION_MIN_*). Fails if none says.
newest_minimum() {
    slices=$(lipo -archs "$1") || return 1
    : > "$scratch/load-commands.txt"
    for slice in $slices; do otool -arch "$slice" -l "$1" >> "$scratch/load-commands.txt" || return 1; done
    LC_ALL=C awk '
        function newer(a, b,   x, y, i) {
            split(a, x, "."); split(b, y, ".")
            for (i = 1; i <= 3; i++) if (x[i] + 0 != y[i] + 0) return (x[i] + 0 > y[i] + 0)
            return 0
        }
        $1 == "cmd" { cmd = $2 }
        (cmd == "LC_BUILD_VERSION" && $1 == "minos") || (cmd ~ /^LC_VERSION_MIN_/ && $1 == "version") {
            seen = 1
            if (best == "" || newer($2, best)) best = $2
        }
        END { if (!seen) exit 1; print best }' < "$scratch/load-commands.txt"
}

mnt=$(mktemp -d)
base=
attached=false
cleanup() {
    if $attached; then hdiutil detach "$mnt" -force >/dev/null 2>&1 || true; fi
    rmdir "$mnt" 2>/dev/null || true
    if [ -n "$base" ]; then rm -rf "$base"; fi
}
trap cleanup EXIT
base=$(mktemp -d)
scratch="$base/Käfer [1] d'été"  # (the game is built in a folder of the player's: any letters)
mkdir "$scratch"
hdiutil attach -nobrowse -readonly -noautoopen -mountpoint "$mnt" "$dmg" >/dev/null
attached=true
app="$mnt/$TITLE.app"
contents="$app/Contents"
kit="$contents/Resources/kit"
ios_kit="$contents/Resources/ios-kit"
lic="$contents/Resources/LICENSES"

# The layout.
for f in "$mnt/README.txt" "$contents/Info.plist" "$contents/MacOS/Play $TITLE" "$contents/Frameworks/libMoltenVK.dylib" \
         "$contents/Resources/AppIcon.icns" "$kit/qilin" "$kit/lib/lib${game}_kit.a" \
         "$kit/build-flags.txt" "$kit/game.txt" "$kit/files.txt" "$kit/VERSION" \
         "$lic/$PACKAGE/LICENSE.txt" "$lic/$PACKAGE/THIRD-PARTY-NOTICES.txt" "$lic/Vulkan-Headers/LICENSES/Apache-2.0.txt" "$lic/SDL3/LICENSE.txt" "$lic/MoltenVK/LICENSE.txt" "$lic/MoltenVK/SPIRV-Cross-LICENSE.txt" \
         "$lic/MoltenVK/cereal-LICENSE.txt" "$kit/python-arm64/bin/python3" "$kit/python-x86_64/bin/python3" \
         "$kit/lift/recomp/__main__.py" "$kit/lift/v130_dispatched.txt" "$kit/bin/shader_xlate-arm64" "$kit/bin/shader_xlate-x86_64" \
         "$kit/gpu/build_shader_cache.py" "$kit/gpu/shader_archives.py" "$kit/switch/nso_info.py" "$kit/tools/staged_output.py" \
         "$lic/AMD FidelityFX FSR 1/LICENSE.txt" "$lic/AMD FidelityFX FSR 3/LICENSE.txt" "$lic/SMAA/LICENSE.txt" \
         "$ios_kit/lib/lib${game}_ios_kit.a" "$ios_kit/build-flags.txt" \
         "$ios_kit/README-ios.txt" "$ios_kit/VERSION" "$ios_kit/xcode/QilinGame.xcodeproj/project.pbxproj" "$ios_kit/xcode/Info.plist" \
         "$ios_kit/xcode/Game.xcconfig" "$ios_kit/xcode/Assets.xcassets/AppIcon.appiconset/AppIcon.png"; do
    [ -s "$f" ] || fail "missing or empty: ${f#"$mnt/"}"
done
for h in $KIT_HEADERS; do
    [ -f "$kit/include/$h" ] && [ -f "$ios_kit/include/$h" ] || fail "missing: the kits' include/$h"
done
printf '%s\n' "$EXTRA_LICENCES" | while IFS= read -r f; do
    [ -z "$f" ] || [ -s "$lic/$f" ] || fail "missing: LICENSES/$f"
done || exit 1
# The iOS kit: arm64 devices (tools/player-kit/check-ios-kit.sh builds an app from it in CI).
[ "$(lipo -archs "$ios_kit/lib/lib${game}_ios_kit.a")" = arm64 ] || fail "the iOS kit's archive isn't arm64 only"
grep -qx 'sdk = iphoneos' "$ios_kit/build-flags.txt" || fail "the iOS kit isn't the device's"
cmp -s "$ios_kit/VERSION" "$kit/VERSION" || fail "the iOS kit is from another version"
[ -L "$mnt/Applications" ] && [ "$(readlink "$mnt/Applications")" = /Applications ] || fail "no link to /Applications"
[ -x "$contents/MacOS/Play $TITLE" ] && [ -x "$kit/qilin" ] || fail "the launcher or qilin isn't executable"
plutil -lint "$contents/Info.plist" >/dev/null
[ "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$contents/Info.plist")" = "Play $TITLE" ] || fail "CFBundleExecutable"
grep -qx "game=$game" "$kit/game.txt" || fail "game.txt: game"
grep -qx "exe=$EXE" "$kit/game.txt" || fail "game.txt: exe"
grep -qx "compiler=/usr/bin/clang++" "$kit/game.txt" || fail "game.txt: compiler"
if grep -q '^compiler_args' "$kit/game.txt"; then fail "game.txt has compiler_args"; fi

# Universal: Apple silicon and Intel.
for f in "$contents/MacOS/Play $TITLE" "$kit/qilin" "$kit/lib/lib${game}_kit.a" "$contents/Frameworks/libMoltenVK.dylib"; do
    archs=$(lipo -archs "$f")
    echo "$(basename "$f"): $archs"
    case " $archs " in *" arm64 "*) ;; *) fail "$f has no arm64";; esac
    case " $archs " in *" x86_64 "*) ;; *) fail "$f has no x86_64";; esac
done
lipo -info "$kit/lib/lib${game}_kit.a"

# Built for the oldest macOS the download is for: a part built for the packaging Mac's own,
# newer macOS starts there and nowhere older. The app says the same minimum to Finder.
[ "$(/usr/libexec/PlistBuddy -c 'Print :LSMinimumSystemVersion' "$contents/Info.plist")" = "$MACOS_MINIMUM" ] ||
    fail "Info.plist's LSMinimumSystemVersion isn't $MACOS_MINIMUM"
for f in "$contents/MacOS/Play $TITLE" "$kit/qilin" "$kit/lib/lib${game}_kit.a" "$contents/Frameworks/libMoltenVK.dylib" \
         "$kit/bin/shader_xlate-arm64" "$kit/bin/shader_xlate-x86_64"; do
    minimum=$(newest_minimum "$f") || fail "can't tell which macOS $(basename "$f") is built for"
    echo "$(basename "$f"): macOS $minimum or newer"
    if version_newer "$minimum" "$MACOS_MINIMUM"; then fail "$(basename "$f") needs macOS $minimum, newer than $MACOS_MINIMUM"; fi
done
minimum=$(newest_minimum "$ios_kit/lib/lib${game}_ios_kit.a") || fail "can't tell which iOS the iOS kit is built for"
echo "lib${game}_ios_kit.a: iOS $minimum or newer"
if version_newer "$minimum" "$IOS_MINIMUM"; then fail "the iOS kit needs iOS $minimum, newer than $IOS_MINIMUM"; fi

# Signed (ad hoc), every file sealed as it was packaged.
codesign --verify --deep --strict --verbose=2 "$app"
codesign -dv "$app" 2>&1 | grep -q 'Signature=adhoc' || fail "the app isn't signed ad hoc"

# files.txt names every file the release holds, and nothing else, in the kits and the licences.
(cd "$app" && while IFS= read -r f; do [ -f "$f" ] || fail "files.txt names $f, which isn't there"; done < "$kit/files.txt")
(cd "$app" && find Contents/Resources/kit Contents/Resources/ios-kit Contents/Resources/LICENSES -type f | LC_ALL=C sort) > "$scratch/found.txt"
grep -E '^Contents/Resources/(kit|ios-kit|LICENSES)/' "$kit/files.txt" > "$scratch/listed.txt"
diff "$scratch/listed.txt" "$scratch/found.txt" || fail "files.txt and the app disagree"

# The same app in the zip the launcher's own update downloads: unpacked, still sealed, and no other than the image's.
zip="${dmg%-macos.dmg}-macos-universal.zip"
[ -f "$zip" ] || fail "no ${zip##*/} beside the disk image"
mkdir "$scratch/zip"
ditto -x -k "$zip" "$scratch/zip"
codesign --verify --deep --strict "$scratch/zip/$TITLE.app" || fail "the app in ${zip##*/} isn't as it was signed"
diff -r "$app" "$scratch/zip/$TITLE.app" > /dev/null || fail "the app in ${zip##*/} isn't the disk image's"
rm -rf "$scratch/zip"

"$kit/qilin" --version
# This Mac's shader translator starts on its own (self-contained, signed with
# the app: Apple silicon runs nothing unsigned).
set +e
DOTNET_ROOT=/nonexistent "$kit/bin/shader_xlate-$(uname -m)" > "$scratch/xlate.log" 2>&1
code=$?
set -e
[ "$code" -eq 2 ] && grep -q '^usage: shader_xlate' "$scratch/xlate.log" || { cat "$scratch/xlate.log"; fail "the kit's shader translator didn't start (exit $code)"; }
# The launcher's identify contract: JSON on standard output, and the exit
# code for a stand-in that isn't the game (game.conf's IDENTIFY_STANDIN_EXIT).
printf '\011\000' > "$scratch/standin.bin"
set +e
"$kit/qilin" identify "$scratch/standin.bin" --json > "$scratch/identify.json" 2> "$scratch/identify.log"
code=$?
set -e
[ "$code" -eq "$IDENTIFY_STANDIN_EXIT" ] && grep -q '"ok": false' "$scratch/identify.json" || { cat "$scratch/identify.json" "$scratch/identify.log"; fail "qilin identify said $code"; }

# The compiler follows this process architecture, including under Rosetta.
arch=$(uname -m)
case $arch in arm64|x86_64) ;; *) fail "unsupported macOS architecture: $arch" ;; esac
# This Mac's Python (qilin takes the one for its processor) has what the lifter imports.
py="$kit/python-$arch/bin/python3"
"$py" -I -B "$kit/gpu/build_shader_cache.py" --help >/dev/null || fail "the kit's shader scripts cannot run in isolation"
"$py" -I -c "import sys; sys.path.insert(0, sys.argv[1]); import capstone, lz4.block, recomp.nso; print('python', sys.version.split()[0])" "$kit/lift" ||
    fail "the kit's $arch Python can't load the lifter"

# The game's build, as the launcher does it (build.cpp): from work/, the
# flags with $kit for the kit's folder, this Mac's own `<name>.<arch>`.
flags_file="$kit/build-flags.txt"
flags() {
    smoke_flag_value "$1" "$flags_file" || true
    smoke_flag_value "$1.$arch" "$flags_file" || true
}
native_flags=$(smoke_flag_value "native.$arch" "$flags_file") ||
    native_flags=$(smoke_flag_value native "$flags_file") ||
    native_flags=-march=native
compile_flags="$(flags cxxflags) $native_flags"
link_flags=$(flags ldflags)
link_libs=$(flags libs)
# Arguments one by one, $kit made the kit's path after splitting (paths have spaces).
[ -n "$(flags cxxflags)" ] || fail "build-flags.txt has no cxxflags"
cp "$here/link_check.cpp" "$scratch/stand_in.cpp"
echo "> /usr/bin/clang++ $compile_flags -c stand_in.cpp"
(cd "$scratch" && smoke_build "$kit" "$game" "$compile_flags" '' /usr/bin/clang++ '' -c stand_in.cpp -o stand_in.o)
(cd "$scratch" && smoke_build "$kit" "$game" "$link_flags" "$link_libs" /usr/bin/clang++ '' -o "$EXE" stand_in.o)
file "$scratch/$EXE"
lipo -archs "$scratch/$EXE" | grep -qx "$arch" || fail "the game isn't built for $arch only"
otool -L "$scratch/$EXE"
# Started without its game folder it stops at once with its usage (game.conf's
# USAGE_EXIT), having loaded every library it links and reserved the guest's
# memory. 10 starts: macOS 26's malloc reserves 12 GiB at a random place before
# main, and the game starts itself again when that is in a guest range.
restarts=0
for run in 1 2 3 4 5 6 7 8 9 10; do
    set +e
    (cd "$scratch" && "./$EXE") > "$scratch/run.txt" 2>&1
    code=$?
    set -e
    [ "$run" = 1 ] && cat "$scratch/run.txt"
    again=$(grep -c '^memory: .*starting again' "$scratch/run.txt" || true)
    if [ "$again" != 0 ]; then grep '^memory: ' "$scratch/run.txt"; restarts=$((restarts + again)); fi
    [ "$code" = "$USAGE_EXIT" ] && grep -q '^usage: ' "$scratch/run.txt" || { cat "$scratch/run.txt"; fail "start $run of the stand-in game ended with $code, not its usage"; }
done
echo "check-macos: 10 starts, $restarts started again for memory"
echo "check-macos: $dmg is good for $arch"
