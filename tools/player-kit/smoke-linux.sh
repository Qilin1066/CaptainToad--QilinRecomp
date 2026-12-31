#!/bin/sh
# Checks a built Linux download as a player would get it, without game
# files and without starting the launcher's window or the game:
#   tools/player-kit/smoke-linux.sh <download.tar.gz> [oldest glibc, default 2.35]
#
# Unpacks it into an empty folder, then: the layout and kit/files.txt (both
# ways); the bundled zig runs, and with build-flags.txt as the launcher
# reads it ($kit, the native line) compiles, links and runs a small C++23
# program; the kit's library links into a game program with empty
# function tables (tools/player-kit/link_check.cpp, as the launcher links the
# lifted code), which runs as far as its usage; qilin starts and keeps the
# identify contract on a stand-in; the kit's Python imports what the lifter
# needs; and the launcher, qilin and that program need nothing newer
# than the given glibc, and no C++ or SDL library from the system.
# QILIN_ARM64_BASELINE_TEST=1 also runs both programs under QEMU's Cortex-A53
# (without SVE/LSE), so an ARM build runner's extensions cannot hide a bad
# CPU target in the player's compile or the C++ libraries built at link time.
set -eu
unset CDPATH  # (set, a relative cd can go to a folder of that name elsewhere and prints it: $(cd ... && pwd) would hold it twice)
[ $# -ge 1 ] && [ $# -le 2 ] || { echo "usage: tools/player-kit/smoke-linux.sh <download.tar.gz> [oldest glibc]" >&2; exit 2; }
floor=${2:-2.35}
here=$(cd "$(dirname "$0")" && pwd)
. "$here/package-path.sh"
tarball=$(package_path "$1")
fail() { echo "smoke test: $*" >&2; exit 1; }
[ -f "$tarball" ] || fail "no download archive at $tarball"
scratch=$(mktemp -d)
trap 'chmod -R u+w "$scratch"; rm -rf "$scratch"' EXIT

# A folder as players have them: spaces, brackets, an apostrophe, a dollar sign and letters outside ASCII.
unpacked="$scratch/Downloads [new] d'été, Käfer \$1"
mkdir "$unpacked"
tar -xzf "$tarball" -C "$unpacked"
top=
for entry in "$unpacked/"* "$unpacked/".[!.]* "$unpacked/"..?*; do
    if [ -e "$entry" ] || [ -L "$entry" ]; then
        [ -z "$top" ] && [ -d "$entry" ] && [ ! -L "$entry" ] || fail "the download should hold one folder"
        top=$entry
    fi
done
[ -n "$top" ] || fail "the download should hold one folder"
kit="$top/kit"
# game.txt as the launcher reads it (kit_text.hpp): spaces around '=', a later line wins.
. "$here/smoke-flags.sh"
setting() { smoke_flag_value "$1" "$kit/game.txt" || true; }
title=$(setting title)
exe=$(setting exe)
[ -n "$title" ] && [ -n "$exe" ] || fail "kit/game.txt has no title or exe"
game=$(setting game)
. "$here/games.sh"
case $exe in *.exe) fail "game.txt's exe is $exe: no .exe on Linux" ;; esac
grep -qx 'compiler=toolchain/zig/zig' "$kit/game.txt" && grep -qx 'compiler_args=c++' "$kit/game.txt" || fail "game.txt doesn't name zig as the compiler"
for f in "Play $title" "If nothing opens.sh" README.txt kit/qilin kit/build-flags.txt kit/files.txt kit/VERSION kit/icon.png kit/toolchain/zig/zig \
         kit/python/bin/python3 kit/lift/recomp/__main__.py kit/lift/v130_dispatched.txt \
         kit/bin/shader_xlate kit/gpu/build_shader_cache.py kit/gpu/shader_archives.py kit/switch/nso_info.py \
         kit/tools/staged_output.py; do
    [ -f "$top/$f" ] || fail "no $f"
