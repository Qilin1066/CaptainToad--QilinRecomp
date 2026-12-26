#!/bin/bash
# Builds the Android APK that builds the player's own game on the phone: the
# game's runtime and qilin cross-built for Android, the lifter's Python with
# capstone and lz4 (build-android-python-tools.py), the shader translator for
# Android (tools/gpu/publish_translator.py), zig's compiler for Linux to
# compile the lifted code there, and the app (tools/player-kit/android) that
# runs them (DeviceBuild.java).
#
#   build-android-apk.sh <version> <output folder>
#
# Writes <PACKAGE>-<version>-android.apk (ARM64, release, signed when
# QILIN_KEYSTORE is set) and <PACKAGE>-<version>-android-selftest.apk (x86_64,
# debug: CI's emulator check, LauncherActivity's qilin.selftest extra, which
# runs without ARM translation; it has no shader translator, which the check
# doesn't run) to the output folder.
#
# Environment:
#   ANDROID_HOME   the Android SDK, with build-tools 35.0.0 and platform 35
#   ANDROID_NDK    NDK r29 (29.0.14206865), the one the runtime is built with
#   DEVICE_ZIG     zig 0.17.1's executable for aarch64 Linux, in its unpacked release (checked by package-android.py)
#   DEVICE_ZIG_X86_64  the same for x86_64 Linux, for the self-test APK
#   dotnet         the .NET 10 SDK on PATH, for the shader translator
#   QILIN_KEYSTORE, QILIN_KEYSTORE_PASSWORD, QILIN_KEY_ALIAS, QILIN_KEY_PASSWORD
#                  the release key (app/build.gradle); unset, the release APK is unsigned
set -euo pipefail
unset CDPATH  # (set, a relative cd can go to a folder of that name elsewhere and prints it: $(cd ... && pwd) would hold it twice)
[ $# = 2 ] || { echo "usage: $0 <version> <output folder>" >&2; exit 2; }
version=$1
if [[ ! "$version" =~ ^[a-zA-Z0-9][a-zA-Z0-9._+-]*$ ]]; then
    echo "Invalid Android build version: $version" >&2
    exit 2
fi
code=1
if [[ "$version" =~ ^([0-9]{1,4})\.([0-9]{1,3})(\.([0-9]{1,3}))?$ ]]; then
    major=${BASH_REMATCH[1]}
    minor=${BASH_REMATCH[2]}
    patch=${BASH_REMATCH[4]:-0}
    code=$((10#$major * 1000000 + 10#$minor * 1000 + 10#$patch))
    if ((code < 1 || code > 2100000000)); then
        echo "Android versionCode is out of range: $code" >&2
        exit 2
    fi
elif [[ "$version" =~ ^[0-9.]+$ && "$version" == *.* ]]; then
    echo "Invalid numeric Android build version: $version" >&2
    exit 2
fi
: "${ANDROID_HOME:?Set ANDROID_HOME to the Android SDK folder}"
: "${ANDROID_NDK:?Set ANDROID_NDK to the pinned NDK folder}"
: "${DEVICE_ZIG:?Set DEVICE_ZIG to the ARM64 device compiler}"
: "${DEVICE_ZIG_X86_64:?Set DEVICE_ZIG_X86_64 to the x86-64 device compiler}"
build_tools=$ANDROID_HOME/build-tools/35.0.0
if [ ! -x "$build_tools/zipalign" ] || [ ! -x "$build_tools/aapt2" ] || { [ -n "${QILIN_KEYSTORE:-}" ] && [ ! -x "$build_tools/apksigner" ]; }; then
    echo "Missing Android package verification tools in $build_tools" >&2
    exit 2
fi
out=$(mkdir -p "$2" && cd "$2" && pwd)
root=$(cd "$(dirname "$0")/../.." && pwd)
here=$root/tools/player-kit
builds=${QILIN_ANDROID_BUILD:-$root/build-android}

# This project's part: the archive of the runtime and the programs the APK carries.
game=captaintoad
kit_targets="captaintoad_kit captaintoad_kit_link_check qilin"

. "$here/games.sh"
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT

# The shader translator for the phone (ARM64 only), and its licences for game.conf's game_licences.
xlate=$builds/shader_xlate
python3 "$root/tools/gpu/publish_translator.py" --out "$xlate" --rid linux-bionic-arm64 --android-ndk "$ANDROID_NDK"
cat "$xlate/SHA256SUMS"

# The Android project for one ABI, built with gradle's tasks: build_apk <abi> <zig> <tasks...>
build_apk() {
    abi=$1; zig=$2; shift 2
    build=$builds/$abi
    python_tools=$builds/python-$abi
    python3 "$here/build-android-python-tools.py" --ndk "$ANDROID_NDK" --abi "$abi" --output "$python_tools"
    "$here/try-again.sh" cmake -S "$root" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
        -DANDROID_ABI="$abi" -DANDROID_PLATFORM=android-33 -DANDROID_STL=c++_static \
        -DQILIN_PLAYER_KIT=ON -DQILIN_WERROR=ON
    # shellcheck disable=SC2086
    cmake --build "$build" --target $kit_targets --parallel "$(nproc)"
    # What the player's phone links and loads, with stand-ins for the lifted code: 16 KB pages, no library it lacks.
    python3 "$here/check-android-libs.py" --ndk "$ANDROID_NDK" --abi "$abi" "$build/libcaptaintoad_kit_link_check.so"

    # The licences kit-python.sh and kit-shaders.sh leave for game_licences, from what this APK carries.
    lic=$build/kit-python-licences
    rm -rf "$lic" && mkdir -p "$lic/Python" "$lic/capstone" "$lic/python-lz4"
    cp "$python_tools/python-android/prefix/lib/python3.14/LICENSE.txt" "$lic/Python/LICENSE.txt"
    cat > "$lic/Python/ABOUT.txt" <<'EOF'
The APK's Python is CPython 3.14.11's Android release from python.org,
unchanged but for the parts left out (the tests, IDLE, tkinter, ensurepip,
SQLite and other modules the build has no use for).
CPython is under the Python Software Foundation License: LICENSE.txt, which
also lists the software CPython incorporates. It comes with OpenSSL
(Apache-2.0). It runs the lifter and nothing else.
EOF
    cp "$python_tools/capstone-5.0.7/LICENSE.TXT" "$lic/capstone/LICENSE.txt"
    cp "$python_tools/lz4-4.4.5/LICENSE" "$lic/python-lz4/LICENSE.txt"
    shaders=$build/kit-shader-licences
    rm -rf "$shaders" && mkdir -p "$shaders"
    cp "$xlate/linux-bionic-arm64/LICENSES/Ryubing-LICENSE.txt" "$shaders/LICENSE.txt"
    cp "$xlate/linux-bionic-arm64/LICENSES/dotnet-runtime-LICENSE.txt" "$shaders/dotnet-LICENSE.txt"
    cp "$xlate/linux-bionic-arm64/LICENSES/dotnet-runtime-THIRD-PARTY-NOTICES.txt" "$shaders/dotnet-THIRD-PARTY-NOTICES.txt"
    rm -rf "$stage/licences-$abi"
    add_licences "$stage/licences-$abi" "$build" "$root"

    translator=()
    [ "$abi" = arm64-v8a ] && translator=(--translator "$xlate/linux-bionic-arm64/shader_xlate")
    project=$stage/project-$abi
    python3 "$here/package-android.py" "$build" --sdl "$build/_deps/sdl3-src" --licenses "$stage/licences-$abi" \
        --ndk "$ANDROID_NDK" --device-zig "$zig" --abi "$abi" --output "$project" \
        --python-prefix "$python_tools/python-android/prefix" --python-tools "$python_tools/python-tools" \
        --capstone-library "$python_tools/capstone-native/libcapstone.so" \
        --capstone-source "$python_tools/capstone-5.0.7" --lz4-source "$python_tools/lz4-4.4.5" "${translator[@]}"
    if [ "$abi" = x86_64 ]; then  # the self-test APK: its tracer, for a program the system call filter stops
        "$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/x86_64-linux-android33-clang" -O2 -Wall -Werror \
            "$here/android/selftest-trace.c" -o "$(find "$project" -type d -path "*jniLibs/x86_64")/libqilin_trace.so"
    fi
    cp "$build/_deps/sdl3-src/android-project/gradlew" "$project/"
    chmod +x "$project/gradlew"
    (cd "$project" && "$here/try-again.sh" ./gradlew --no-daemon --max-workers 2 -PqilinVersion="$version" -PqilinVersionCode="$code" \
        -PqilinNdk="$ANDROID_NDK" -PqilinAbi="$abi" "$@")
}

build_apk arm64-v8a "$DEVICE_ZIG" assembleRelease
apks=$stage/project-arm64-v8a/app/build/outputs/apk
release=$apks/release/app-release.apk
[ -f "$release" ] || release=$apks/release/app-release-unsigned.apk
build_apk x86_64 "$DEVICE_ZIG_X86_64" assembleDebug
selftest=$stage/project-x86_64/app/build/outputs/apk/debug/app-debug.apk
# (As merged: a library's own manifest can bring permissions along.)
asked=$("$build_tools/aapt2" dump permissions "$release" | tr -d '\r' | sed -n "s/^uses-permission: name='\(android\.permission\.\)\{0,1\}\(.*\)'\$/\2/p" | LC_ALL=C sort | tr '\n' ' ')
wanted=$(tr -d '\r' < "$here/android/app/src/main/AndroidManifest.xml" | sed -n 's/.*<uses-permission android:name="\(android\.permission\.\)\{0,1\}\([^"]*\)".*/\2/p' | LC_ALL=C sort | tr '\n' ' ')
[ -n "$wanted" ] && [ "$asked" = "$wanted" ] || { echo "the APK asks for other permissions than its manifest's ($wanted): $asked" >&2; exit 1; }
"$build_tools/zipalign" -c -P 16 4 "$release"
"$build_tools/zipalign" -c -P 16 4 "$selftest"
if [ -n "${QILIN_KEYSTORE:-}" ]; then
    "$build_tools/apksigner" verify --print-certs "$release"
fi
python3 "$here/publish-android-apks.py" "$out" "$PACKAGE-$version" "$release" "$selftest"
