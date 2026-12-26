#!/bin/bash
# Compiles the Android app's Java without Gradle, warnings as errors, and
# refuses calls newer than the app's minSdk (check-java-api.py): the APK's own
# build runs for releases only, too late to hear of either.
#
#   check-java.sh <SDL source folder>
#
# ANDROID_HOME names the Android SDK, with the build-tools and the platform
# app/build.gradle names; javac is JAVA_HOME's, or PATH's.
set -euo pipefail
unset CDPATH
[ $# = 1 ] || { echo "usage: $0 <SDL source folder>" >&2; exit 2; }
: "${ANDROID_HOME:?Set ANDROID_HOME to the Android SDK folder}"
here=$(cd "$(dirname "$0")" && pwd)
sdl=$1/android-project/app/src/main/java
app=$here/android/app
[ -d "$sdl" ] || { echo "no Java sources of SDL in $sdl" >&2; exit 2; }

setting() { tr -d '\r' < "$app/build.gradle" | sed -n "s/^ *$1 '\{0,1\}\([^' ]*\)'\{0,1\} *\$/\1/p" | head -n 1; }
package=$(setting namespace); level=$(setting compileSdk); oldest=$(setting minSdk); tools=$(setting buildToolsVersion)
[ -n "$package" ] && [ -n "$level" ] && [ -n "$oldest" ] && [ -n "$tools" ] || { echo "app/build.gradle names no namespace, compileSdk, minSdk or buildToolsVersion" >&2; exit 2; }
platform=$ANDROID_HOME/platforms/android-$level
[ -f "$platform/android.jar" ] || { echo "no Android platform $level in $ANDROID_HOME" >&2; exit 2; }
javac=${JAVA_HOME:+$JAVA_HOME/bin/}javac
python=python3; command -v python3 > /dev/null 2>&1 && python3 -c '' 2> /dev/null || python=python

work=$(mktemp -d "${TMPDIR:-/tmp}/check-java.XXXXXX")
trap 'rm -rf "$work"' EXIT
# (On Windows the SDK's programs and javac don't know Git Bash's folders.)
native() { if command -v cygpath > /dev/null 2>&1; then cygpath -m "$1"; else printf '%s\n' "$1"; fi; }
work_native=$(native "$work"); platform=$(native "$platform"); app=$(native "$app"); sdl=$(native "$sdl")

# What Gradle generates: R from the resources (and build.gradle's resValue lines), and BuildConfig.
mkdir -p "$work/res/values" "$work/gen/${package//.//}" "$work/classes"
{
    echo '<?xml version="1.0" encoding="utf-8"?><resources>'
    tr -d '\r' < "$app/build.gradle" | sed -n "s/^ *resValue 'string', '\([^']*\)', '\([^']*\)'\$/<string name=\"\1\">\2<\/string>/p"
    echo '</resources>'
} > "$work/res/values/gradle.xml"
aapt2=$ANDROID_HOME/build-tools/$tools/aapt2
"$aapt2" compile --dir "$app/src/main/res" -o "$work_native/app.zip"
"$aapt2" compile --dir "$work_native/res" -o "$work_native/gradle.zip"
sed "s/<manifest /<manifest package=\"$package\" /" "$app/src/main/AndroidManifest.xml" > "$work/AndroidManifest.xml"
"$aapt2" link --manifest "$work_native/AndroidManifest.xml" -I "$platform/android.jar" --min-sdk-version "$oldest" \
    --target-sdk-version "$level" --java "$work_native/gen" -o "$work_native/app.apk" "$work_native/app.zip" "$work_native/gradle.zip"
printf 'package %s;\nfinal class BuildConfig { static final boolean DEBUG = Boolean.parseBoolean("true"); static final String VERSION_NAME = "check"; }\n' "$package" \
    > "$work/gen/${package//.//}/BuildConfig.java"

# SDL's own warnings aren't ours: its classes first, quietly.
mkdir -p "$work/sdl"
find "$sdl" -name '*.java' | sed 's/.*/"&"/' > "$work/sdl.txt"
"$javac" -encoding UTF-8 -nowarn -Xlint:none -cp "$platform/android.jar" -d "$work_native/sdl" "@$work_native/sdl.txt"
find "$app/src/main/java" "$work_native/gen" -name '*.java' | sed 's/.*/"&"/' > "$work/app.txt"
separator=:; case "$work_native" in ?:/*) separator=';' ;; esac
"$javac" -encoding UTF-8 -Xlint:all,-serial,-options,-processing,-classfile -Werror \
    -cp "$platform/android.jar$separator$work_native/sdl" -d "$work_native/classes" "@$work_native/app.txt"
"$python" "$(native "$here/check-java-api.py")" --sdk "$platform" --min "$oldest" "$work_native/classes"
