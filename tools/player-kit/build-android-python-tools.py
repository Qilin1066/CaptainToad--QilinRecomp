#!/usr/bin/env python3
"""Build the Android CPython launcher and its native lifter dependencies, for ARM64 (phones) or
x86_64 (CI's self-test APK, which the emulator runs natively): --abi."""
import argparse
import hashlib
import http.client
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.error
import urllib.request

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from tools.android_ndk import ndk_toolchain
from tools.staged_output import RollbackFailure, lock_output, output_stage, publish_staged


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


def download(url, out, attempts=4, wait=10):
    """The file at `url` into the open file `out`. A server or line that is down for a moment is asked again: the
    build around this has taken half an hour by then. (A file that isn't there is said at once.)"""
    for attempt in range(1, attempts + 1):
        out.seek(0)
        out.truncate()
        try:
            with urllib.request.urlopen(url, timeout=60) as downloaded:
                shutil.copyfileobj(downloaded, out)
                expected = getattr(downloaded, "headers", {}).get("Content-Length")
            if expected is not None and out.tell() != int(expected):
                raise OSError(f"only {out.tell()} of {expected} bytes came")
            return
        except (OSError, http.client.HTTPException) as error:
            lasting = isinstance(error, urllib.error.HTTPError) and error.code < 500 and error.code not in (408, 429)
            if lasting or attempt == attempts:
                raise ValueError(f"can't download {url}: {error}") from error
            print(f"{url}: {error}; attempt {attempt} of {attempts}, trying again", file=sys.stderr)
            time.sleep(wait * attempt)


def fetch(output, name, archives):
    url, expected = archives[name]
    archive = output / (name + ".tar.gz")

    def matches(path):
        if not path.is_file() or path.is_symlink():
            return False
        with path.open("rb") as source:
            return hashlib.file_digest(source, "sha256").hexdigest() == expected

    if not matches(archive):
        if archive.exists() and not archive.is_file():
            raise ValueError(f"Archive destination must be a file: {archive}")
        temporary = None
        try:
            with tempfile.NamedTemporaryFile(dir=output, prefix=f".{name}-", suffix=".part", delete=False) as out:
                temporary = Path(out.name)
                download(url, out)
            if not matches(temporary):
                raise ValueError(f"Unexpected SHA-256 for {name}")
            temporary.replace(archive)
        finally:
            if temporary is not None:
                temporary.unlink(missing_ok=True)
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
    try:
        prebuilt = ndk_toolchain(ndk)
        clang = prebuilt / "bin" / ("clang.exe" if prebuilt.name.startswith("windows") else "clang")
        if not clang.is_file():
            raise ValueError(f"Missing Android compiler: {clang}")
        if not (ndk / "build/cmake/android.toolchain.cmake").is_file():
            raise ValueError(f"Missing Android CMake toolchain file in {ndk}")
        output.mkdir(parents=True, exist_ok=True)
        with lock_output(output, ".android-python-build.lock"):
            for name in archives:
                fetch(output, name, archives)
            with output_stage(output, ".python-tools-") as stage:
                compile_tools(args, output, stage, ndk, clang, arch)
    except (OSError, ValueError, tarfile.TarError, RollbackFailure, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")
    print(output)


def compile_tools(args, output, stage, ndk, clang, arch):
    python = output / "python-android/prefix"
    staging = stage / "python-tools"
    staging.mkdir(exist_ok=True)
    compiler = [str(clang), f"--target={arch}-linux-android33", "-O2",
                "-I" + str(python / "include/python3.14")]
    linker = ["-L" + str(python / "lib"), "-l:libpython3.14.so",
              "-Wl,--no-undefined,-z,max-page-size=16384"]
    main_source = Path(__file__).with_name("android") / "python_main.c"
    subprocess.run(compiler + ["-Wall", "-Wextra", "-Werror", str(main_source)] +
                   linker + ["-Wl,-rpath,$ORIGIN", "-o", str(staging / "libqilin_python.so")], check=True)

    capstone = output / f".capstone-build-{args.abi}"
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
    library = capstone / "libcapstone.so"
    if not library.is_file() or not library.stat().st_size:
        raise ValueError(f"Missing Capstone output: {library}")
    native = stage / "capstone-native"
    native.mkdir()
    shutil.copy2(library, native)
    for name in ("libqilin_python.so", f"_block.cpython-314-{arch}-linux-android.so",
                 f"_version.cpython-314-{arch}-linux-android.so"):
        target = staging / name
        if not target.is_file() or not target.stat().st_size:
            raise ValueError(f"Missing compiled Android Python tool: {target}")
    publish_staged(output, stage, {staging.name: staging, native.name: native})


if __name__ == "__main__":
    main()
