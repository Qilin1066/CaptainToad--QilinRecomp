#!/usr/bin/env python3
"""Compile this project's sources for another system, without that system: the errors only, no objects.

    other_system.py ipad|mac|mac-x64|linux|linux-arm|android|msvc [--build build] [--match <part of a path>] [--jobs 2]

A name that only an iPad's or a Mac's build uses is otherwise first compiled on GitHub's Mac, half an hour into a run.
Needs a configured build folder with compile_commands.json (cmake -DCMAKE_EXPORT_COMPILE_COMMANDS=ON, with Ninja or
make) and zig (pip install ziglang), which carries those systems' C and C++ headers; for Android its NDK instead (ANDROID_NDK, or --ndk). Checked are the files that build
folder compiles; for the iPad those that ask for it (QILIN_IOS, TARGET_OS_...) and its own. Apple's frameworks aren't
in zig, so the few files including them are named and left out. msvc: Visual Studio's own compiler in place of the build
folder's, from its command prompt ("x64 Native Tools"), with the warnings CI stops at; what needs GCC or Clang (nx/cpu.h)
is left out, as it is in CMake. Exit code 1: errors or warnings.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
TARGETS = {"ipad": "aarch64-macos.11.0", "mac": "aarch64-macos.11.0", "mac-x64": "x86_64-macos.11.0",
           "linux": "x86_64-linux-gnu.2.35", "linux-arm": "aarch64-linux-gnu.2.35",
           "android": "aarch64-linux-android33"}
IPAD_ONLY = {"host/src/ios.cpp": "host/src/vulkan.cpp", "host/src/moltenvk.cpp": "host/src/vulkan.cpp"}  # its flags: as this one's
ASKS_FOR_IPAD = re.compile(r"\bQILIN_IOS\b|\bTARGET_OS_I|\bSDL_PLATFORM_IOS\b")
GNU_ONLY = re.compile(r"nx[/\\]cpu\.h\(\d+\): error")
FRAMEWORK = re.compile(r"'[A-Z]\w+/\w+\.h' file not found")
# macOS's own headers, told that this is an iPad.
CONDITIONALS = """#pragma once
#pragma GCC system_header
#include_next <TargetConditionals.h>
#undef TARGET_OS_IPHONE
#undef TARGET_OS_IOS
#undef TARGET_OS_OSX
#define TARGET_OS_IPHONE 1
#define TARGET_OS_IOS 1
#define TARGET_OS_OSX 0
"""


def words(entry):
    """A compile command's arguments, as CMake writes them for this system's shell."""
    if "arguments" in entry:
        return entry["arguments"]
    if os.name != "nt":
        return shlex.split(entry["command"])
    quoted = entry["command"].replace('\\"', "\0").replace("\\", "/")
    return [word.replace("\0", '"') for word in shlex.split(quoted)]


def flags(arguments, source):
    """The arguments that say how to read the source: definitions, include folders, language and warnings."""
    kept, rest = [], iter(arguments[1:])
    for word in rest:
        if word in ("-I", "-isystem", "-include", "-D", "-U"):
            kept += [word, next(rest, "")]
        elif word in ("-o", "-MF", "-MT", "-MQ", "-target", "-arch", "-isysroot"):
            next(rest, None)
        elif word.startswith(("-I", "-isystem", "-D", "-U", "-std=", "-W", "-f")) and not word.startswith(("-Wl,", "-Wa,", "-fsanitize", "-fdiagnostics")):
            kept.append(word)
    return [word for word in kept if word != source]


def for_msvc(given):
    """The same arguments as cl reads them; the libraries' headers without warnings."""
    spelt = {"-I": "/I", "-isystem": "/external:I", "-include": "/FI", "-D": "/D", "-U": "/U"}
    kept, rest = [], iter(given)
    for word in rest:
        for ours, theirs in spelt.items():
            if word.startswith(ours) and not (ours == "-I" and word.startswith("-include")):
                kept.append(theirs + (word[len(ours):] or next(rest, "")))
                break
    return ["/nologo", "/Zs", "/std:c++latest", "/EHsc", "/utf-8", "/permissive-", "/Zc:preprocessor", "/Zc:__cplusplus", "/bigobj",
            "/O2", "/MD", "/W4", "/external:W0", "/D_CRT_SECURE_NO_WARNINGS", *kept]


