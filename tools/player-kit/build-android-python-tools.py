#!/usr/bin/env python3
"""Build the Android CPython launcher and its native lifter dependencies, for ARM64 (phones) or
x86_64 (CI's self-test APK, which the emulator runs natively): --abi."""
import argparse
import hashlib
from pathlib import Path
import subprocess
import tarfile
import urllib.request


# Each ABI: clang's name for its CPU and the CPython release built for it.
ABIS = {
    "arm64-v8a": ("aarch64", "7d4ee7897a964d7045a4f0938d19491583a5e747165d69ad25dfa038189e8ab4"),
    "x86_64": ("x86_64", "01b813a6500a0408a5294883dec293ccd8aff1c8a906e4701aa097176c4b0cd0"),
}

ARCHIVES = {
    "capstone-5.0.7": (
        "https://files.pythonhosted.org/packages/dd/9c/28b11f64e2425774efb21c206a6e952cfce6e3e2ef3e4b63cdae32ccd8a5/capstone-5.0.7.tar.gz",
        "796bdd69b05fa124fc2aa2e74b9a0b3d4c4e7f3e02add5e583cf2f3bca282ede",
    ),
    "lz4-4.4.5": (
        "https://files.pythonhosted.org/packages/57/51/f1b86d93029f418033dddf9b9f79c8d2641e7454080478ee2aab5123173e/lz4-4.4.5.tar.gz",
        "5f0b9e53c1e82e88c10d7c180069363980136b9d7a8306c4dca4f760d60c39f0",
    ),
}


def fetch(output, name, archives):
    url, expected = archives[name]
    archive = output / (name + ".tar.gz")
    if not archive.exists():
        temporary = archive.with_suffix(".part")
        urllib.request.urlretrieve(url, temporary)
        with temporary.open("rb") as source:
            digest = hashlib.file_digest(source, "sha256").hexdigest()
        if digest != expected:
            temporary.unlink()
            raise ValueError(f"Unexpected SHA-256 for {name}")
        temporary.replace(archive)
    with archive.open("rb") as source:
        damaged = hashlib.file_digest(source, "sha256").hexdigest() != expected
    if damaged:  # (a cached archive gone bad: removed, so the next run downloads it again)
        archive.unlink()
        raise ValueError(f"Unexpected SHA-256 for {archive}: removed; run again to download it again")
    destination = output / name if name == "python-android" else output
    destination.mkdir(exist_ok=True)
    with tarfile.open(archive) as source:
        # The package's symlinks are only aliases for build metadata and an
        # unused SQLite versioned name. The actual Python libraries are files.
        source.extractall(destination, members=(entry for entry in source if not entry.issym()), filter="data")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ndk", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--cmake", default="cmake")
    parser.add_argument("--ninja", default="ninja")
    parser.add_argument("--abi", choices=sorted(ABIS), default="arm64-v8a")
    args = parser.parse_args()
    arch, python_sha256 = ABIS[args.abi]
    archives = dict(ARCHIVES, **{"python-android": (
        f"https://www.python.org/ftp/python/3.14.11/python-3.14.11-{arch}-linux-android.tar.gz", python_sha256)})
    ndk, output = args.ndk.resolve(), args.output.resolve()
    if "Pkg.Revision = 29.0.14206865" not in (ndk / "source.properties").read_text():
        parser.error("use Android NDK r29.0.14206865")
    output.mkdir(parents=True, exist_ok=True)
    for name in archives:
        fetch(output, name, archives)

    prebuilt, = (ndk / "toolchains/llvm/prebuilt").iterdir()
    clang = prebuilt / "bin" / ("clang.exe" if prebuilt.name.startswith("windows") else "clang")
    python = output / "python-android/prefix"
    staging = output / "python-tools"
    staging.mkdir(exist_ok=True)
    compiler = [str(clang), f"--target={arch}-linux-android33", "-O2",
                "-I" + str(python / "include/python3.14")]
    linker = ["-L" + str(python / "lib"), "-l:libpython3.14.so",
              "-Wl,--no-undefined,-z,max-page-size=16384"]
    main_source = Path(__file__).with_name("android") / "python_main.c"
    subprocess.run(compiler + ["-Wall", "-Wextra", "-Werror", str(main_source)] +
                   linker + ["-Wl,-rpath,$ORIGIN", "-o", str(staging / "libqilin_python.so")], check=True)

    capstone = output / "capstone-native"
    subprocess.run([args.cmake, "-S", str(output / "capstone-5.0.7/src"), "-B", str(capstone),
                    "-G", "Ninja", f"-DCMAKE_MAKE_PROGRAM={args.ninja}",
                    f"-DCMAKE_TOOLCHAIN_FILE={ndk / 'build/cmake/android.toolchain.cmake'}",
                    "-DCMAKE_BUILD_TYPE=Release", f"-DANDROID_ABI={args.abi}", "-DANDROID_PLATFORM=android-33",
                    "-DBUILD_SHARED_LIBS=ON", "-DCAPSTONE_ARCHITECTURE_DEFAULT=OFF", "-DCAPSTONE_ARM64_SUPPORT=ON",
                    "-DCAPSTONE_BUILD_TESTS=OFF", "-DCAPSTONE_BUILD_CSTOOL=OFF"], check=True)
    subprocess.run([args.cmake, "--build", str(capstone), "--target", "capstone_shared", "--parallel"], check=True)

    lz4 = output / "lz4-4.4.5"
    for module, sources in (
        ("_block", ("lz4/block/_block.c", "lz4libs/lz4.c", "lz4libs/lz4hc.c")),
        ("_version", ("lz4/_version.c", "lz4libs/lz4.c")),
    ):
        extension = staging / (module + f".cpython-314-{arch}-linux-android.so")
        subprocess.run(compiler + ["-shared", "-fPIC", "-I" + str(lz4 / "lz4libs")] +
                       [str(lz4 / source) for source in sources] + linker + ["-o", str(extension)], check=True)
    print(output)


if __name__ == "__main__":
    main()
