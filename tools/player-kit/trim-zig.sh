#!/bin/sh
# trim-zig.sh <the kit's copy of a zig release> <x86_64|aarch64>
# Removes what `zig c++` never reads when it compiles and links for the glibc
# Linux it runs on: the C libraries and headers of other systems and
# processors, musl, the race detector and the fuzzer, and zig's documentation
# (130 of its library folder's 180 MB, 15,000 of 19,500 files).
set -eu
unset CDPATH
[ $# -eq 2 ] || { echo "usage: tools/player-kit/trim-zig.sh <zig folder> <x86_64|aarch64>" >&2; exit 2; }
z=$1
arch=$2
case $arch in
x86_64) family=x86 ;;
aarch64) family=aarch64 ;;
*) echo "trim-zig.sh: no processor $arch" >&2; exit 2 ;;
esac
[ -d "$z/lib/libc/include/generic-glibc" ] || { echo "trim-zig.sh: $z holds no zig release" >&2; exit 1; }
. "$(dirname "$0")/foreign-headers.sh"
rm -rf "$z/doc" "$z/lib/docs" "$z/lib/init" "$z/lib/lldb" "$z/lib/build-web" "$z/lib/libtsan" "$z/lib/fuzzer.zig"
for d in mingw darwin wasi freebsd netbsd openbsd musl; do
    rm -rf "$z/lib/libc/$d"
done
for d in "$z"/lib/libc/include/*; do
    case ${d##*/} in
    any-linux-any | generic-glibc | "$arch"-linux-gnu | "$arch"-linux-any | "$family"-linux-gnu | "$family"-linux-any) ;;
    *) rm -rf "$d" ;;
    esac
done
remove_foreign_headers "$z/lib/include" "$arch"
