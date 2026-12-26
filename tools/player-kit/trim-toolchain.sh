#!/bin/sh
# trim-toolchain.sh <llvm-mingw for Windows, unpacked> <destination>
# Copies what compiling and linking x86_64 Windows programs needs from an
# llvm-mingw release (about 700 MB) to <destination> (about 210 MB): the
# clang driver and its libraries, lld, the C/C++ headers, the x86_64 runtime
# libraries, and the licences. Other targets, debuggers, tools and docs stay out.
set -eu
src=$1
dst=$2
mkdir -p "$dst/bin" "$dst/lib" "$dst/licenses"
for f in clang.exe clang++.exe x86_64-w64-mingw32-clang.exe x86_64-w64-mingw32-clang++.exe ld.lld.exe \
         libLLVM-*.dll libclang-cpp.dll libc++.dll libunwind.dll; do
    cp -p "$src"/bin/$f "$dst/bin/"
done
cp -p "$src"/bin/clang-[0-9]*.exe "$dst/bin/"
cp -p "$src"/bin/mingw32-common.cfg "$src"/bin/x86_64-*.cfg "$dst/bin/"   # the driver's defaults: libc++, compiler-rt, lld
cp -rp "$src/include" "$dst/"
. "$(dirname "$0")/foreign-headers.sh"
rm -rf "$dst/include/c++/v1/__cxx03"   # libc++ a second time, for -std=c++03 alone
find "$dst/include" -name '*.idl' -delete      # interface sources: headers made from them are kept
mkdir -p "$dst/x86_64-w64-mingw32"
cp -rp "$src/x86_64-w64-mingw32/lib" "$dst/x86_64-w64-mingw32/"
# Of Windows' own headers and import libraries (150 of the 290 MB), those of whole subsystems a game's code never
# names: WinRT, the web and XML engines, speech, Direct3D and its kin, drivers; and the libraries of the Visual C++
# runtimes before Windows' own (the game links the universal one) and of Windows' server and phone editions.
(cd "$dst/include" && rm -rf ddk gdiplus GL KHR wrl mach-o &&
    rm -f windows.*.h mshtml*.h msxml[2-9]*.h sapi*.h d3d*.h d2d*.h dwrite*.h dcomp*.h dxva*.h uiautomation*.h strmif*.h tuner.h \
          xpsobjectmodel*.h tapi3*.h iads.h wmsdkidl.h mf*.h wincodec*.h spatialaudio*.h audioclient*.h evr*.h)
(cd "$dst/x86_64-w64-mingw32/lib" &&
    rm -f libonecore*.a libwindowscoreheadless*.a libnanosrv.a libmincore*.a libwindowsapp*.a libwsmsvc.a libmsvcp60.a \
          libmsvcr[0-9]*.a libvcruntime[0-9]*d.a libmfc*.a libd3d*.a libd2d*.a libxapofx*.a libxaudio*.a)
# The driver's resource folder, lib/clang/<version>: a release may hold more
# than one (`ls` would give them all, one path), so the newest that has the
# x86_64 Windows builtins, compared number by number (20 above 9).
newer() {  # is dotted version $1 above $2?
    a=$1 b=$2
    while [ -n "$a$b" ]; do
        x=${a%%.*} y=${b%%.*}
        [ "${x:-0}" -gt "${y:-0}" ] && return 0
        [ "${x:-0}" -lt "${y:-0}" ] && return 1
        case $a in *.*) a=${a#*.} ;; *) a= ;; esac
        case $b in *.*) b=${b#*.} ;; *) b= ;; esac
    done
    return 1
}
version=
for dir in "$src"/lib/clang/*; do
    name=${dir##*/}
    case $name in ''|*[!0-9.]*|.*|*.|*..*) continue ;; esac
    [ -f "$dir/lib/windows/libclang_rt.builtins-x86_64.a" ] || continue
    if [ -z "$version" ] || newer "$name" "$version"; then version=$name; fi
done
if [ -z "$version" ]; then
    echo "trim-toolchain.sh: no $src/lib/clang/<version> with lib/windows/libclang_rt.builtins-x86_64.a" >&2
    exit 1
fi
mkdir -p "$dst/lib/clang/$version/lib/windows"
cp -rp "$src/lib/clang/$version/include" "$dst/lib/clang/$version/"
remove_foreign_headers "$dst/lib/clang/$version/include" x86_64
cp -p "$src/lib/clang/$version/lib/windows/libclang_rt.builtins-x86_64.a" "$dst/lib/clang/$version/lib/windows/"
cp -p "$src/LICENSE.TXT" "$dst/licenses/LLVM-LICENSE.TXT"
cp -p "$src"/x86_64-w64-mingw32/share/mingw32/COPYING* "$dst/licenses/"
