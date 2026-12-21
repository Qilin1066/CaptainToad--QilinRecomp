#!/usr/bin/env python3
"""Exercise the content check with synthetic files and a temporary Git index."""

import shutil
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))
import check_content as check  # noqa: E402


class ContentCheckTest(unittest.TestCase):
    def test_index_is_independent_of_working_tree(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            subprocess.run(["git", "init", "--quiet", str(root)], check=True)
            nested = root / "files"
            nested.mkdir()
            file = nested / "fixture.txt"
            file.write_text(check.GENERATED_MARKER, encoding="utf-8")
            subprocess.run(["git", "-C", str(root), "add", "--", "files/fixture.txt"], check=True)
            file.write_text("ordinary text", encoding="utf-8")
            result = subprocess.run([sys.executable, str(TOOLS / "check_content.py"), "--staged"],
                                    cwd=nested, capture_output=True, text=True)
            self.assertEqual(result.returncode, 1, result.stderr)
            self.assertIn("generated from game code", result.stdout)
            self.assertNotIn(check.GENERATED_MARKER, result.stdout)
            self.assertEqual(check.problems_for(file), [])
            file.unlink()
            self.assertEqual(check.staged_problems(Path("files/fixture.txt"), root), ["generated from game code"])

    def test_preamble_and_byte_order_marks(self):
        fixture = "example_key = " + "0" * 32
        for encoding in ("utf-8-sig", "utf-16"):
            with self.subTest(encoding=encoding):
                self.assertEqual(check.content_problems(fixture.encode(encoding)),
                                 ["contains a key in prod.keys format"])
        self.assertEqual(check.content_problems(("# comment\n" + fixture).encode("utf-8")),
                         ["contains a key in prod.keys format"])

    def test_stream_large_work_files(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(check, "MAX_BYTES", 128):
            file = Path(tmp) / "fixture.txt"
            file.write_bytes(b" " * 120 + check.GENERATED_MARKER.encode() + b" " * 200)
            self.assertEqual(check.problems_for(file, allow_large=True), ["generated from game code"])
            self.assertIn("over the", check.problems_for(file)[0])

    def test_batched_index_keeps_path_and_blob_checks_separate(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(check, "MAX_BYTES", 64):
            root = Path(tmp)
            subprocess.run(["git", "init", "--quiet", str(root)], check=True)
            for i in range(12):
                (root / f"entry {i}.txt").write_text(str(i).ljust(50), encoding="utf-8")
            (root / "too-large.txt").write_bytes(b" " * 65)
            for name in ("same.txt", "same.szs"):
                (root / name).write_bytes(check.GENERATED_MARKER.encode())
            (root / "empty.txt").touch()
            subprocess.run(["git", "add", "--", "."], cwd=root, check=True)
            paths = check.list_files(True, root)
            results = {path.as_posix(): problems for path, problems in check.staged_results(paths, root).items()}
            self.assertEqual(results["empty.txt"], [])
            self.assertEqual(results["entry 11.txt"], [])
            self.assertIn("over the", results["too-large.txt"][0])
            self.assertEqual(results["same.txt"], ["generated from game code"])
            self.assertEqual(results["same.szs"], ["blocked file type .szs", "generated from game code"])

    def test_index_names_differing_only_by_case(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            subprocess.run(["git", "init", "--quiet", str(root)], check=True)
            plain = check.git_output(["hash-object", "-w", "--stdin"], root, b"ordinary").strip()
            marked = check.git_output(["hash-object", "-w", "--stdin"], root, check.GENERATED_MARKER.encode()).strip()
            entries = b"100644 %s\tCase.txt\n100644 %s\tcase.txt\n" % (plain, marked)
            check.git_output(["-c", "core.ignorecase=false", "update-index", "--index-info"], root, entries)
            paths = check.list_files(True, root)
            results = {path.as_posix(): problems for path, problems in check.staged_results(paths, root).items()}
            self.assertEqual(results, {"Case.txt": [], "case.txt": ["generated from game code"]})

    def test_revision_inspection_is_independent_of_worktree_and_index(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            subprocess.run(["git", "init", "--quiet", str(root)], check=True)
            (root / "docs").mkdir()
            marker = root / "docs" / "fixture.txt"
            marker.write_text(check.GENERATED_MARKER, encoding="utf-8")
            (root / "outside.txt").write_text(check.GENERATED_MARKER, encoding="utf-8")
            (root / "docs" / "a clean file.txt").write_text("clean", encoding="utf-8")
            subprocess.run(["git", "add", "--", "."], cwd=root, check=True)
            subprocess.run(["git", "-c", "user.name=Test", "-c", "user.email=test@example.invalid",
                            "commit", "--no-gpg-sign", "--quiet", "-m", "Synthetic fixture"], cwd=root, check=True)
            marker.write_text("replacement text", encoding="utf-8")
            subprocess.run(["git", "add", "--", "docs/fixture.txt"], cwd=root, check=True)
            args = [sys.executable, str(TOOLS / "check_content.py"), "--json", "--path", "docs"]
            staged = subprocess.run([*args, "--staged"], cwd=root, capture_output=True, text=True)
            self.assertEqual(staged.returncode, 0, staged.stderr)
            self.assertEqual(json.loads(staged.stdout)["checked_files"], 1)
            revision = subprocess.run([*args, "--revision", "HEAD"], cwd=root / "docs", capture_output=True, text=True)
            self.assertEqual(revision.returncode, 1, revision.stderr)
            report = json.loads(revision.stdout)
            self.assertEqual(report, {"passed": False, "source": "revision", "revision": "HEAD", "checked_files": 2,
                                      "violations": [{"path": "docs/fixture.txt", "problems": ["generated from game code"]}]})
            self.assertNotIn(check.GENERATED_MARKER, revision.stdout)
            missing = subprocess.run([*args, "--revision", "HEAD", "--path", "absent"], cwd=root,
                                     capture_output=True, text=True)
            self.assertEqual(missing.returncode, 1)
            self.assertIn("no files", json.loads(missing.stdout)["error"])

    def test_repo_relative_path_filters(self):
        files = [Path("docs"), Path("docs-elsewhere/file.txt"), Path("source.txt")]
        self.assertEqual(check.select_paths(files, ["docs", "docs"]), [Path("docs")])
        for path in ("../outside", "", "/absolute", "nested\\file"):
            with self.subTest(path=path), self.assertRaisesRegex(ValueError, "repo-relative"):
                check.select_paths(files, [path])


if __name__ == "__main__":
    if shutil.which("git") is None:
        sys.exit(77)
    unittest.main()