def plan(commands, system, match=""):
    """[(source below the repository, its arguments)], each source once."""
    found = {}
    for entry in commands:
        path = Path(entry["file"])
        path = path if path.is_absolute() else Path(entry["directory"]) / path
        try:
            name = path.resolve().relative_to(ROOT).as_posix()
        except ValueError:
            continue
        if path.suffix == ".cpp" and "_deps/" not in name and not name.endswith("_win.cpp") and path.is_file():
            found.setdefault(name, flags(words(entry), entry["file"]))
    if system == "ipad":
        own = {name: found[like] for name, like in IPAD_ONLY.items() if like in found}
        found = {name: given for name, given in found.items() if ASKS_FOR_IPAD.search((ROOT / name).read_text(encoding="utf-8"))} | own
    return [(name, given) for name, given in sorted(found.items()) if match in name]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("system", choices=[*TARGETS, "msvc"])
    parser.add_argument("--build", type=Path, default=ROOT / "build")
    parser.add_argument("--match", default="")
    parser.add_argument("--ndk", type=Path, default=os.environ.get("ANDROID_NDK"))
    parser.add_argument("--jobs", type=int, default=2)
    args = parser.parse_args()
    try:
        commands = json.loads((args.build / "compile_commands.json").read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        parser.error(f"{error}: configure {args.build} with -DCMAKE_EXPORT_COMPILE_COMMANDS=ON")
    msvc = args.system == "msvc"
    if msvc and not shutil.which("cl"):
        parser.error("cl isn't there: start this from Visual Studio's command prompt (x64 Native Tools)")
    compiler = [] if msvc else [sys.executable, "-m", "ziglang", "c++", "-target", TARGETS[args.system]]
    if args.system == "android":
        clang = next((Path(args.ndk or "") / "toolchains/llvm/prebuilt").glob("*/bin/clang++*"), None) if args.ndk else None
        if not clang:
            parser.error("give the Android NDK: --ndk, or ANDROID_NDK")
        compiler = [str(clang), "--target=" + TARGETS["android"]]
    sources = plan(commands, args.system, args.match)
    if not sources:
        parser.error("no source to check: a check of nothing would always pass")
    with tempfile.TemporaryDirectory() as folder:
        extra = ["-Wno-unused-command-line-argument", "-Wno-unknown-warning-option", "-Wno-nullability-completeness"]
        if "macos" in TARGETS.get(args.system, ""):  # (zig's headers for it lose FLT_MIN to an <math.h> included before <float.h>, and NAN to the other order)
            extra += ["-include", "float.h", "-DNAN=__builtin_nanf(\"\")", "-DINFINITY=__builtin_inff()"]
        if args.system == "ipad":
            (Path(folder) / "TargetConditionals.h").write_text(CONDITIONALS, encoding="utf-8")
            extra += ["-DQILIN_IOS=1", "-DVK_USE_PLATFORM_METAL_EXT=1", "-I", folder]

        if args.system == "android":
            extra.append("-DQILIN_ANDROID=1")

        def check(source):
            name, given = source
            command = ["cl", *for_msvc(given), str(ROOT / name)] if msvc else [
                *compiler, *extra, *given, "-c", str(ROOT / name), "-o", str(Path(folder) / (name.replace("/", "_") + ".o")), "-O0"]
            done = subprocess.run(command, cwd=args.build, capture_output=True, encoding="utf-8", errors="replace")
            return name, done.returncode, done.stdout if msvc else done.stderr

        bad = left_out = 0
        with ThreadPoolExecutor(max(1, args.jobs)) as pool:
            for name, code, said in pool.map(check, sources):
                if code and "darwin" not in said and FRAMEWORK.search(said):
                    left_out += 1
                    print(f"{name}: left out, it needs {FRAMEWORK.search(said)[0].split(chr(39))[1]}")
                elif msvc and code and GNU_ONLY.search(said):
                    left_out += 1
                elif code or "warning:" in said or msvc and ": warning C" in said:
                    bad += 1
                    print(f"{name}:\n{said.strip()[:4000]}")
    print(f"{args.system}: {len(sources) - left_out} sources compiled, {bad} with errors or warnings, {left_out} left out")
    if left_out == len(sources):
        parser.error("every source was left out")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
