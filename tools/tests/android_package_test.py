#!/usr/bin/env python3
"""Check the Android packager's input selection without an SDK, compiler or APK."""

import hashlib
from io import BytesIO
from importlib.util import module_from_spec, spec_from_file_location
import subprocess
import tarfile
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

def load_player_kit_script(name):
    path = Path(__file__).resolve().parents[1] / "player-kit" / (name + ".py")
    spec = spec_from_file_location(name.replace("-", "_"), path)
    module = module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


package = load_player_kit_script("package-android")
build_python = load_player_kit_script("build-android-python-tools")
publish = load_player_kit_script("publish-android-apks")


class AndroidPackageTest(unittest.TestCase):
    def test_ndk_revision_and_toolchain(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            properties = root / "source.properties"
            properties.write_text(f"Pkg.Revision = {package.NDK_REVISION}\n", encoding="utf-8-sig")
            prebuilt = root / "toolchains/llvm/prebuilt"
            toolchain = prebuilt / "windows-x86_64"
            (toolchain / "sysroot/usr/include").mkdir(parents=True)
            (toolchain / "lib/clang/21").mkdir(parents=True)
            (prebuilt / "README").write_text("not a toolchain", encoding="utf-8")
            self.assertEqual(package.ndk_toolchain(root), toolchain.resolve())
            properties.write_text(f"# Pkg.Revision = {package.NDK_REVISION}\nPkg.Revision = 29.0.0\n", encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "requires Android NDK r29"):
                package.ndk_toolchain(root)
            properties.write_text(f"Pkg.Revision = {package.NDK_REVISION}\n", encoding="utf-8")
            (toolchain / "lib/clang/21").rmdir()
            with self.assertRaisesRegex(ValueError, "found 0"):
                package.ndk_toolchain(root)

    def test_corrupt_cached_download_is_repaired(self):
        archive = BytesIO()
        with tarfile.open(fileobj=archive, mode="w:gz") as bundle:
            member = tarfile.TarInfo("prefix/runtime.txt")
            content = b"sample runtime"
            member.size = len(content)
            bundle.addfile(member, BytesIO(content))
        encoded = archive.getvalue()
        url = "https://example.invalid/test.tar.gz"
        archives = {"python-android": (url, hashlib.sha256(encoded).hexdigest())}
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            cached = root / "python-android.tar.gz"
            cached.write_bytes(b"interrupted download")
            with patch.object(build_python.urllib.request, "urlopen", return_value=BytesIO(b"bad response")):
                with self.assertRaisesRegex(ValueError, "Unexpected SHA-256"):
                    build_python.fetch(root, "python-android", archives)
            self.assertEqual(cached.read_bytes(), b"interrupted download")
            self.assertEqual(list(root.iterdir()), [cached])

            with patch.object(build_python.urllib.request, "urlopen", return_value=BytesIO(encoded)) as download:
                build_python.fetch(root, "python-android", archives)
                build_python.fetch(root, "python-android", archives)
                download.assert_called_once_with(url, timeout=60)
            self.assertEqual(cached.read_bytes(), encoded)
            self.assertEqual((root / "python-android/prefix/runtime.txt").read_bytes(), content)

    def test_compiler_failure_preserves_native_tools(self):
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp).resolve()
            old_tools = output / "python-tools"
            old_tools.mkdir()
            launcher = old_tools / "libqilin_python.so"
            launcher.write_bytes(b"previous launcher")
            old_native = output / "capstone-native"
            old_native.mkdir(exist_ok=True)
            capstone = old_native / "libcapstone.so"
            capstone.write_bytes(b"previous capstone")
            args = SimpleNamespace(abi="arm64-v8a", ninja="ninja", cmake="cmake")

            def build(command, check):
                if command[0] == "cmake":
                    if command[1] == "--build":
                        native = Path(command[2])
                        native.mkdir(exist_ok=True)
                        (native / "libcapstone.so").write_bytes(b"updated capstone")
                else:
                    Path(command[-1]).write_bytes(b"updated Python tool")

            def fail_on_extension(command, check):
                if Path(command[-1]).name.startswith("_version."):
                    raise subprocess.CalledProcessError(1, command)
                build(command, check)

            failed = output / ".failed-build"
            failed.mkdir()
            with patch.object(build_python.subprocess, "run", side_effect=fail_on_extension):
                with self.assertRaises(subprocess.CalledProcessError):
                    build_python.compile_tools(args, output, failed, output, "clang", "aarch64")
            self.assertEqual(launcher.read_bytes(), b"previous launcher")
            self.assertEqual(capstone.read_bytes(), b"previous capstone")

            successful = output / ".successful-build"
            successful.mkdir()
            with patch.object(build_python.subprocess, "run", side_effect=build):
                build_python.compile_tools(args, output, successful, output, "clang", "aarch64")
            self.assertEqual(launcher.read_bytes(), b"updated Python tool")
            self.assertEqual(capstone.read_bytes(), b"updated capstone")
            self.assertEqual(len(list(old_tools.glob("*.so"))), 3)

    def test_apk_pair_restores_prior_release_on_rename_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp).resolve()
            release = output / "generated-release.apk"
            selftest = output / "generated-selftest.apk"
            release.write_bytes(b"release build")
            selftest.write_bytes(b"self-test build")
            prefix = "fixture-1.2.3"
            previous_release = output / (prefix + "-android.apk")
            previous_selftest = output / (prefix + "-android-selftest.apk")
            previous_release.write_bytes(b"previous release")
            previous_selftest.write_bytes(b"previous self-test")
            replace = Path.replace

            def fail_second(source, target):
                if source.parent.name.startswith(".android-apks-") and target == previous_selftest:
                    raise PermissionError("second APK is in use")
                return replace(source, target)

            with patch.object(Path, "replace", fail_second):
                with self.assertRaisesRegex(PermissionError, "second APK is in use"):
                    publish.publish_apks(output, prefix, release, selftest)
            self.assertEqual(previous_release.read_bytes(), b"previous release")
            self.assertEqual(previous_selftest.read_bytes(), b"previous self-test")

            self.assertEqual(publish.publish_apks(output, prefix, release, selftest),
                             [previous_release, previous_selftest])
            self.assertEqual(previous_release.read_bytes(), release.read_bytes())
            self.assertEqual(previous_selftest.read_bytes(), selftest.read_bytes())

    def test_python_assets_use_only_the_runtime_library(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name in ("z.py", "encodings/utf_8.py", "encodings/__pycache__/utf_8.pyc",
                         "site-packages/capstone/__init__.py", "test/fixture.py"):
                file = root / name
                file.parent.mkdir(parents=True, exist_ok=True)
                file.touch()
            self.assertEqual([member for _, member in package.python_assets(root)], [
                "python/lib/python3.14/z.py",
                "python/lib/python3.14/encodings/utf_8.py",
            ])
            with self.assertRaises(FileNotFoundError):
                list(package.python_assets(root / "missing"))

    def test_python_modules_are_needed_before_staging(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            args = SimpleNamespace(python_prefix=root / "python", capstone_source=root / "capstone-src",
                                   lz4_source=root / "lz4-src", source=root / "source")
            for path in ("python/lib/python3.14/encodings/__init__.py", "capstone-src/capstone/__init__.py",
                         "lz4-src/lz4/__init__.py", "source/recomp/nso.py"):
                file = root / path
                file.parent.mkdir(parents=True)
                file.touch()
            with self.assertRaisesRegex(ValueError, "block"):
                package.python_runtime_sources(args)
            block = root / "lz4-src/lz4/block/__init__.py"
            block.parent.mkdir()
            block.touch()
            self.assertEqual(package.python_runtime_sources(args), root / "python/lib/python3.14")


if __name__ == "__main__":
    unittest.main()