done
for f in "Play $title" "If nothing opens.sh" kit/qilin kit/toolchain/zig/zig kit/bin/shader_xlate; do [ -x "$top/$f" ] || fail "$f isn't executable"; done
grep -qx "needs=$floor" "$top/If nothing opens.sh" || fail "If nothing opens.sh names another glibc than $floor"
[ -f "$kit/lib/lib${game}_kit.a" ] || fail "no kit/lib/lib${game}_kit.a"
for h in $KIT_HEADERS; do [ -f "$kit/include/$h" ] || fail "kit/include lacks the runtime's $h"; done
[ -n "$(ls "$kit/include")" ] || fail "kit/include is empty"
[ -n "$(ls "$top/LICENSES")" ] || fail "LICENSES is empty"
for f in "$PACKAGE/LICENSE.txt" "$PACKAGE/THIRD-PARTY-NOTICES.txt" Vulkan-Headers/LICENSES/Apache-2.0.txt zig/LICENSE zig/lib/libcxx/LICENSE.TXT SDL3/LICENSE.txt "Dear ImGui/LICENSE.txt" volk/LICENSE.md \
         "AMD FidelityFX FSR 1/LICENSE.txt" "AMD FidelityFX FSR 3/LICENSE.txt" SMAA/LICENSE.txt; do
    [ -s "$top/LICENSES/$f" ] || fail "no LICENSES/$f"
done
printf '%s\n' "$EXTRA_LICENCES" | while IFS= read -r f; do
    [ -z "$f" ] || [ -s "$top/LICENSES/$f" ] || fail "no LICENSES/$f"
done || exit 1
head -c 8 "$kit/icon.png" | od -An -tx1 | tr -d ' \n' | grep -q '^89504e470d0a1a0a$' || fail "kit/icon.png isn't a PNG"
# files.txt names every file, and only those (but the two beside the launcher that its own update may not bring: package-linux.sh).
(cd "$top" && find . -type f ! -path ./recomplauncher.json ! -path "./If nothing opens.sh" | sed 's|^\./||' | LC_ALL=C sort) > "$scratch/present.txt"
LC_ALL=C sort "$kit/files.txt" > "$scratch/listed.txt"
cmp -s "$scratch/present.txt" "$scratch/listed.txt" || { diff "$scratch/listed.txt" "$scratch/present.txt" | head -20; fail "kit/files.txt doesn't match the files"; }
echo "layout: ok ($(wc -l < "$kit/files.txt") files)"
# From here on the download can only be read, as from another account's folder or a read-only drive: nothing of the kit
# may want to write beside itself.
chmod -R a-w "$top"

# zig, with a cache of its own, as on a player's computer the first time.
export ZIG_GLOBAL_CACHE_DIR="$scratch/zig-cache" ZIG_LOCAL_CACHE_DIR="$scratch/zig-cache"
zig="$kit/toolchain/zig/zig"
# (Not piped straight into head: a zig that doesn't run would pass unnoticed.)
zig_version=$("$zig" c++ --version) || fail "the bundled zig doesn't run"
printf '%s\n' "$zig_version" | head -1

# build-flags.txt as the launcher reads it (build.cpp): `name = value`, $kit the kit.
flags_file="$kit/build-flags.txt"
flag() { smoke_flag_value "$1" "$flags_file" || true; }
default_game=$(smoke_flag_value game "$kit/game.txt" || true)
compile_cc() (
    compile_flags=$1
    shift
    smoke_build "$kit" "$default_game" "$compile_flags" '' "$zig" c++ "$@"
)
link_cc() (
    link_game=$1
    shift
    smoke_build "$kit" "${link_game:-$default_game}" "$ldflags" "$libs" "$zig" c++ "$@"
)

cxxflags=$(flag cxxflags)
native=$(flag native)
ldflags=$(flag ldflags)
libs=$(flag libs)
[ -n "$cxxflags" ] && [ -n "$libs" ] || fail "build-flags.txt has no cxxflags or libs"
# The system libraries alone, for the small test programs: the kit's archive holds the game's own main(), so a
# program with a main of its own links against the rest (the kit itself is linked below, with link_check.cpp).
sys_libs=$(printf '%s\n' "$libs" | sed 's/-Wl,--whole-archive [^ ]* -Wl,--no-whole-archive//')
[ -n "$native" ] || fail "build-flags.txt has no native line"
# The target named, for compiling and linking: not this system's own, whatever it is (player-kit.cmake).
for f in "$cxxflags" "$ldflags"; do
    case $f in *"-target $(uname -m)-linux-gnu.$floor "*) ;; *) fail "build-flags.txt doesn't name the target (glibc $floor): $f" ;; esac
done
echo "native: $native"

