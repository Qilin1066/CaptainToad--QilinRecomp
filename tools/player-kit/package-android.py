#!/usr/bin/env python3
"""Stage an Android APK that builds the player’s Captain Toad game on-device."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import sys
import tempfile
import zipfile


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from tools.android_ndk import NDK_REVISION, ndk_toolchain


# Each ABI: zig 0.17.1's executable for that CPU's Linux (unmodified), clang's names for it.
# x86_64 is the emulator's: CI's self-test APK, which runs without ARM translation.
ABIS = {
    "arm64-v8a": {"zig": "e7eef14c4b674845fa65bbd6ad0dbf82037f6cb4364db7973ed23579a5fc26c0",
                  "triple": "aarch64-linux-android", "clang_arch": "aarch64"},
    "x86_64": {"zig": "58959f01285c05a74276f09327b551d42ed6006bf325a78dc661a024e314987b",
               "triple": "x86_64-linux-android", "clang_arch": "x86_64"},
}

# What the generated code and the runtime's headers never reach, of the 3,900 headers a build would unpack and read
# through on the phone: libc++ again for C++03, the libraries the game reaches by dlopen or not at all, the other
# processors' folders and intrinsics. DeviceBuild.selfTest compiles with what is left.
SYSTEM_HEADERS = {"c++", "bits", "linux", "asm-generic", "android", "sys", "arpa", "net", "netinet"}
CLANG_HEADERS = {
    "aarch64": r"arm_(neon|vector_types|bf16|fp16|acle|neon_sve_bridge)",
    "x86_64": r".*intrin0?|cpuid|mm_malloc|mm3dnow|cet|vadefs|yvals_core",
}
COMMON_CLANG_HEADERS = r"(__)?(std|float|stddef|stdarg|limits|inttypes|iso646|tgmath|unwind|varargs|builtins|ptrauth).*"


def system_headers(include, triple):
    """The sysroot's headers the phone's compiler gets: (file, path below include)."""
    for path in sorted(include.rglob("*")):
        name = path.relative_to(include)
        if not path.is_file():
            continue
        if len(name.parts) > 1 and name.parts[0] not in SYSTEM_HEADERS | {triple}:
            continue
        if name.parts[0] == "linux" and len(name.parts) > 2 or name.parts[:3] in (("c++", "v1", "__cxx03"), ("c++", "v1", "experimental")):
            continue
        yield path, name.as_posix()


def clang_headers(include, arch):
    """The same of the compiler's own headers."""
    wanted = re.compile(rf"(?:{CLANG_HEADERS[arch]}|{COMMON_CLANG_HEADERS})\.h")
    for path in sorted(include.iterdir()):
        if path.is_file() and wanted.fullmatch(path.name):
            yield path, path.name


# Python's modules the lifter and the shader step have no use for (tools/tests/android_package_test.py runs their imports
# without them), and the libraries only those need.
UNUSED_FOLDERS = {"__pycache__", "ensurepip", "test", "idlelib", "tkinter", "turtledemo", "pydoc_data", "_pyrepl", "unittest",
                  "sqlite3", "curses", "dbm", "wsgiref", "xmlrpc", "venv", "site-packages"}
UNUSED_MODULES = {"_ssl", "_sqlite3", "_zstd", "_lsprof", "_curses", "_curses_panel", "_remote_debugging"}


def python_assets(python):
    def unused(path):
        name = path.name.split(".")[0]
        return path.parent.name == "lib-dynload" and (name in UNUSED_MODULES or name.startswith(("_test", "_xx", "xx", "_ctypes_test")))

    def inaccessible(error):
        raise error

    for folder, dirs, files in os.walk(python, onerror=inaccessible):
        dirs[:] = sorted(name for name in dirs if name not in UNUSED_FOLDERS and not name.startswith("config-"))
        for name in sorted(files):
            file = Path(folder) / name
            if file.is_file() and not unused(file):
                yield file, "python/lib/python3.14/" + file.relative_to(python).as_posix()


