#!/usr/bin/env python3
"""The course listing tool on synthetic BYML and archive names."""

import contextlib
import io
import json
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))
import stage_list  # noqa: E402


def array(order, kinds, *values):
    endian = "<" if order == "little" else ">"
    header = (b"YB" if order == "little" else b"BY") + struct.pack(endian + "HIII", 2, 0, 0, 16)
    root = b"\xc0" + len(kinds).to_bytes(3, order) + bytes(kinds) + bytes(-len(kinds) % 4)
    return header + root + struct.pack(endian + "I" * len(values), *values)


class StageListTest(unittest.TestCase):
    def test_both_byte_orders_and_types(self):
        for order in ("little", "big"):
            with self.subTest(order=order):
                data = array(order, [0xd1, 0xd3, 0xff], 0xfffffffe, 9, 0)
                self.assertEqual(stage_list.Byml(data).root, [-2, 9, None])
                with self.assertRaisesRegex(ValueError, "array outside the file"):
                    stage_list.Byml(data[:-1])

    def test_course_list_map_and_key_table(self):
        for order in ("little", "big"):
            with self.subTest(order=order):
                endian = "<" if order == "little" else ">"
                keys = b"\xc2" + (1).to_bytes(3, order) + struct.pack(endian + "I", 8) + b"SeasonList\0\0"
                offset = 16 + len(keys)
                header = (b"YB" if order == "little" else b"BY") + struct.pack(endian + "HIII", 2, 16, 0, offset)
                entry = 0xc0 << 24 if order == "little" else 0xc0
                root = b"\xc1" + (1).to_bytes(3, order) + struct.pack(endian + "II", entry, offset + 12)
                data = header + keys + root + b"\xc0\x00\x00\x00"
                self.assertEqual(stage_list.Byml(data).root, {"SeasonList": []})
                self.assertEqual(stage_list.flatten(stage_list.Byml(data).root, "unused"), [])
                invalid = bytearray(data)
                struct.pack_into(endian + "I", invalid, offset + 4, entry | (1 if order == "little" else 1 << 8))
                with self.assertRaisesRegex(ValueError, "missing key"):
                    stage_list.Byml(invalid)
                invalid[16] = 0xc0
                with self.assertRaisesRegex(ValueError, "invalid BYML string table"):
                    stage_list.Byml(invalid)
                plain = 0xd3 << 24 if order == "little" else 0xd3
                duplicate = header + keys + b"\xc1" + (2).to_bytes(3, order) + struct.pack(endian + "IIII", plain, 1, plain, 2)
                with self.assertRaisesRegex(ValueError, "duplicate BYML map key"):
                    stage_list.Byml(duplicate)

    def test_invalid_references_are_reported(self):
        with self.assertRaisesRegex(ValueError, "cyclic"):
            stage_list.Byml(array("little", [0xc0], 16))
        with self.assertRaisesRegex(ValueError, "missing string"):
            stage_list.Byml(array("little", [0xa0], 0))
        with self.assertRaisesRegex(ValueError, "64-bit value"):
            stage_list.Byml(array("little", [0xd4], 0xffff))
        with self.assertRaisesRegex(ValueError, "short BYML header"):
            stage_list.Byml(b"YB")

    def test_shared_branch_decoded_once(self):
        root = array("little", [0xc0, 0xc0], 32, 32) + b"\xc0\x00\x00\x00"
        data = stage_list.Byml(root).root
        self.assertEqual(data, [[], []])
        self.assertIs(data[0], data[1])

    def test_stage_archives_are_files(self):
        with tempfile.TemporaryDirectory() as tmp:
            stages = Path(tmp)
            for name in ("Fixture.szs", "FixtureMap.szs", "FixtureMapVariant.szs", "FixtureSound.txt",
                         "FixtureOther.szs", "Other.szs", "A.szs"):
                (stages / name).touch()
            (stages / "FixtureDesign.szs").mkdir()
            root = {"SeasonList": [{"SeasonId": 1, "StageList": [
                {"StageId": 2, "StageName": "Fixture"}, {"StageId": 3, "StageName": "Fixture"}
            ]}]}
            rows = stage_list.flatten(root, stages)
            self.assertEqual(rows[0]["archives"], ["Fixture.szs", "FixtureMap.szs", "FixtureMapVariant.szs"])
            self.assertIsNone(rows[0]["course"])
            self.assertEqual(rows[1]["archives"], rows[0]["archives"])
            self.assertIsNot(rows[1]["archives"], rows[0]["archives"])
        with self.assertRaisesRegex(ValueError, "course list"):
            stage_list.flatten([], "unused")

    def test_course_selector_matches_runtime_order(self):
        rows = [
            {"course": 7, "season": 1, "stage": 2, "name": "Fixture"},
            {"course": 8, "season": 2, "stage": 2, "name": "fixture"},
            {"course": 9, "season": 2, "stage": 3, "name": "Fixture"},
        ]
        for selector, index in (("007", 0), ("2-02", 1), (" 9\t", 2), ("fixture", 1), ("FIXTURE", 0)):
            with self.subTest(selector=selector):
                self.assertIs(stage_list.select_course(rows, selector), rows[index])
        self.assertIsNone(stage_list.select_course(rows, "4-12"))
        self.assertIsNone(stage_list.select_course(rows, "LIST"))

    def test_archive_ownership_favors_the_specific_stage(self):
        with tempfile.TemporaryDirectory() as tmp:
            stages = Path(tmp)
            for name in ("FixtureMap.szs", "FixtureMapDesign.szs", "FixtureMapOld.szs", "FixtureSound.szs"):
                (stages / name).touch()
            root = {"SeasonList": [{"StageList": [
                {"StageName": "Fixture"}, {"StageName": "FixtureMap"},
            ]}]}
            rows = stage_list.flatten(root, stages)
            self.assertEqual(rows[0]["archives"], ["FixtureMapOld.szs", "FixtureSound.szs"])
            self.assertEqual(rows[1]["archives"], ["FixtureMap.szs", "FixtureMapDesign.szs"])

    def test_course_numbers_are_integers(self):
        for field, value in (("CourseId", True), ("StageId", "3"), ("CourseId", 1 << 31)):
            with self.subTest(field=field, value=value):
                root = {"SeasonList": [{"StageList": [{field: value}]}]}
                with self.assertRaisesRegex(ValueError, f"invalid {field}"):
                    stage_list.flatten(root, "unused")

    def test_filtered_json_output(self):
        root = {"SeasonList": [{"SeasonId": 3, "StageList": [
            {"CourseId": 2, "StageId": 4, "StageName": "FixtureA", "StageType": "normal"},
            {"CourseId": 7, "StageId": 6, "StageName": "FixtureB", "StageType": "different"},
            {"CourseId": 9, "StageId": 8, "StageName": "FixtureC", "StageType": "bonus"},
        ]}]}
        with patch.object(stage_list, "courses", return_value=root):
            for flags, expected in ((["--type", "NORMAL", "--type", "bonus"], [2, 9]), (["--select", "3-6"], [7])):
                with self.subTest(flags=flags):
                    out = io.StringIO()
                    with patch.object(sys, "argv", ["stage_list.py", "unused", "--json", *flags]), contextlib.redirect_stdout(out):
                        stage_list.main()
                    self.assertEqual([row["course"] for row in json.loads(out.getvalue())], expected)
            with patch.object(sys, "argv", ["stage_list.py", "unused", "--select", "999"]), contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as failed:
                    stage_list.main()
                self.assertEqual(failed.exception.code, 1)

    def test_archive_check_reports_missing_selected_stages(self):
        root = {"SeasonList": [{"SeasonId": 1, "StageList": [
            {"CourseId": 1, "StageName": "Present", "StageType": "normal"},
            {"CourseId": 2, "StageName": "Absent", "StageType": "normal"},
            {"CourseId": 3, "StageName": "Page", "StageType": "picture"},
        ]}]}
        with tempfile.TemporaryDirectory() as tmp, patch.object(stage_list, "courses", return_value=root):
            stages = Path(tmp) / "StageData"
            stages.mkdir()
            (stages / "PresentMap.szs").touch()
            base = ["stage_list.py", tmp, "--check-archives"]
            with (patch.object(sys, "argv", base + ["--json"]), contextlib.redirect_stdout(io.StringIO()) as out,
                  contextlib.redirect_stderr(io.StringIO()) as err):
                status = stage_list.main()
            self.assertEqual(status, 1)
            self.assertEqual(len(json.loads(out.getvalue())), 3)
            self.assertIn("for Absent", err.getvalue())
            self.assertNotIn("for Page", err.getvalue())
            with (patch.object(sys, "argv", base + ["--select", "1", "--archives"]),
                  contextlib.redirect_stdout(io.TextIOWrapper(io.BytesIO(), encoding="utf-8")) as text,
                  contextlib.redirect_stderr(io.StringIO())):
                self.assertEqual(stage_list.main(), 0)
                text.flush()
                self.assertIn(b"PresentMap.szs", text.buffer.getvalue())

    def test_season_and_unicode_name_filters_are_composable(self):
        root = {"SeasonList": [
            {"SeasonId": 1, "StageList": [{"CourseId": 1, "StageName": "Stra\u00dfe", "StageType": "normal"}]},
            {"SeasonId": 2, "StageList": [
                {"CourseId": 2, "StageName": "Stra\u00dfe Alt", "StageType": "normal"},
                {"CourseId": 3, "StageName": "Stra\u00dfe Bonus", "StageType": "bonus"},
            ]},
            {"SeasonId": 3, "StageList": [{"CourseId": 4, "StageName": "Other", "StageType": "normal"}]},
        ]}
        flags = ["--season", "2", "--season", "+3", "--search", " STRASSE ", "--type", "normal"]
        with (patch.object(stage_list, "courses", return_value=root),
              patch.object(sys, "argv", ["stage_list.py", "unused", "--json", *flags]),
              contextlib.redirect_stdout(io.StringIO()) as out):
            self.assertEqual(stage_list.main(), 0)
        self.assertEqual([row["course"] for row in json.loads(out.getvalue())], [2])
        for text in ("1.5", "2147483648", "1_2"):
            with self.subTest(text=text), self.assertRaisesRegex(stage_list.argparse.ArgumentTypeError, "decimal number"):
                stage_list.season_id(text)

    def test_selector_audit_includes_matches_outside_filters(self):
        root = {"SeasonList": [
            {"SeasonId": 1, "StageList": [{"CourseId": 7, "StageId": 2, "StageName": "Fixture"}]},
            {"SeasonId": 2, "StageList": [{"CourseId": 7, "StageId": 2, "StageName": "fixture"}]},
            {"SeasonId": 1, "StageList": [{"CourseId": 8, "StageId": 2, "StageName": "Another"}]},
            {"SeasonId": 3, "StageList": [{"CourseId": 9, "StageId": 3, "StageName": "Unique"}]},
        ]}
        base = ["stage_list.py", "unused", "--json", "--check-selectors", "--season"]
        with patch.object(stage_list, "courses", return_value=root):
            with (patch.object(sys, "argv", base + ["1"]), contextlib.redirect_stdout(io.StringIO()) as out,
                  contextlib.redirect_stderr(io.StringIO()) as err):
                self.assertEqual(stage_list.main(), 1)
                self.assertEqual([row["course"] for row in json.loads(out.getvalue())], [7, 8])
                report = err.getvalue()
                self.assertIn("ambiguous course ID 7", report)
                self.assertIn("ambiguous season-stage 1-2", report)
                self.assertIn("ambiguous stage name 'fixture'", report)
            with (patch.object(sys, "argv", base + ["3"]), contextlib.redirect_stdout(io.StringIO()),
                  contextlib.redirect_stderr(io.StringIO()) as err):
                self.assertEqual(stage_list.main(), 0)
                self.assertEqual(err.getvalue(), "")

    def test_extra_archive_roots_report_provenance_and_avoid_duplicate_counts(self):
        root = {"SeasonList": [{"StageList": [{"StageName": "Fixture", "StageType": "normal"}]}]}
        with tempfile.TemporaryDirectory() as tmp, patch.object(stage_list, "courses", return_value=root):
            base = Path(tmp).resolve() / "StageData"
            addon = base.parent / "Add-on StageData"
            base.mkdir()
            addon.mkdir()
            for file in (base / "Fixture.szs", addon / "Fixture.szs", addon / "FixtureMap.szs"):
                file.touch()
            command = ["stage_list.py", tmp, "--json", "--archive-paths", "--check-archives", "--stage-dir"]
            with (patch.object(sys, "argv", command + [str(addon), "--stage-dir", str(base)]),
                  contextlib.redirect_stdout(io.StringIO()) as out):
                self.assertEqual(stage_list.main(), 0)
            row, = json.loads(out.getvalue())
            self.assertEqual(row["archives"], ["Fixture.szs", "FixtureMap.szs"])
            self.assertEqual(row["archive_paths"], [str(base / "Fixture.szs"), str(addon / "Fixture.szs"),
                                                     str(addon / "FixtureMap.szs")])
            with (patch.object(sys, "argv", command + [str(addon / "missing")]),
                  contextlib.redirect_stderr(io.StringIO()) as err, self.assertRaises(SystemExit) as failed):
                stage_list.main()
            self.assertEqual(failed.exception.code, 1)
            self.assertIn("no StageData directory", err.getvalue())

    def test_audit_counts_and_archive_conflicts(self):
        root = {"SeasonList": [
            {"SeasonId": 2, "StageList": [{"CourseId": 7, "StageName": "Fixture", "StageType": "normal"}]},
            {"StageList": [{"CourseId": 7, "StageName": "Missing", "StageType": "bonus"}]},
        ]}
        with tempfile.TemporaryDirectory() as tmp, patch.object(stage_list, "courses", return_value=root):
            base = Path(tmp).resolve() / "StageData"
            addon = base.parent / "add-on"
            base.mkdir()
            addon.mkdir()
            for folder in (base, addon):
                (folder / "FixtureMap.szs").touch()
            args = ["stage_list.py", tmp, "--stage-dir", str(addon)]
            with (patch.object(sys, "argv", args + ["--audit"]), contextlib.redirect_stdout(io.StringIO()) as out,
                  contextlib.redirect_stderr(io.StringIO())):
                self.assertEqual(stage_list.main(), 1)
            report = json.loads(out.getvalue())
            self.assertFalse(report["passed"])
            self.assertEqual(report["summary"], {
                "courses": 2, "named_courses": 2, "matched_archive_names": 1,
                "seasons": [{"season": 2, "courses": 1}, {"season": None, "courses": 1}],
                "types": [{"type": "bonus", "courses": 1}, {"type": "normal", "courses": 1}],
            })
            self.assertEqual([row["name"] for row in report["missing_archives"]], ["Missing"])
            self.assertEqual([row["name"] for row in report["selector_conflicts"]["course ID 7"]],
                             ["Fixture", "Missing"])
            self.assertCountEqual(report["archive_copies"]["FixtureMap.szs"],
                                  [str(directory / "FixtureMap.szs") for directory in (base, addon)])
            flags = ["--json", "--search", "Fixture", "--check-archive-copies"]
            with (patch.object(sys, "argv", args + flags), contextlib.redirect_stdout(io.StringIO()) as out,
                  contextlib.redirect_stderr(io.StringIO()) as err):
                self.assertEqual(stage_list.main(), 1)
            self.assertNotIn("archive_paths", json.loads(out.getvalue())[0])
            self.assertIn("FixtureMap.szs exists in 2 archive locations", err.getvalue())
            (addon / "FixtureMap.szs").unlink()
            with (patch.object(sys, "argv", args + flags), contextlib.redirect_stdout(io.StringIO()),
                  contextlib.redirect_stderr(io.StringIO())):
                self.assertEqual(stage_list.main(), 0)

if __name__ == "__main__":
    unittest.main()
