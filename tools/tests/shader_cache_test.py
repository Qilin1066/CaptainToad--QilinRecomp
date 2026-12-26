import contextlib
import io
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
from urllib.error import HTTPError

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "gpu"))
import build_shader_cache as cache


class ShaderCacheTests(unittest.TestCase):
    @unittest.skipUnless(shutil.which("git"), "Git is needed for the source fallback")
    def test_missing_archive_fetches_only_the_pinned_source(self):
        origin = self.root / "shader-origin.git"
        source = origin / "src" / "Demo.Shader"
        source.mkdir(parents=True)
        (source / "Shader.cs").write_text("// shader fixture\n", encoding="utf-8")
        (origin / "LICENSE.txt").write_text("test license\n", encoding="utf-8")
        (origin / "unrelated.txt").write_text("not part of the shader tool\n", encoding="utf-8")
        git = ["git", "-C", str(origin)]
        subprocess.run([*git, "init", "--quiet"], check=True)
        subprocess.run([*git, "add", "."], check=True)
        subprocess.run([*git, "-c", "user.name=Shader Test", "-c", "user.email=shader@example.invalid",
                        "commit", "--quiet", "-m", "Fixture"], check=True)
        pinned = subprocess.check_output([*git, "rev-parse", "HEAD"], text=True).strip()
        missing = HTTPError(cache.RYUBING_URL, 404, "not found", None, None)
        with patch.object(cache, "RYUBING_REPOSITORY", str(origin)[:-4]), patch.object(cache, "RYUBING_COMMIT", pinned), \
             patch.object(cache, "PROJECTS", ("Demo.Shader",)), patch.object(cache, "ROOT_FILES", ("LICENSE.txt",)), \
             patch.object(cache, "run", side_effect=lambda cmd, **kw: subprocess.run(cmd, check=True, **kw)), \
             patch.object(cache.urllib.request, "urlopen", side_effect=missing) as download:
            result = Path(cache.fetch_ryubing(self.work))
            self.assertEqual((result / "src" / "Demo.Shader" / "Shader.cs").read_text(encoding="utf-8"), "// shader fixture\n")
            self.assertFalse((result / "unrelated.txt").exists())
            self.assertEqual(Path(cache.fetch_ryubing(self.work)), result)
            download.assert_called_once()

    def test_a_busy_server_is_asked_again(self):
        busy, answer = HTTPError("x", 503, "busy", None, None), io.BytesIO(b"whole")
        with patch.object(cache.urllib.request, "urlopen", side_effect=[busy, ConnectionResetError(), answer]) as asked, \
             patch.object(cache.time, "sleep") as slept:
            cache.download("x", self.root / "got")
        self.assertEqual((self.root / "got").read_bytes(), b"whole")
        self.assertEqual((asked.call_count, slept.call_count), (3, 2))
        with patch.object(cache.urllib.request, "urlopen", side_effect=busy) as asked, patch.object(cache.time, "sleep"):
            self.assertRaises(HTTPError, cache.download, "x", self.root / "got")
        self.assertEqual(asked.call_count, 4)

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.romfs = self.root / "romfs"
        (self.romfs / "ShaderData").mkdir(parents=True)
        self.exefs = self.root / "exefs"
        self.exefs.mkdir()
        self.work = self.root / "work"
        self.work.mkdir()
        self.out = self.root / "output" / "shader.pack"
        self.translator = self.root / "translator.exe"
        self.translator.write_bytes(b"translator")
        self.args = SimpleNamespace(romfs=str(self.romfs), exefs=str(self.exefs), all_romfs=False,
                                    clean=False, no_retry=False, spirv_val=None, threads=1)
        self.extracts = 0
        self.translates = 0
        self.outcome = "ok"
        self.job_dir = None
        self.addCleanup(patch.stopall)
        patch.object(cache, "run", side_effect=self.fake_run).start()

    def fake_run(self, cmd):
        if cmd[2].endswith("shader_archives.py"):
            self.assertEqual(cmd[1], "-I")  # isolated: the player's PYTHONPATH/PYTHONHOME left out
            self.extracts += 1
            folder = Path(cmd[5])
            folder.mkdir()
            (folder / "jobs.tsv").write_text("key\tstage\tgroup\tuses\tfirst_id\n", encoding="utf-8")
            return
        self.translates += 1
        self.job_dir = Path(cmd[cmd.index("--jobs") + 1])
        self.assertTrue((self.job_dir / "jobs.tsv").is_file())
        stage = Path(cmd[cmd.index("--out") + 1])
        self.assertNotEqual(stage, self.out)
        if self.outcome == "invalid":
            stage.write_bytes(b"incomplete")
        elif self.outcome == "fails":
            stage.write_bytes(b"incomplete")
            raise RuntimeError("translator failed after opening the output")
        elif self.outcome == "ok":
            stage.write_bytes(struct.pack("<8sIIQ", b"TOADSPV1", 1, 0, 24))

    def build(self):
        with contextlib.redirect_stdout(io.StringIO()):
            cache.build_pack(self.args, str(self.work), str(self.out), [str(self.translator)],
                             cache.source_stamp(self.args))

    def test_matching_pack_is_reused_but_truncated_pack_is_rebuilt(self):
        self.build()
        self.build()
        self.assertEqual((self.extracts, self.translates), (1, 1))
        self.out.write_bytes(b"TOADSPV1")
        self.build()
        self.assertEqual((self.extracts, self.translates), (1, 2))
        self.assertIsNotNone(cache.pack_marker(self.out))

    def test_failed_or_missing_output_preserves_existing_pack_and_stamp(self):
        self.build()
        prev = self.out.read_bytes(), self.out.with_suffix(".pack.stamp").read_bytes()
        self.translator.write_bytes(b"other translator")
        for outcome, error in [("fails", RuntimeError), ("invalid", ValueError), ("missing", ValueError)]:
            self.outcome = outcome
            with self.assertRaises(error):
                self.build()
            self.assertEqual(prev, (self.out.read_bytes(), self.out.with_suffix(".pack.stamp").read_bytes()))
        self.assertEqual(self.extracts, 1)

    def test_failed_initial_build_cannot_reuse_jobs_after_game_inputs_change(self):
        self.outcome = "fails"
        with self.assertRaises(RuntimeError):
            self.build()
        self.assertFalse(self.out.exists())
        (self.exefs / "main").write_bytes(b"another executable")
        self.outcome = "ok"
        self.build()
        self.assertEqual((self.extracts, self.translates), (2, 2))

    def test_changed_inputs_during_extraction_discard_staged_jobs(self):
        def edit_after_extraction(cmd):
            self.fake_run(cmd)
            (self.romfs / "ShaderData" / "new.bin").write_bytes(b"changed")

        with patch.object(cache, "run", side_effect=edit_after_extraction):
            with self.assertRaisesRegex(ValueError, "input files changed"):
                self.build()
        self.assertEqual((self.extracts, self.translates), (1, 0))
        self.assertFalse(list(self.work.glob("jobs-*")))
        self.assertFalse(self.out.exists())
        self.build()
        self.assertEqual((self.extracts, self.translates), (2, 1))

    def test_changed_inputs_during_translation_preserve_the_previous_pack(self):
        self.build()
        stamp = self.out.with_suffix(".pack.stamp")
        old = self.out.read_bytes(), stamp.read_bytes(), self.out.stat().st_mtime_ns
        self.args.force = True

        def edit_after_translation(cmd):
            self.fake_run(cmd)
            (self.exefs / "sdk").write_bytes(b"changed")

        with patch.object(cache, "run", side_effect=edit_after_translation):
            with self.assertRaisesRegex(ValueError, "input files changed"):
                self.build()
        self.assertEqual((self.extracts, self.translates), (1, 2))
        self.assertEqual(old, (self.out.read_bytes(), stamp.read_bytes(), self.out.stat().st_mtime_ns))
        self.build()
        self.assertEqual((self.extracts, self.translates), (2, 3))

    def test_clean_removes_only_private_jobs_even_after_failure(self):
        self.build()
        previous_jobs = self.job_dir
        self.translator.write_bytes(b"another translator")
        self.args.clean = True
        self.outcome = "fails"
        with self.assertRaises(RuntimeError):
            self.build()
        self.assertFalse(self.job_dir.exists())
        self.assertTrue(previous_jobs.is_dir())
        self.assertFalse(list(self.work.glob(".shader-jobs-*")))

    def test_validator_revision_revalidates_pack_without_reextracting_game(self):
        tool = self.root / "spirv-val.exe"
        self.args.spirv_val = str(tool)
        with patch.object(cache.shutil, "which", return_value=str(tool)):
            tool.write_bytes(b"first")
            self.build()
            tool.write_bytes(b"second")
            self.build()
        self.assertEqual((self.extracts, self.translates), (1, 2))

    def test_the_same_programs_from_other_files_keep_the_pack(self):
        self.build()
        shader = self.romfs / "ShaderData" / "extracted-again"
        shader.write_bytes(b"another copy of the game")
        self.build()  # the files differ, the programs taken from them don't
        self.assertEqual((self.extracts, self.translates), (2, 1))
        self.build()  # and that is remembered
        self.assertEqual((self.extracts, self.translates), (2, 1))
        self.translator.write_bytes(b"other translator")
        self.build()
        self.assertEqual(self.translates, 2)
        self.args.force = True
        self.build()
        self.assertEqual(self.translates, 3)

    def test_unrelated_exefs_files_do_not_invalidate_a_pack(self):
        (self.exefs / "main").write_bytes(b"shader source")
        self.build()
        (self.exefs / "not-scanned").write_bytes(b"unrelated data")
        self.build()
        self.assertEqual((self.extracts, self.translates), (1, 1))
        self.assertEqual(list(cache.source_stamp(self.args)["files"]["exefs"]), ["main"])

    def test_incomplete_directory_scan_cannot_claim_a_pack_is_current(self):
        self.build()
        old_stamp = self.out.with_suffix(".pack.stamp").read_bytes()
        argv = ["cache", "--romfs", str(self.romfs), "--exefs", str(self.exefs), "--work", str(self.work),
                "--translator", str(self.translator), "--out", str(self.out), "--plan", "--json"]

        def blocked_walk(root, *, onerror):
            onerror(PermissionError(13, "blocked shader directory", str(Path(root) / "hidden")))

        with patch.object(cache.sa.os, "walk", side_effect=blocked_walk), patch.object(sys, "argv", argv), \
             contextlib.redirect_stdout(io.StringIO()) as stdout:
            with self.assertRaises(SystemExit) as stopped:
                cache.main()
        self.assertEqual(stopped.exception.code, 1)
        plan = json.loads(stdout.getvalue())
        self.assertFalse(plan["up_to_date"])
        self.assertIn("blocked shader directory", plan["error"])
        self.assertEqual(self.out.with_suffix(".pack.stamp").read_bytes(), old_stamp)
        self.assertEqual((self.extracts, self.translates), (1, 1))

    def test_scan_scope_has_its_own_stamp_even_with_identical_metadata(self):
        self.build()
        self.args.all_romfs = True
        self.build()
        self.assertEqual((self.extracts, self.translates), (2, 1))  # extracted again; the same programs, so not translated again

    def test_invalid_game_input_or_repository_output_is_refused_before_running(self):
        argv = ["cache", "--romfs", str(self.romfs), "--work", str(self.work),
                "--translator", str(self.translator), "--out", str(Path(cache.REPO) / "pack")]
        for args, message in [(argv, "outside the repository"), (argv + ["--exefs", str(self.root / "missing")], "no ExeFS")]:
            with patch.object(sys, "argv", args), contextlib.redirect_stderr(io.StringIO()) as error:
                with self.assertRaises(SystemExit) as stopped:
                    cache.main()
                self.assertIn(message, str(stopped.exception) + error.getvalue())
        self.assertEqual((self.extracts, self.translates), (0, 0))

    def test_plan_is_read_only_and_explains_stale_inputs(self):
        absent = self.root / "absent-work"
        argv = ["cache", "--romfs", str(self.romfs), "--exefs", str(self.exefs), "--work", str(absent),
                "--translator", str(self.translator), "--out", str(self.out), "--plan", "--json"]
        with patch.object(sys, "argv", argv), contextlib.redirect_stdout(io.StringIO()) as stdout:
            cache.main()
        plan = json.loads(stdout.getvalue())
        self.assertFalse(plan["up_to_date"])
        self.assertIn("pack missing or its header is invalid", plan["reasons"])
        self.assertFalse(absent.exists())
        self.assertFalse(self.out.parent.exists())
        self.assertEqual((self.extracts, self.translates), (0, 0))
        self.build()
        argv[argv.index(str(absent))] = str(self.work)
        with patch.object(sys, "argv", argv), contextlib.redirect_stdout(io.StringIO()) as stdout:
            cache.main()
        plan = json.loads(stdout.getvalue())
        self.assertTrue(plan["up_to_date"])
        self.assertTrue(plan["reuse_jobs"])
        self.translator.write_bytes(b"new translator")
        with patch.object(sys, "argv", [*argv, "--clean"]), contextlib.redirect_stdout(io.StringIO()) as stdout:
            cache.main()
        plan = json.loads(stdout.getvalue())
        self.assertEqual(plan["reasons"], ["translator changed"])
        self.assertTrue(plan["jobs_cached"])
        self.assertFalse(plan["reuse_jobs"])
        self.assertEqual((self.extracts, self.translates), (1, 1))

    def test_folders_in_any_letters_are_named_as_they_are(self):
        # In programs of their own, as the kit runs them: a pipe there has the PC's code page (cp1252, say).
        folder = self.root / "\u30c8\u30de\u30b9 \u00fc"
        folder.mkdir()
        tool = Path(cache.__file__)
        lift = ("import sys, runpy; sys.path.insert(0, sys.argv.pop(1)); "
                "runpy.run_module('recomp', run_name='__main__', alter_sys=True)")
        for what, command in [
            ("shaders", [str(tool), "--romfs", str(self.romfs), "--exefs", str(self.exefs), "--translator", str(self.translator),
                         "--work", str(folder), "--out", str(folder / "shaders.pack"), "--plan"]),
            ("a missing RomFS", [str(tool), "--romfs", str(folder / "missing"), "--work", str(folder)]),
            ("the lifter", ["-c", lift, str(tool.parents[2]), str(folder / "main"), str(folder)]),
        ]:
            ended = subprocess.run([sys.executable, "-I", "-B", *command], capture_output=True)
            said = (ended.stdout + ended.stderr).decode("utf-8")
            if "No module named" in said:
                continue  # (the lifter without capstone)
            self.assertIn(folder.name, said, what)
            self.assertNotIn("codec", said, what)

    def test_a_folder_past_260_characters_is_worked_in(self):
        deep = self.root / ("d" * 120) / ("e" * 120)
        if os.name == "nt":  # as qilin gives it (path.hpp, deep_path)
            deep = Path("\\\\?\\" + str(deep))
        shutil.copytree(self.romfs, deep / "romfs")
        shutil.copytree(self.exefs, deep / "exefs")
        self.args.romfs, self.args.exefs = str(deep / "romfs"), str(deep / "exefs")
        self.work, self.out = deep / "shader-work", deep / "shaders.pack"
        self.work.mkdir()
        self.build()
        self.assertTrue(self.out.is_file())
        self.build()
        self.assertEqual((self.extracts, self.translates), (1, 1))
        shutil.rmtree(deep)

    def test_force_rebuild_reuses_compatible_jobs(self):
        self.build()
        self.args.force = True
        self.build()
        self.assertEqual((self.extracts, self.translates), (1, 2))

    def test_stamp_publication_failure_restores_pack(self):
        self.build()
        stamp = self.out.with_suffix(".pack.stamp")
        old = self.out.read_bytes(), stamp.read_bytes(), self.out.stat().st_mtime_ns
        self.args.force = True
        replace = Path.replace

        def fail_stamp(path, target):
            if path.name == "stamp.json":
                raise OSError("test failed to publish stamp")
            return replace(path, target)

        with patch.object(Path, "replace", fail_stamp), self.assertRaisesRegex(OSError, "test failed"):
            self.build()
        self.assertEqual(old, (self.out.read_bytes(), stamp.read_bytes(), self.out.stat().st_mtime_ns))
        self.assertFalse(list(self.out.parent.glob(".shader-pack-*")))

    def parts(self, cut_at=None):
        """A translation in parts of two over seven programs, with a stand-in that packs each program's code. The
        programs each start was given."""
        keys = [f"{n:032x}" for n in (9, 3, 7, 1, 8, 2, 5)]
        starts = []

        def pack(path, records):
            data, index = bytearray(24), []
            for key, record in sorted(records):
                data += bytes(-len(data) % 8)
                index.append(struct.pack("<16sQII", bytes.fromhex(key), len(data), len(record), 0))
                data += record
            data += bytes(-len(data) % 8)
            data[:24] = struct.pack("<8sIIQ", b"TOADSPV1", 1, len(index), len(data))
            path.write_bytes(bytes(data) + b"".join(index))

        def fake(cmd, quiet=False):
            if cmd[2].endswith("shader_archives.py"):
                folder = Path(cmd[5])
                folder.mkdir()
                (folder / "jobs.tsv").write_text("key\tstage\n" + "".join(f"{k}\tpixel\n" for k in keys), encoding="utf-8")
                for n, key in enumerate(keys):
                    (folder / f"code_{key}.bin").write_bytes(bytes([n]) * (100 + 4 * n))
                    (folder / f"ctrl_{key}.bin").write_bytes(b"c")
                return
            jobs, out = (Path(cmd[cmd.index(name) + 1]) for name in ("--jobs", "--out"))
            given = [line.split("\t")[0] for line in (jobs / "jobs.tsv").read_text(encoding="utf-8").splitlines()[1:]]
            starts.append(given)
            if len(starts) == cut_at:
                raise KeyboardInterrupt
            pack(out, [(key, (jobs / f"code_{key}.bin").read_bytes()) for key in given])

        self.args.clean = True
        self.whole = self.root / "whole.pack"
        pack(self.whole, [(key, bytes([n]) * (100 + 4 * n)) for n, key in enumerate(keys)])
        with patch.object(cache, "run", side_effect=fake):
            try:
                self.build()
            except KeyboardInterrupt:
                pass
        return starts

    def test_a_translation_that_was_cut_off_goes_on(self):
        self.args.part = 2
        begun, note = (Path(str(self.out) + end) for end in (".begun", ".begun.json"))
        self.assertEqual([len(s) for s in self.parts(cut_at=3)], [2, 2, 2])
        self.assertFalse(self.out.exists())
        with begun.open("ab") as f:  # cut off while the next part was added
            f.write(b"half a record")
        self.assertEqual([len(s) for s in self.parts()], [2, 1])
        self.assertEqual(self.out.read_bytes(), self.whole.read_bytes())  # as from one start
        self.assertFalse(begun.exists() or note.exists())
        self.assertEqual(self.parts(), [])

    def test_a_begun_pack_of_something_else_or_cut_short_is_not_gone_on_with(self):
        self.args.part = 2
        begun, note = (Path(str(self.out) + end) for end in (".begun", ".begun.json"))
        self.parts(cut_at=4)
        self.translator.write_bytes(b"another translator")
        self.assertEqual(len(self.parts(cut_at=3)), 3)
        os.truncate(begun, 100)
        self.assertEqual(len(self.parts(cut_at=3)), 3)
        note.write_text('{"done": 4', encoding="utf-8")
        self.assertEqual(len(self.parts(cut_at=3)), 3)
        self.args.force = True
        self.assertEqual(len(self.parts()), 4)
        self.assertEqual(self.out.read_bytes(), self.whole.read_bytes())


if __name__ == "__main__":
    unittest.main()