def python_runtime_sources(args):
    python = args.python_prefix / "lib/python3.14"
    sources = (python / "encodings/__init__.py", args.capstone_source / "capstone/__init__.py",
               args.lz4_source / "lz4/__init__.py", args.lz4_source / "lz4/block/__init__.py",
               args.source / "recomp/nso.py")
    for source in sources:
        if not source.is_file():
            raise ValueError(f"The device builder needs Python module {source}.")
    return python


def package_device_builder(kit, build, compiler, ndk, args):
    abi = args.abi
    spec = ABIS[abi]
    with compiler.open("rb") as source:
        if hashlib.file_digest(source, "sha256").hexdigest() != spec["zig"]:
            raise ValueError(f"Use the unmodified Zig 0.17.1 Linux executable for {abi}.")
    prebuilt = ndk_toolchain(ndk)
    sysroot = prebuilt / "sysroot"
    clang = prebuilt / "lib/clang/21"
    triple = spec["triple"]
    lib = sysroot / "usr/lib" / triple
    # The compiler's own headers (its intrinsics), from zig's release beside the executable:
    # the NDK's are its clang 21's, and zig's clang 22 doesn't have some builtins they use.
    headers = compiler.parent / "lib/include"
    if not (headers / "arm_neon.h").is_file():
        raise ValueError(f"Zig's lib/include folder is missing beside {compiler}: use its whole release.")
    python = python_runtime_sources(args)
    builder = kit / "device-builder"
    native = builder / "jniLibs" / abi
    native.mkdir(parents=True)
    shutil.copy2(compiler, native / "libqilin_clang.so")
    shutil.copy2(build / "qilin", native / "libqilin_lift.so")
    for name in ("libpython3.14.so", "libcrypto_python.so"):  # (the second for hashlib)
        shutil.copy2(args.python_prefix / "lib" / name, native / name)
    shutil.copy2(args.python_tools / "libqilin_python.so", native / "libqilin_python.so")
    shutil.copy2(args.capstone_library, native / "libcapstone.so")
    # The self-test APK runs no shader translation (DeviceBuild.selfTest): it has none.
    if args.translator:
        shutil.copy2(args.translator, native / "libqilin_shader_xlate.so")
    assets = builder / "assets"
    assets.mkdir()
    shutil.copytree(kit / "LICENSES", assets / "licenses")
    shutil.copy2(kit / "LICENSE.txt", assets / "licenses/Project.txt")
    shutil.copy2(compiler.with_name("LICENSE"), assets / "licenses/Zig.txt")
    shutil.copy2(ndk / "NOTICE.toolchain", assets / "licenses/NDK.txt")
    with zipfile.ZipFile(assets / "device-kit.zip", "w", compression=zipfile.ZIP_DEFLATED) as archive:
        for path in sorted((kit / "include").rglob("*")):
            if path.is_file():
                archive.write(path, "include/" + path.relative_to(kit / "include").as_posix())
        for prefix, found in (("clang/include/", clang_headers(headers, spec["clang_arch"])),
                              ("sysroot/usr/include/", system_headers(sysroot / "usr/include", triple))):
            for path, name in found:
                archive.write(path, prefix + name)
        archive.write(build / "kit/captaintoad/libcaptaintoad_kit.a", "runtime.a")
        for file, member in python_assets(python):
            archive.write(file, member)
        packages = "python/lib/python3.14/site-packages"
        for file in sorted((args.capstone_source / "capstone").glob("*.py")):
            archive.write(file, f"{packages}/capstone/{file.name}")
        for subdir in ("", "block"):
            for file in sorted((args.lz4_source / "lz4" / subdir).glob("*.py")):
                archive.write(file, f"{packages}/lz4/" + (subdir + "/" if subdir else "") + file.name)
        suffix = f".cpython-314-{spec['clang_arch']}-linux-android.so"
        archive.write(args.python_tools / ("_version" + suffix), f"{packages}/lz4/_version" + suffix)
        archive.write(args.python_tools / ("_block" + suffix), f"{packages}/lz4/block/_block" + suffix)
        for file in sorted((args.source / "recomp").glob("*.py")):
            archive.write(file, "lift/recomp/" + file.name)
        archive.write(args.source / "runtime/game/data/v130_dispatched.txt", "lift/v130_dispatched.txt")
        for name in ("build_shader_cache.py", "shader_archives.py"):
            archive.write(args.source / "tools/gpu" / name, "gpu/" + name)
        archive.write(args.source / "tools/switch/nso_info.py", "switch/nso_info.py")
        archive.write(args.source / "tools/staged_output.py", "tools/staged_output.py")
        # The self-test's stand-in for the lifted code (DeviceBuild.selfTest).
        archive.write(args.source / "tools/player-kit/link_check.cpp", "selftest/link_check.cpp")
        archive.write(clang / f"lib/linux/libclang_rt.builtins-{spec['clang_arch']}-android.a", "builtins.a")
        prefix = f"sysroot/usr/lib/{triple}"
        archive.write(clang / f"lib/linux/{spec['clang_arch']}/libunwind.a", f"{prefix}/libunwind.a")
        for name in ("libc++_static.a", "libc++abi.a"):
            archive.write(lib / name, f"{prefix}/{name}")
        for name in ("crtbegin_so.o", "crtend_so.o", "libandroid.so", "liblog.so",
                     "libOpenSLES.so", "libdl.so", "libm.so", "libc.so"):
            archive.write(lib / "33" / name, f"{prefix}/33/{name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--sdl", type=Path, required=True)
    parser.add_argument("--licenses", type=Path, required=True)
    parser.add_argument("--ndk", type=Path, required=True)
    parser.add_argument("--device-zig", type=Path, required=True)
    parser.add_argument("--python-prefix", type=Path, required=True)
    parser.add_argument("--python-tools", type=Path, required=True)
    parser.add_argument("--capstone-library", type=Path, required=True)
    parser.add_argument("--capstone-source", type=Path, required=True)
    parser.add_argument("--lz4-source", type=Path, required=True)
    parser.add_argument("--translator", type=Path, help="the Android shader translator (not in the x86_64 self-test APK)")
    parser.add_argument("--abi", choices=sorted(ABIS), default="arm64-v8a")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    root = ROOT
    args.source = root
    if args.abi == "arm64-v8a" and not args.translator:
        parser.error("the ARM64 APK needs --translator")
    if args.output.exists() or args.output.is_symlink():
        parser.error("choose a new path for the Android project")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output.parent) as temporary:
        kit = Path(temporary) / "project"
        shutil.copytree(root / "tools/player-kit/android", kit)
        shutil.copytree(root / "runtime/include", kit / "include")
        project = args.sdl / "android-project"
        shutil.copytree(project / "app/src/main/java/org", kit / "app/src/main/java/org")
        shutil.copytree(project / "gradle", kit / "gradle")
        (kit / "gradle/wrapper/gradle-wrapper.properties").write_text(
            "distributionBase=GRADLE_USER_HOME\ndistributionPath=wrapper/dists\n"
            "distributionUrl=https\\://services.gradle.org/distributions/gradle-8.12-bin.zip\n"
            "distributionSha256Sum=7a00d51fb93147819aab76024feece20b6b84e420694101f276be952e08bef03\n"
            "zipStoreBase=GRADLE_USER_HOME\nzipStorePath=wrapper/dists\n", encoding="utf-8")
        shutil.copytree(args.licenses, kit / "LICENSES")
        shutil.copy2(root / "LICENSE", kit / "LICENSE.txt")
        package_device_builder(kit, args.build, args.device_zig, args.ndk, args)
        if args.output.exists() or args.output.is_symlink():
            raise ValueError(f"Android project destination appeared during packaging: {args.output}")
        kit.rename(args.output)
    print(args.output)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError) as exc:
        raise SystemExit(f"Android package: {exc}") from None