cat > "$scratch/hello.cpp" <<'EOF'
#include <atomic>
#include <cstdio>
#include <expected>
#include <string>
#include <thread>
#include <vector>
static std::expected<int, std::string> half(int n) {
    if (n % 2) return std::unexpected(std::string("odd"));
    return n / 2;
}
int main() {
#if defined(__aarch64__) && defined(__ARM_FEATURE_SVE)
    // Exercise the compiler's advertised instruction set even if this small
    // test's loops would not otherwise be vectorised. This must not reach an
    // ARM64 player whose CPU/kernel does not provide SVE (MetropolisStreetRacer--QilinRecomp#4).
    asm volatile("cntb x9" ::: "x9");
#endif
    std::vector<std::thread> pool;
    std::atomic<int> sum{0};
    for (int i = 0; i < 4; ++i) pool.emplace_back([&sum, i] { sum += i; });
    for (auto& t : pool) t.join();
    const auto h = half(84);
    std::printf("hello %d %s\n", h ? *h + sum.load() : -1, half(3) ? "?" : half(3).error().c_str());
    return 0;
}
EOF
cd "$scratch"
# shellcheck disable=SC2086
compile_cc "$cxxflags $native" -c hello.cpp -o hello.o
# shellcheck disable=SC2086
compile_cc "$ldflags" -o hello hello.o $sys_libs
said=$(./hello) || fail "the compiled program failed (exit $?): $said"
[ "$said" = "hello 48 odd" ] || fail "the compiled program said: $said"
echo "compile, link and run: ok"

# The kit's library with empty function tables: the launcher's link. Run
# without its game folder, the game stops at once with its usage (game.conf's
# USAGE_EXIT), having loaded every library it links.
# shellcheck disable=SC2086
compile_cc "$cxxflags $native" -c "$here/link_check.cpp" -o link_check.o
# shellcheck disable=SC2086
link_cc '' -o "$exe" link_check.o
set +e
"./$exe" > run.txt 2>&1
code=$?
set -e
[ "$code" -eq "$USAGE_EXIT" ] && grep -q '^usage: ' run.txt || { cat run.txt; fail "the stand-in game ended with $code, not its usage"; }
# SDL3 is built without a word when libusb's headers aren't there, and then reads no Switch 2 controller.
grep -aq 'libusb-1\.0\.so' "$exe" || fail "SDL3 in $exe was built without libusb (Switch 2 controllers)"
echo "kit link: ok ($(du -h "$exe" | cut -f1))"

if [ "${QILIN_ARM64_BASELINE_TEST:-0}" = 1 ]; then
    command -v qemu-aarch64 >/dev/null || fail "ARM64 baseline check needs qemu-aarch64"
    # A negative control proves that the emulator really rejects the extension
    # implicated in MetropolisStreetRacer--QilinRecomp#4; merely running on a
    # modern ARM build runner cannot.
    cat > sve-control.cpp <<'EOF'
int main() { asm volatile("cntb x9" ::: "x9"); return 0; }
EOF
    # shellcheck disable=SC2086
    compile_cc "$cxxflags" -mcpu=cortex_x3 -c sve-control.cpp -o sve-control.o
    # shellcheck disable=SC2086
    compile_cc "$ldflags" -o sve-control sve-control.o $sys_libs
    set +e
    (ulimit -c 0; qemu-aarch64 -cpu cortex-a53 ./sve-control) > sve-control.txt 2>&1
    code=$?
    set -e
    [ "$code" -eq 132 ] || { cat sve-control.txt; fail "SVE negative control ended with $code instead of SIGILL (132)"; }
    echo "baseline ARM64 negative control: unsupported SVE is rejected"
    [ "$(qemu-aarch64 -cpu cortex-a53 ./hello)" = "hello 48 odd" ] || fail "compiled C++ program does not run on baseline ARM64"
    set +e
    qemu-aarch64 -cpu cortex-a53 "./$exe" > baseline-run.txt 2>&1
    code=$?
    set -e
    [ "$code" -eq "$USAGE_EXIT" ] && grep -q '^usage: ' baseline-run.txt || { cat baseline-run.txt; fail "baseline ARM64 game startup ended with $code, not its usage"; }
    echo "baseline ARM64: compiled C++ and linked runtime run without SVE/LSE"
fi

