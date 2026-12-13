#!/usr/bin/env python3
"""Stage an Android APK that builds the player’s Captain Toad game on-device."""
import argparse
import hashlib
from pathlib import Path
import shutil
import tempfile
import zipfile


ZIG_ARM64_SHA256 = "e7eef14c4b674845fa65bbd6ad0dbf82037f6cb4364db7973ed23579a5fc26c0"


def package_device_builder(kit, build, compiler, ndk, args):
    with compiler.open("rb") as source:
        if hashlib.file_digest(source, "sha256").hexdigest() != ZIG_ARM64_SHA256:
            raise ValueError("Use the unmodified Zig 0.17.1 Linux AArch64 executable.")
    if "Pkg.Revision = 29.0.14206865" not in (ndk / "source.properties").read_text():
        raise ValueError("The device builder requires the Android NDK r29 used for the game runtime.")
    prebuilt, = (ndk / "toolchains/llvm/prebuilt").iterdir()
    sysroot = prebuilt / "sysroot"
    clang = prebuilt / "lib/clang/21"
    triple = "aarch64-linux-android"
    lib = sysroot / "usr/lib" / triple
    builder = kit / "device-builder"
    native = builder / "jniLibs/arm64-v8a"
    native.mkdir(parents=True)
    shutil.copy2(compiler, native / "libqilin_clang.so")
    shutil.copy2(build / "qilin", native / "libqilin_lift.so")
    for name in ("libpython3.14.so", "libssl_python.so", "libcrypto_python.so", "libsqlite3_python.so"):
        shutil.copy2(args.python_prefix / "lib" / name, native / name)
    shutil.copy2(args.python_prefix / "lib/libcrypto.so", native / "libcrypto.so")
    shutil.copy2(args.python_prefix / "lib/libssl.so", native / "libssl.so")
    shutil.copy2(args.python_tools / "libqilin_python.so", native / "libqilin_python.so")
    shutil.copy2(args.capstone_library, native / "libcapstone.so")
    shutil.copy2(args.translator, native / "libqilin_shader_xlate.so")
    assets = builder / "assets"
    assets.mkdir()
    shutil.copytree(kit / "LICENSES", assets / "licenses")
    shutil.copy2(kit / "LICENSE.txt", assets / "licenses/Project.txt")
    shutil.copy2(compiler.with_name("LICENSE"), assets / "licenses/Zig.txt")
    shutil.copy2(ndk / "NOTICE.toolchain", assets / "licenses/NDK.txt")
    with zipfile.ZipFile(assets / "device-kit.zip", "w", compression=zipfile.ZIP_DEFLATED) as archive:
        for source, prefix in ((kit / "include", "include"),
                               (clang / "include", "clang/include"),
                               (sysroot / "usr/include", "sysroot/usr/include")):
            for path in sorted(source.rglob("*")):
                if path.is_file():
                    archive.write(path, prefix + "/" + path.relative_to(source).as_posix())
        archive.write(build / "kit/captaintoad/libcaptaintoad_kit.a", "runtime.a")
        python = args.python_prefix / "lib/python3.14"
        for file in sorted(python.rglob("*")):
            rel = file.relative_to(python)
            if file.is_file() and not {"__pycache__", "ensurepip", "test", "idlelib", "tkinter"}.intersection(rel.parts):
                archive.write(file, "python/lib/python3.14/" + rel.as_posix())
        packages = "python/lib/python3.14/site-packages"
        for file in sorted((args.capstone_source / "capstone").glob("*.py")):
            archive.write(file, f"{packages}/capstone/{file.name}")
        for subdir in ("", "block"):
            for file in sorted((args.lz4_source / "lz4" / subdir).glob("*.py")):
                archive.write(file, f"{packages}/lz4/" + (subdir + "/" if subdir else "") + file.name)
        abi = ".cpython-314-aarch64-linux-android.so"
        archive.write(args.python_tools / ("_version" + abi), f"{packages}/lz4/_version" + abi)
        archive.write(args.python_tools / ("_block" + abi), f"{packages}/lz4/block/_block" + abi)
        for file in sorted((args.source / "recomp").glob("*.py")):
            archive.write(file, "lift/recomp/" + file.name)
        archive.write(args.source / "runtime/game/data/v130_dispatched.txt", "lift/v130_dispatched.txt")
        for name in ("build_shader_cache.py", "shader_archives.py"):
            archive.write(args.source / "tools/gpu" / name, "gpu/" + name)
        archive.write(args.source / "tools/switch/nso_info.py", "switch/nso_info.py")
        archive.write(clang / "lib/linux/libclang_rt.builtins-aarch64-android.a", "builtins.a")
        prefix = f"sysroot/usr/lib/{triple}"
        archive.write(clang / "lib/linux/aarch64/libunwind.a", f"{prefix}/libunwind.a")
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
    parser.add_argument("--translator", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    args.source = root
    if args.output.exists():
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
        kit.rename(args.output)
    print(args.output)


if __name__ == "__main__":
    main()
