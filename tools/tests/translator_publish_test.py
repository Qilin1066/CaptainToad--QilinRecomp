#!/usr/bin/env python3
"""Exercise translator package publication with standalone fixture files."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from tools.gpu import publish_translator as publisher
from tools.staged_output import RollbackFailure, output_stage, publish_staged

runtime_licences = publisher.runtime_licences


class PublishTests(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name).resolve()
        self.release = self.root / "release"
        self.release.mkdir()
        self.tool = self.root / "tool"
        self.tool.mkdir()
        self.source = self.root / "source"
        self.source.mkdir()
        (self.source / "LICENSE.txt").write_text("fixture translator license", encoding="utf-8")
        self.license = self.root / ".NET LICENSE"
        self.notices = self.root / ".NET NOTICES"
        self.license.write_text("fixture runtime license", encoding="utf-8")
        self.notices.write_text("fixture runtime notices", encoding="utf-8")
        licenses = patch.object(publisher, "runtime_licences", return_value=[self.license, self.notices])
        self.addCleanup(licenses.stop)
        licenses.start()

    def component(self, rid, data):
        folder = self.release / rid
        folder.mkdir()
        exe = folder / publisher.executable_name(rid)
        exe.write_bytes(data)
        return exe

    def test_failed_publication_restores_a_removed_output(self):
        obsolete = self.release / "obsolete.txt"
        obsolete.write_text("prior output", encoding="utf-8")
        replace = Path.replace
        with output_stage(self.release, ".publish-fixture-") as stage:
            incoming = stage / "new.txt"
            incoming.write_text("new output", encoding="utf-8")

            def blocked(source, target):
                if source == incoming:
                    raise PermissionError("output is busy")
                return replace(source, target)

            with patch.object(Path, "replace", blocked), self.assertRaises(PermissionError):
                publish_staged(self.release, stage, {obsolete.name: None, incoming.name: incoming})
            self.assertEqual(obsolete.read_text(encoding="utf-8"), "prior output")
            self.assertFalse((self.release / incoming.name).exists())

    @staticmethod
    def build(command, **kwargs):
        if not all(isinstance(part, str) for part in command):
            raise TypeError("the build wrapper expects string arguments")
        rid = command[command.index("-r") + 1]
        output = Path(command[-1])
        output.mkdir()
        (output / publisher.executable_name(rid)).write_bytes(rid.encode("ascii"))
        (output / "unused").write_bytes(b"unused")

    def test_success_and_partial_rebuild(self):
        previous = self.component("win-x64", b"old windows")
        self.component("linux-arm64", b"retained arm")
        with patch.object(publisher.bsc, "run", side_effect=self.build):
            publisher.publish_targets(self.release, ["win-x64"], "dotnet", self.tool, self.source, {})
        self.assertEqual(previous.read_bytes(), b"win-x64")
        self.assertFalse((previous.parent / "unused").exists())
        license_dir = previous.parent / "LICENSES"
        self.assertEqual(len(list(license_dir.iterdir())), 4)
        sums = (self.release / "SHA256SUMS").read_text(encoding="ascii")
        self.assertIn(hashlib.sha256(b"retained arm").hexdigest() + "  linux-arm64/shader_xlate", sums)
        self.assertIn(hashlib.sha256(b"win-x64").hexdigest() + "  win-x64/shader_xlate.exe", sums)
        self.assertFalse(list(self.release.glob(".shader-xlate-*")))

    def test_compiler_failure_leaves_every_platform(self):
        first = self.component("win-x64", b"old win")
        second = self.component("linux-x64", b"old linux")
        manifest = self.release / "SHA256SUMS"
        manifest.write_bytes(b"old sums")
        count = 0

        def fail_on_second(command, **kwargs):
            nonlocal count
            count += 1
            if count == 2:
                raise subprocess.CalledProcessError(1, command)
            self.build(command)

        with patch.object(publisher.bsc, "run", side_effect=fail_on_second):
            with self.assertRaises(subprocess.CalledProcessError):
                publisher.publish_targets(self.release, ["win-x64", "linux-x64"], "dotnet", self.tool, self.source, {})
        self.assertEqual(first.read_bytes(), b"old win")
        self.assertEqual(second.read_bytes(), b"old linux")
        self.assertEqual(manifest.read_bytes(), b"old sums")
        self.assertFalse(list(self.release.glob(".shader-xlate-*")))

    def test_failed_commit_restores_packages(self):
        first = self.component("win-x64", b"old win")
        second = self.component("linux-x64", b"old linux")
        manifest = self.release / "SHA256SUMS"
        manifest.write_bytes(b"old sums")
        real_replace = Path.replace

        def one_blocked_rename(source, target):
            if source.parent.name.startswith(".shader-xlate-") and source.name == "linux-x64":
                raise PermissionError("fixture blocked target")
            return real_replace(source, target)

        with patch.object(publisher.bsc, "run", side_effect=self.build), patch.object(Path, "replace", one_blocked_rename):
            with self.assertRaisesRegex(PermissionError, "fixture blocked"):
                publisher.publish_targets(self.release, ["win-x64", "linux-x64"], "dotnet", self.tool, self.source, {})
        self.assertEqual(first.read_bytes(), b"old win")
        self.assertEqual(second.read_bytes(), b"old linux")
        self.assertEqual(manifest.read_bytes(), b"old sums")

    def test_other_process_holds_publication_lock(self):
        first = self.component("win-x64", b"old windows")
        lock_script = """