# The launcher starts, inside a frontend's AppImage too, and says what it can do (no window).
"$top/Play $title" --help | grep -q -e '--setup' || fail "the launcher doesn't start"
APPDIR=/tmp/.mount_smoke LD_LIBRARY_PATH=/tmp/.mount_smoke/usr/lib "$top/Play $title" --help | grep -q -e '--setup' ||
    fail "the launcher doesn't start from an AppImage"
echo "launcher: starts"

# qilin starts; the kit's Python runs and has what the lifter imports.
"$kit/qilin" --version
printf '\011\000' > standin.bin
"$kit/python/bin/python3" -I -c "import sys; sys.path.insert(0, sys.argv[1]); import capstone, lz4.block, recomp.nso; print('python', sys.version.split()[0], 'capstone', capstone.__version__)" "$kit/lift" ||
    fail "the kit's Python can't load the lifter"
# The shader translator starts on its own (self-contained: no .NET on the
# player's computer) and the kit's Python loads the scripts that run it.
set +e
DOTNET_ROOT=/nonexistent "$kit/bin/shader_xlate" > xlate.log 2>&1
code=$?
set -e
[ "$code" -eq 2 ] && grep -q '^usage: shader_xlate' xlate.log || { cat xlate.log; fail "the kit's shader translator didn't start (exit $code)"; }
# ... nor needs a home folder or a language set (a service, a frontend, a container start programs with neither).
set +e
env -i PATH="$PATH" TMPDIR=/nonexistent "$kit/bin/shader_xlate" > xlate.log 2>&1
code=$?
set -e
[ "$code" -eq 2 ] && grep -q '^usage: shader_xlate' xlate.log || { cat xlate.log; fail "the kit's shader translator didn't start without HOME (exit $code)"; }
env -i PATH="$PATH" LC_ALL=C "$kit/python/bin/python3" -I -B "$kit/gpu/build_shader_cache.py" --romfs "$kit/missing" --work . > python.log 2>&1 || true
grep -q "no RomFS directory at .*d'été, Käfer" python.log || { cat python.log; fail "the kit's Python can't name a folder with accents in the C locale"; }
"$kit/python/bin/python3" -I -B "$kit/gpu/build_shader_cache.py" --help > /dev/null || fail "the kit's Python can't run the shader scripts"
"$kit/python/bin/python3" -I -c "import sys; sys.path[:0] = sys.argv[1:]; import shader_archives, nso_info" "$kit/gpu" "$kit/switch" ||
    fail "the kit's Python can't load the shader scripts"
# The launcher's identify contract: JSON on standard output, and
# game.conf's IDENTIFY_STANDIN_EXIT (not the game).
set +e
"$kit/qilin" identify standin.bin --json > identify.json 2> identify.log
code=$?
set -e
[ "$code" -eq "$IDENTIFY_STANDIN_EXIT" ] && grep -q '"ok": false' identify.json || { cat identify.json identify.log; fail "qilin identify said $code"; }
echo "qilin and the lifter's Python: ok"

# Nothing newer than the oldest glibc, and only the system's own libraries.
for f in "$top/Play $title" "$kit/qilin" "$scratch/$exe"; do
    # Each tool's own failure stops the test: piped, an unreadable program would pass as needing nothing.
    symbols=$(objdump -T "$f") || fail "objdump can't read $(basename "$f")"
    newest=$(printf '%s\n' "$symbols" | grep -o 'GLIBC_[0-9][0-9.]*' | sed 's/GLIBC_//' | sort -uV | tail -1)
    [ -n "$newest" ] || fail "$(basename "$f") names no glibc version"
    dynamic=$(readelf -d "$f") || fail "readelf can't read $(basename "$f")"
    [ "$(printf '%s\n%s\n' "$newest" "$floor" | sort -V | tail -1)" = "$floor" ] || fail "$(basename "$f") needs glibc $newest (newer than $floor)"
    needed=$(printf '%s\n' "$dynamic" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | tr '\n' ' ')
    for n in $needed; do
        case $n in
        libc.so.*|libm.so.*|libdl.so.*|libpthread.so.*|librt.so.*|ld-linux*.so.*) ;;
        *) fail "$(basename "$f") needs $n from the system" ;;
        esac
    done
    echo "$(basename "$f"): glibc $newest at most; needs $needed"
done
echo "smoke test: passed"
