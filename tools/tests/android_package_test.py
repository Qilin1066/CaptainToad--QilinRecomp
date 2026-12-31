#!/usr/bin/env python3
"""Check the Android packager's input selection without an SDK, compiler or APK."""

import hashlib
from io import BytesIO
from importlib.util import module_from_spec, spec_from_file_location
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]


def load_player_kit_script(name):
    path = Path(__file__).resolve().parents[1] / "player-kit" / (name + ".py")
    spec = spec_from_file_location(name.replace("-", "_"), path)
    module = module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


package = load_player_kit_script("package-android")
build_python = load_player_kit_script("build-android-python-tools")
publish = load_player_kit_script("publish-android-apks")
libraries = load_player_kit_script("check-android-libs")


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

    def test_download_asks_again(self):
        def answers(*said):
            return patch.object(build_python.urllib.request, "urlopen", side_effect=said)

        cut = BytesIO(b"half")
        cut.headers = {"Content-Length": "8"}
        gone = build_python.urllib.error.HTTPError("u", 404, "Not Found", {}, None)
        out = BytesIO()
        with patch.object(build_python.time, "sleep"), patch.object(build_python.sys, "stderr"):
            with answers(build_python.urllib.error.URLError("no route"), TimeoutError(), cut, BytesIO(b"the file")) as asked:
                build_python.download("u", out)
            self.assertEqual((out.getvalue(), asked.call_count), (b"the file", 4))
            with answers(gone, BytesIO(b"never asked for")) as asked, self.assertRaisesRegex(ValueError, "can't download u: .*404"):
                build_python.download("u", out)
            self.assertEqual(asked.call_count, 1)

    def test_library_check_finds_what_android_refuses(self):
        good = """  Type:                              DYN (Shared object file)
  Machine:                           AArch64
  LOAD           0x000000 0x0000 0x0000 0x100 0x100 R E 0x4000
  LOAD           0x004000 0x4000 0x4000 0x100 0x100 RW  0x4000
 0x0000000000000001 (NEEDED)             Shared library: [libc.so]
     1: 0000000000000000     0 FUNC    GLOBAL DEFAULT   UND malloc
     2: 0000000000001000    16 FUNC    GLOBAL DEFAULT    12 SDL_main
     3: 0000000000002000    16 FUNC    GLOBAL DEFAULT    12 JNI_OnLoad
     4: 0000000000003000    16 FUNC    GLOBAL DEFAULT    12 Java_io_github_qilin1066_captaintoad_GameActivity_nativeSurface
"""
        self.assertEqual(libraries.problems(good, "AArch64"), [])
        for old, new, problem in (
                ("DYN (Shared object file)", "EXEC (Executable file)", "not a shared library"),
                ("RW  0x4000", "RW  0x1000", "not laid out for 16 KB pages"),
                ("[libc.so]", "[libc++_shared.so]", "needs libc++_shared.so, which the app doesn't have"),
                ("    12 SDL_main", "   UND SDL_main", "has no SDL_main"),
                ("nativeSurface", "nativeOther", "has no Java_io_github_qilin1066_captaintoad_GameActivity_nativeSurface"),
                (" 0x0000000000000001 (NEEDED)", " 0x16 (TEXTREL) 0x0\n 0x1 (NEEDED)", "its code would have to be changed as it loads, which Android refuses")):
            self.assertIn(old, good)
            self.assertEqual(libraries.problems(good.replace(old, new), "AArch64"), [problem])
        self.assertEqual(libraries.problems(good, "Advanced Micro Devices X86-64"), ["not for Advanced Micro Devices X86-64"])
        self.assertIn("not laid out for 16 KB pages", libraries.problems("", "AArch64"))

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
                         "site-packages/capstone/__init__.py", "test/fixture.py", "config-3.14-x/Makefile",
                         "lib-dynload/_testcapi.cpython-314.so", "lib-dynload/_ssl.cpython-314.so", "lib-dynload/math.cpython-314.so"):
                file = root / name
                file.parent.mkdir(parents=True, exist_ok=True)
                file.touch()
            self.assertEqual([member for _, member in package.python_assets(root)], [
                "python/lib/python3.14/z.py",
                "python/lib/python3.14/encodings/utf_8.py",
                "python/lib/python3.14/lib-dynload/math.cpython-314.so",
            ])
            with self.assertRaises(FileNotFoundError):
                list(package.python_assets(root / "missing"))

    def test_the_phone_scripts_import_without_what_is_left_out(self):
        # (None in sys.modules: importing it fails, as where it isn't there. unittest itself is this test's.)
        left_out = sorted((package.UNUSED_FOLDERS | package.UNUSED_MODULES) - {"__pycache__", "site-packages"})
        program = f"""
import importlib.util, runpy, sys
for name in {left_out!r}: sys.modules[name] = None
class Outside:  # capstone and lz4 come with the app, whatever this computer has
    def find_spec(self, name, path=None, target=None):
        if name.split(".")[0] in ("capstone", "lz4"): return importlib.util.spec_from_loader(name, self)
    def create_module(self, spec): return None
    def exec_module(self, module): module.__path__, module.__getattr__ = [], lambda name: type(name, (), {{}})
sys.meta_path.insert(0, Outside())
root = {str(ROOT)!r}
sys.path[:0] = [root, root + "/tools/gpu"]
import recomp.files
for script in ("build_shader_cache", "shader_archives"): runpy.run_path(root + "/tools/gpu/" + script + ".py")
"""
        done = subprocess.run([sys.executable, "-c", program], capture_output=True, text=True)
        self.assertEqual(done.returncode, 0, done.stderr)

    def test_headers_for_one_processor(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name in ("stdio.h", "linux/types.h", "linux/netfilter/x_tables.h", "c++/v1/vector", "c++/v1/__cxx03/vector",
                         "c++/v1/__vector/vector.h", "vulkan/vulkan.h", "aarch64-linux-android/asm/unistd.h", "i686-linux-android/asm/unistd.h"):
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).touch()
            self.assertEqual({name for _, name in package.system_headers(root, "aarch64-linux-android")},
                             {"stdio.h", "linux/types.h", "c++/v1/vector", "c++/v1/__vector/vector.h", "aarch64-linux-android/asm/unistd.h"})
            clang = root / "clang"
            clang.mkdir()
            for name in ("arm_neon.h", "arm_sve.h", "arm_vector_types.h", "emmintrin.h", "altivec.h", "__stddef_size_t.h", "stdatomic.h", "float.h"):
                (clang / name).touch()
            common = {"__stddef_size_t.h", "stdatomic.h", "float.h"}
            self.assertEqual({name for _, name in package.clang_headers(clang, "aarch64")}, common | {"arm_neon.h", "arm_vector_types.h"})
            self.assertEqual({name for _, name in package.clang_headers(clang, "x86_64")}, common | {"emmintrin.h"})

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