import sys
from pathlib import Path
from tools.staged_output import lock_output
with lock_output(Path(sys.argv[1]), ".qilin-publish.lock"):
    print("locked", flush=True)
    sys.stdin.readline()
"""
        with subprocess.Popen([sys.executable, "-c", lock_script, str(self.release)], cwd=ROOT,
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as locker:
            try:
                self.assertEqual(locker.stdout.readline().strip(), "locked")
                with patch.object(publisher.bsc, "run", side_effect=self.build):
                    with self.assertRaisesRegex(ValueError, "another build is using"):
                        publisher.publish_targets(self.release, ["win-x64"], "dotnet", self.tool, self.source, {})
                self.assertEqual(first.read_bytes(), b"old windows")
                self.assertFalse(list(self.release.glob(".shader-xlate-*")))
            finally:
                locker.communicate("\n", timeout=60)
        with patch.object(publisher.bsc, "run", side_effect=self.build):
            publisher.publish_targets(self.release, ["win-x64"], "dotnet", self.tool, self.source, {})
        self.assertEqual(first.read_bytes(), b"win-x64")

    def test_publish_rejects_overlapping_sources_before_replacement(self):
        target = self.release / "fixture"
        target.mkdir()
        (target / "old").touch()
        with output_stage(self.release, ".publish-fixture-") as stage:
            folder = stage / "folder"
            folder.mkdir()
            child = folder / "child"
            child.touch()
            with self.assertRaisesRegex(ValueError, "duplicate staged output"):
                publish_staged(self.release, stage, {"first": child, "second": child})
            with self.assertRaisesRegex(ValueError, "inside another staged output"):
                publish_staged(self.release, stage, {"fixture": folder, "extra": child})
            with self.assertRaisesRegex(ValueError, "invalid release output name"):
                publish_staged(self.release, stage, {".qilin-publish.lock": child})
            self.assertTrue((target / "old").is_file())
            self.assertTrue(child.is_file())

    def test_failed_restore_still_restores_other_outputs(self):
        names = ("first", "second", "last")
        for name in names:
            (self.release / name).write_text(f"old {name}", encoding="utf-8")
        real_replace = Path.replace
        with self.assertRaisesRegex(RollbackFailure, "fixture blocked restore"):
            with output_stage(self.release, ".publish-fixture-") as stage:
                for name in names:
                    (stage / name).write_text(f"new {name}", encoding="utf-8")

                def block_last(source, target):
                    if source == stage / "last":
                        raise PermissionError("fixture blocked publication")
                    if source == stage / "previous" / "last":
                        raise PermissionError("fixture blocked restore")
                    return real_replace(source, target)

                with patch.object(Path, "replace", block_last):
                    publish_staged(self.release, stage, {name: stage / name for name in names})
        for name in names[:2]:
            self.assertEqual((self.release / name).read_text(encoding="utf-8"), f"old {name}")
        self.assertEqual((stage / "previous" / "last").read_text(encoding="utf-8"), "old last")

    def test_restore_can_replace_a_new_file_that_could_not_be_moved_aside(self):
        first = self.release / "first"
        first.write_bytes(b"old first")
        real_replace = Path.replace
        with self.assertRaisesRegex(PermissionError, "fixture blocked publication"):
            with output_stage(self.release, ".publish-fixture-") as stage:
                staged = {name: stage / name for name in ("first", "last")}
                for output in staged.values():
                    output.write_bytes(b"new data")

                def blocked_moves(source, target):
                    if source == staged["last"]:
                        raise PermissionError("fixture blocked publication")
                    if source == first and target == stage / "rejected" / "first":
                        raise PermissionError("fixture blocked eviction")
                    return real_replace(source, target)

                with patch.object(Path, "replace", blocked_moves):
                    publish_staged(self.release, stage, staged)
        self.assertEqual(first.read_bytes(), b"old first")
        self.assertFalse(list(self.release.glob(".publish-fixture-*")))

    def test_restore_licenses(self):
        name = "microsoft.netcore.app.runtime.linux-x64"
        packages = self.root / "packages"
        license_folder = packages / name / "10.0.1"
        license_folder.mkdir(parents=True)
        license = license_folder / "LICENSE.TXT"
        notices = license_folder / "THIRD-PARTY-NOTICES.TXT"
        license.touch()
        notices.touch()
        obj = self.tool / "obj"
        obj.mkdir()
        (obj / "project.assets.json").write_text(json.dumps({
            "project": {"restore": {"packagesPath": str(packages)}, "frameworks": {
                "net10.0": {"downloadDependencies": [{"name": name.upper(), "version": "[10.0.1,10.0.1]"}]}}},
        }), encoding="utf-8")
        self.assertEqual([Path(path) for path in runtime_licences(self.tool, "linux-x64")], [license, notices])


if __name__ == "__main__":
    unittest.main()
