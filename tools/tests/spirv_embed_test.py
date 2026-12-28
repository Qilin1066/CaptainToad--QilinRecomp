#!/usr/bin/env python3
"""Exercise generated shader publication with synthetic compiler output."""
import errno
import importlib.util
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from tools.gpu import gen_alpha_test_spv, gen_spirv, spirv_embed

spec = importlib.util.spec_from_file_location("post_generator", ROOT / "runtime/post/shaders/gen_spirv.py")
post_generator = importlib.util.module_from_spec(spec)
spec.loader.exec_module(post_generator)

HEADER = struct.pack("<6I", 0x07230203, 0x00010000, 0, 2, 0, 0x00010000)


class ShaderEmbeds(unittest.TestCase):
    def setUp(self):
        self.scratch = tempfile.TemporaryDirectory()
        self.addCleanup(self.scratch.cleanup)
        self.folder = Path(self.scratch.name)
        self.sources = self.folder / "src"
        self.sources.mkdir()
        self.calls = []
        mock = patch.object(subprocess, "run", side_effect=self.run_tool)
        mock.start()
        self.addCleanup(mock.stop)

    def source(self, name, mode="normal"):
        path = self.sources / name
        path.write_text(mode, encoding="utf-8")
        return path

    def run_tool(self, command, **options):
        self.calls.append(command)
        if command[0] == "compiler":
            source, destination = map(Path, (command[-3], command[-1]))
            mode = source.read_text(encoding="utf-8")
            if mode == "error":
                return subprocess.CompletedProcess(command, 1, "invalid expression in this shader")
            destination.write_bytes({
                "normal": HEADER,
                "header-only": HEADER[:-4],
                "zero-length-instruction": HEADER + struct.pack("<I", 0),
                "truncated-instruction": HEADER + struct.pack("<I", 2 << 16 | 17),
            }.get(mode, b"corrupt"))
        elif command[0] == "translator":
            Path(command[-1]).write_bytes(Path(command[-2]).read_bytes())
        elif command[0] == "bad-validator":
            return subprocess.CompletedProcess(command, 1, "module validation failed")
        else:
            self.assertEqual(command[0], "validator")
            self.assertTrue(Path(command[-1]).is_file())
        return subprocess.CompletedProcess(command, 0, "")

    def test_check_and_idempotence(self):
        source = self.source("one.comp")
        include = self.folder / "one_spv.inc"
        with self.assertRaisesRegex(ValueError, "need updating"):
            gen_spirv.generate("compiler", [source], self.folder, check=True)
        self.assertFalse(include.exists())
        self.assertEqual(gen_spirv.generate("compiler", [source], self.folder, "validator"), [include])
        self.assertIn("0x07230203", include.read_text(encoding="utf-8"))
        self.assertTrue(any(call[0] == "validator" for call in self.calls))
        before = include.stat().st_mtime_ns
        self.assertEqual(gen_spirv.generate("compiler", [source], self.folder, check=True), [])
        self.assertEqual(gen_spirv.generate("compiler", [source], self.folder), [])
        self.assertEqual(include.stat().st_mtime_ns, before)

    def test_compile_validation_and_output_errors_preserve_includes(self):
        good = self.source("one.comp")
        previous = self.folder / "one_spv.inc"
        previous.write_bytes(b"previous")
        for mode, error in (("error", "invalid expression"), ("corrupt", "incomplete SPIR-V")):
            bad = self.source("two.comp", mode)
            with self.assertRaisesRegex(ValueError, error):
                gen_spirv.generate("compiler", [good, bad], self.folder)
            self.assertEqual(previous.read_bytes(), b"previous")
            self.assertFalse((self.folder / "two_spv.inc").exists())
        with self.assertRaisesRegex(ValueError, "module validation failed"):
            gen_spirv.generate("compiler", [good], self.folder, "bad-validator")
        self.assertEqual(previous.read_bytes(), b"previous")
        blob = self.folder / "bad-header.spv"
        blob.write_bytes(bytes(20))
        with self.assertRaisesRegex(ValueError, "invalid SPIR-V header"):
            spirv_embed.spirv_words(blob, "fixture")

    def test_post_arrays(self):
        self.source("full_screen.vert")
        self.source("downsample.frag")
        include = self.folder / "post.inc"
        changed = post_generator.compile_all("compiler", self.sources, include, "fixture")
        self.assertEqual(changed, [include])
        old = include.read_bytes()
        self.assertIn(b"kFullScreenVert", old)
        invalid = self.source("bad-name.vert")
        with self.assertRaisesRegex(ValueError, "cannot form"):
            post_generator.compile_all("compiler", self.sources, include, "fixture")
        invalid.unlink()
        self.source("full__screen.vert")
        with self.assertRaisesRegex(ValueError, "duplicate generated array"):
            post_generator.compile_all("compiler", self.sources, include, "fixture")
        self.assertEqual(include.read_bytes(), old)

    def test_word_aligned_truncation_preserves_includes_without_validator(self):
        good = self.source("one.comp")
        previous = self.folder / "one_spv.inc"
        previous.write_bytes(b"previous")
        for mode, expected in (("header-only", "missing SPIR-V instructions"),
                               ("zero-length-instruction", "invalid SPIR-V instruction at word 6"),
                               ("truncated-instruction", "invalid SPIR-V instruction at word 6")):
            with self.subTest(mode=mode):
                bad = self.source(f"{mode}.comp", mode)
                with self.assertRaisesRegex(ValueError, expected):
                    gen_spirv.generate("compiler", [good, bad], self.folder)
                self.assertEqual(previous.read_bytes(), b"previous")
                self.assertFalse((self.folder / f"{mode}_spv.inc").exists())

    def test_full_disk_during_staging_preserves_all_shader_includes(self):
        first = self.folder / "one.inc"
        second = self.folder / "two.inc"
        first.write_bytes(b"first")
        second.write_bytes(b"second")
        named_file = tempfile.NamedTemporaryFile

        def limited_storage(*args, **kwargs):
            if kwargs["prefix"].startswith(".two.inc."):
                raise OSError(errno.ENOSPC, "fixture disk full")
            return named_file(*args, **kwargs)

        with patch.object(tempfile, "NamedTemporaryFile", side_effect=limited_storage):
            with self.assertRaises(OSError) as error:
                spirv_embed.write_outputs({first: "replacement one", second: "replacement two"})
        self.assertEqual(error.exception.errno, errno.ENOSPC)
        self.assertEqual(first.read_bytes(), b"first")
        self.assertEqual(second.read_bytes(), b"second")
        self.assertEqual(list(self.folder.glob(".*.inc.*")), [])

    def test_alpha_transform(self):
        self.source("alpha_test.vert")
        self.source("alpha_test.frag")
        output = self.folder / "alpha.inc"
        changed = gen_alpha_test_spv.generate("compiler", ["translator"], self.sources, output, "validator")
        self.assertEqual(changed, [output])
        self.assertIn("kAlphaTestFrag", output.read_text(encoding="utf-8"))
        self.assertEqual(sum(call[0] == "translator" for call in self.calls), 1)
        self.assertEqual(sum(call[0] == "validator" for call in self.calls), 2)


if __name__ == "__main__":
    unittest.main()
