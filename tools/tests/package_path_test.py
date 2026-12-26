#!/usr/bin/env python3
"""Check the player-kit scripts' path validation without starting a build."""

import io
import os
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest.mock import patch

from shell_syntax_test import find_shell, shell_env

KIT = Path(__file__).resolve().parents[1] / "player-kit"
ENV = shell_env()
SHELL = find_shell("sh", ENV) or find_shell("bash", ENV)
if SHELL and os.name == "nt":
    # A shell started directly from PowerShell does not inherit Git Bash's usual POSIX utility path.
    for parent in Path(SHELL).resolve().parents[:4]:
        tool_dir = parent / "usr" / "bin"
        if (tool_dir / "dirname.exe").is_file():
            ENV["PATH"] = str(tool_dir) + os.pathsep + ENV.get("PATH", "")
            break


def run(args, cwd):
    return subprocess.run([SHELL, *args], cwd=cwd, env=ENV, encoding="utf-8", errors="replace",
                          capture_output=True, timeout=180)


class PackagePathTest(unittest.TestCase):
    def test_shader_kit_imports_its_own_helper_under_isolated_python(self):
        if not SHELL:
            self.skipTest("no POSIX shell")
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / "published" / "win-x64"
            licences = source / "LICENSES"
            licences.mkdir(parents=True)
            (source / "shader_xlate.exe").write_bytes(b"fixture")
            for name in ("Ryubing-LICENSE.txt", "dotnet-runtime-LICENSE.txt", "dotnet-runtime-THIRD-PARTY-NOTICES.txt"):
                (licences / name).write_text("fixture license\n", encoding="utf-8")
            built = run([(KIT / "kit-shaders.sh").as_posix(), "published", "kit", "build", "win-x64"], root)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            script = root / "kit" / "gpu" / "build_shader_cache.py"
            isolated = subprocess.run([sys.executable, "-I", "-B", str(script), "--help"], cwd=root, capture_output=True, text=True)
            self.assertEqual(isolated.returncode, 0, isolated.stdout + isolated.stderr)
            self.assertIn("--translator", isolated.stdout)
            (root / "romfs" / "ShaderData").mkdir(parents=True)
            planned = subprocess.run([sys.executable, "-I", "-B", str(script), "--romfs", "romfs", "--work", "plan",
                                      "--translator", "kit/bin/shader_xlate.exe", "--plan", "--json"],
                                     cwd=root, capture_output=True, text=True)
            self.assertEqual(planned.returncode, 0, planned.stdout + planned.stderr)
            self.assertIn('"up_to_date": false', planned.stdout)
            self.assertFalse((root / "plan").exists())
            self.assertFalse(list((root / "kit").rglob("__pycache__")))

    def test_existing_parent_and_spaces(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "-package folder").mkdir()
            result = run(["-c", '. "$1"; package_path "$2"', "check", (KIT / "package-path.sh").as_posix(),
                          "-package folder/archive.zip"], root)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertTrue(result.stdout.strip().endswith("/-package folder/archive.zip"))

    def test_release_scripts_reject_missing_parent_before_build(self):
        with tempfile.TemporaryDirectory() as tmp:
            commands = {
                "package.sh": ["captaintoad", "0.0", "missing/game.zip"],
                "package-linux.sh": ["captaintoad", "0.0", "missing/game.tar.gz"],
                "package-macos.sh": ["captaintoad", "0.0", "missing/game.dmg"],
                "check-windows.sh": ["captaintoad", "missing/game.zip", "0.0"],
                "smoke-linux.sh": ["missing/game.tar.gz"],
                "check-macos.sh": ["captaintoad", "missing/game.dmg"],
                "check-ios-kit.sh": ["captaintoad", "missing/kit"],
            }
            for script, args in commands.items():
                with self.subTest(script=script):
                    result = run([(KIT / script).as_posix(), *args], tmp)
                    self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                    self.assertIn("Cannot open the parent folder", result.stderr)
            self.assertEqual(list(Path(tmp).iterdir()), [])

    def test_template_and_configured_dependency_paths(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            fragment = root / "example.in"
            fragment.write_bytes(b"@IF DEVELOPMENT=@\r\nempty\r\n@ELSE@\r\nset\r\n@END@\r\n")
            cache = root / "CMakeCache.txt"
            cache.write_text("FETCHCONTENT_SOURCE_DIR_SDL3:UNINITIALIZED=path with = in it\n", encoding="utf-8")
            result = run(["-c", 'here=$1; game=captaintoad; . "$here/games.sh"; DEVELOPMENT=; fill "$2"; '
                                'dependency_source . SDL3 sdl3-src; dependency_source . VOLK volk-src',
                          "check", KIT.as_posix(), fragment.name], tmp)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout.splitlines(), ["empty", "path with = in it", "./_deps/volk-src"])
            fragment.write_text("@IF DEVELOPMENT@\none\n@ELSE@\ntwo\n@ELSE@\nthree\n@END@\n", encoding="utf-8")
            result = run(["-c", 'here=$1; game=captaintoad; . "$here/games.sh"; fill "$2"',
                          "check", KIT.as_posix(), fragment.name], tmp)
            self.assertEqual(result.returncode, 1)
            self.assertIn("unexpected @ELSE@", result.stderr)

    def test_build_outputs_cannot_be_directories(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "game.zip").mkdir()
            (root / "game-universal.zip").mkdir()
            for script, output in [("package.sh", "game.zip"), ("package-macos.sh", "game.dmg")]:
                with self.subTest(script=script):
                    result = run([(KIT / script).as_posix(), "captaintoad", "0.0", output], root)
                    self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                    self.assertIn("Choose an archive file", result.stderr)
            self.assertFalse((root / "game.dmg").exists())

    def test_archive_paths_cannot_end_in_a_slash(self):
        with tempfile.TemporaryDirectory() as tmp:
            result = run([(KIT / "package.sh").as_posix(), "captaintoad", "0.0", "new.zip/"], tmp)
            self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
            self.assertIn("Choose an archive file", result.stderr)
            self.assertEqual(list(Path(tmp).iterdir()), [])

    def test_windows_check_requires_both_lz4_modules(self):
        if run(["-c", "command -v unzip"], KIT).returncode:
            self.skipTest("unzip is unavailable in the test shell")
        with tempfile.TemporaryDirectory() as tmp:
            archive = Path(tmp) / "download.zip"
            prefix = "CaptainToad--QilinRecomp/kit/python/Lib/site-packages/"
            commands = [
                ("lz4/_version.cp314-win_amd64.pyd", "no lz4 block module"),
                ("lz4/block/_block.cp314-win_amd64.pyd", "no lz4 version module"),
            ]
            for member, missing in commands:
                with self.subTest(missing=missing):
                    with zipfile.ZipFile(archive, "w") as z:
                        z.writestr(prefix + "capstone/lib/capstone.dll", "fixture")
                        z.writestr(prefix + member, "fixture")
                    result = run([(KIT / "check-windows.sh").as_posix(), "captaintoad", archive.name, "0.0"], tmp)
                    self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                    self.assertIn(missing, result.stderr)
            with zipfile.ZipFile(archive, "a") as z:
                z.writestr("unexpected.txt", "fixture")
            result = run([(KIT / "check-windows.sh").as_posix(), "captaintoad", archive.name, "0.0"], tmp)
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("unexpected archive entry", result.stderr)

    def test_linux_check_counts_hidden_top_level_files(self):
        if run(["-c", "command -v tar"], KIT).returncode:
            self.skipTest("tar is unavailable in the test shell")
        with tempfile.TemporaryDirectory() as tmp:
            archive = Path(tmp) / "download.tar.gz"
            with tarfile.open(archive, "w:gz") as tar:
                folder = tarfile.TarInfo("download")
                folder.type = tarfile.DIRTYPE
                tar.addfile(folder)
                tar.addfile(tarfile.TarInfo(".extra"))
            result = run([(KIT / "smoke-linux.sh").as_posix(), archive.name], tmp)
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("the download should hold one folder", result.stderr)

    def test_python_kit_validates_before_replacing_an_existing_kit(self):
        if run(["-c", "command -v tar"], KIT).returncode:
            self.skipTest("tar is unavailable in the test shell")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            keep = root / "kit/python/complete.txt"
            keep.parent.mkdir(parents=True)
            keep.write_text("installed", encoding="utf-8")
            archive = root / "python.tar.gz"
            with tarfile.open(archive, "w:gz") as tar:
                folder = tarfile.TarInfo("python")
                folder.type = tarfile.DIRTYPE
                folder.mode = 0o755
                tar.addfile(folder)
                tar.addfile(tarfile.TarInfo("python/python.exe"))
            for name, message in [("../python", "single component"), ("python", "no CPython LICENSE.txt")]:
                with self.subTest(name=name):
                    result = run([(KIT / "kit-python.sh").as_posix(), archive.name, "kit", name, "build"], root)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(message, result.stderr)
                    self.assertEqual(keep.read_text(encoding="utf-8"), "installed")
                    self.assertEqual(list((root / "kit").iterdir()), [keep.parent])

    def test_python_kit_restores_the_previous_folder_if_publication_fails(self):
        utility = run(["-c", "command -v tar >/dev/null && command -v mv"], KIT)
        if utility.returncode:
            self.skipTest("tar or mv is unavailable in the test shell")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            keep = root / "kit/python/complete.txt"
            keep.parent.mkdir(parents=True)
            keep.write_text("installed", encoding="utf-8")
            archive = root / "python.tar.gz"
            with tarfile.open(archive, "w:gz") as tar:
                for name, data in {
                    "bin/python3": b"#!/bin/sh\nexit 0\n",  # the fixture already contains pip's outputs
                    "lib/python3.12/LICENSE.txt": b"fixture license\n",
                    "lib/python3.12/site-packages/capstone-0.dist-info/LICENSE.txt": b"fixture capstone license\n",
                    "lib/python3.12/site-packages/lz4-0.dist-info/LICENSE.txt": b"fixture lz4 license\n",
                }.items():
                    item = tarfile.TarInfo("python/" + name)
                    item.mode = 0o755 if name == "bin/python3" else 0o644
                    item.size = len(data)
                    tar.addfile(item, io.BytesIO(data))
            helpers = root / "helpers"
            helpers.mkdir()
            mv = helpers / "mv"
            mv.write_text('#!/bin/sh\ncase "$1" in */.kit-python-*/python) exit 1 ;; esac\n'
                          'exec "$QILIN_TEST_REAL_MV" "$@"\n', encoding="utf-8", newline="\n")
            mv.chmod(0o755)
            args = [(KIT / "kit-python.sh").as_posix(), archive.name, "kit", "python", "build"]
            with patch.dict(ENV, {"PATH": str(helpers) + os.pathsep + ENV["PATH"],
                                  "QILIN_TEST_REAL_MV": utility.stdout.strip()}):
                result = run(args, root)
            self.assertNotEqual(result.returncode, 0, result.stdout)
            self.assertEqual(keep.read_text(encoding="utf-8"), "installed")
            self.assertEqual(list((root / "kit").iterdir()), [keep.parent])
            result = run(args, root)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertFalse(keep.exists())
            self.assertTrue((root / "kit/python/bin/python3").is_file())
            self.assertTrue((root / "kit/lift/recomp/__main__.py").is_file())
            self.assertTrue((root / "build/kit-python-licences/python-lz4/LICENSE.txt").is_file())


if __name__ == "__main__":
    if not SHELL or run(["-c", "command -v dirname && command -v basename && command -v awk && command -v sed"],
                        KIT).returncode != 0:
        print("shell packaging utilities unavailable")
        sys.exit(77)
    unittest.main()
