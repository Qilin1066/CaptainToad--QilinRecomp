import contextlib
import io
import multiprocessing
import os
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "gpu"))
import shader_archives as archives


def ended_from_outside(task):
    """shader_bytes, in a worker process that is ended at the third file."""
    if multiprocessing.parent_process() is not None and task[1].endswith("3"):
        os._exit(1)
    return archives.read_file(task[1]), None


def yaz(size, payload):
    return b"Yaz0" + struct.pack(">I", size) + bytes(8) + payload


def sarc(order):
    blob = bytearray(0x48)
    blob[0:4] = b"SARC"
    struct.pack_into(order + "HHII", blob, 4, 0x14, 0xFEFF, len(blob), 0x40)
    blob[0x14:0x18] = b"SFAT"
    struct.pack_into(order + "HH", blob, 0x18, 12, 1)
    struct.pack_into(order + "IIII", blob, 0x20, 0, 0x01000000, 0, 8)
    blob[0x30:0x34] = b"SFNT"
    struct.pack_into(order + "H", blob, 0x34, 8)
    blob[0x38:0x40] = b"entry\0\0\0"
    blob[0x40:] = b"contents"
    return blob


def control(data, offset):
    struct.pack_into("<I", data, offset, archives.CONTROL_MAGIC)
    struct.pack_into("<I", data, offset + 0x6F8, 8)
    struct.pack_into("<II", data, offset + 0x704, 0x100, 0x30)


def code(data, offset):
    struct.pack_into("<I", data, offset, archives.CODE_MAGIC_GRAPHICS)
    struct.pack_into("<I", data, offset + 0x30, 1 << 10)


def bnsh():
    blob = bytearray(0x1000)
    blob[0:8] = b"BNSH\0\0\0\0"
    struct.pack_into("<H", blob, 0x16, 0x20)
    struct.pack_into("<I", blob, 0x1C, len(blob))
    blob[0x20:0x24] = b"grsc"
    struct.pack_into("<IQ", blob, 0x3C, 1, 0x60)
    struct.pack_into("<Q", blob, 0x70, 0xA0)
    struct.pack_into("<Q", blob, 0xA8, 0xE0)
    struct.pack_into("<QQII", blob, 0xE8, 0x100, 0x900, 0x100, archives.CONTROL_MIN)
    control(blob, 0x100)
    code(blob, 0x900)
    return blob


def bahs():
    blob = bytearray(0x1000)
    blob[0:4] = b"BAHS"
    struct.pack_into("<I", blob, 8, len(blob))
    struct.pack_into("<III", blob, 0x14, 0x20, 0x700, 0x900)
    struct.pack_into("<II", blob, 0x20, 0x800, 1)
    struct.pack_into("<8I", blob, 0x28, 0x7F8, 0, 0, 0, 0, 0, archives.CONTROL_MIN, 0x10)
    control(blob, 0x48)
    code(blob, 0x900)
    return blob


class ShaderArchivesTests(unittest.TestCase):
    def test_yaz_overlap_and_truncated_tokens(self):
        self.assertEqual(archives.yaz0(yaz(5, b"\x80A\x20\0")), b"AAAAA")
        self.assertEqual(archives.yaz0(yaz(4, b"\xf0abcd")), b"abcd")
        self.assertEqual(archives.yaz0(yaz(0, b"")), b"")
        for data in (b"Yaz0", yaz(4, b"\xf0ab"), yaz(4, b"\x80a\x10"), yaz(4, b"\x80a\0\0")):
            with self.subTest(data=data), self.assertRaisesRegex(ValueError, "Yaz0"):
                archives.yaz0(data)

    def test_yaz_bulk_literals_and_overlapping_patterns(self):
        self.assertEqual(archives.yaz0(yaz(9, b"\xffabcdefgh\x80i")), b"abcdefghi")
        with self.assertRaisesRegex(ValueError, "truncated"):
            archives.yaz0(yaz(8, b"\xffabcdefg"))
        self.assertEqual(archives.yaz0(yaz(10, b"\xe0ABC\x50\x02")), b"ABCABCABCA")
        self.assertEqual(archives.yaz0(yaz(276, b"\xe0ABC\0\x02\xff")), b"ABC" * 92)

    def test_opaque_member_magic_search_stays_inside_the_payload(self):
        blob = bytearray(16)
        struct.pack_into("<I", blob, 8, archives.CONTROL_MAGIC)
        self.assertIsNone(archives.open_blob(blob, 0, 8, "member"))
        self.assertEqual(archives.open_blob(blob, 0, 12, "member").kind, "BLOB")

    def test_yaz_bad_references_and_impossible_size(self):
        for data, message in ((yaz(3, b"\0\x10\0"), "precedes"),
                              (yaz(4, b"\x80A\x40\0"), "exceeds declared"),
                              (yaz(0xFFFFFFFF, b"\x80A"), "exceeds what")):
            with self.subTest(message=message), self.assertRaisesRegex(ValueError, message):
                archives.yaz0(data)

    def test_sarc_byte_order_and_payload_boundaries(self):
        for order in ("<", ">"):
            blob = sarc(order)
            self.assertEqual(archives.sarc_files(blob, 0, len(blob)), [("entry", 0x40, 8)])
            with self.assertRaisesRegex(ValueError, "header"):
                archives.sarc_files(blob, 0, len(blob) - 1)
            struct.pack_into(order + "II", blob, 0x28, 7, 4)
            with self.assertRaisesRegex(ValueError, "member outside"):
                archives.sarc_files(blob, 0, len(blob))
            struct.pack_into(order + "II", blob, 0x28, 4, 9)
            with self.assertRaisesRegex(ValueError, "member outside"):
                archives.sarc_files(blob, 0, len(blob))

    def test_sarc_rejects_name_and_node_table_overruns(self):
        for offset, fmt, val, message in ((0x1A, "H", 2, "node table"),
                                          (0x24, "I", 0x01000002, "name outside"),
                                          (0x38, "Q", 0x4141414141414141, "unterminated")):
            blob = sarc("<")
            struct.pack_into("<" + fmt, blob, offset, val)
            with self.assertRaisesRegex(ValueError, message):
                archives.sarc_files(blob, 0, len(blob))

    def test_nested_bnsh_never_reaches_adjacent_file_bytes(self):
        blob = bnsh()
        valid = archives.parse_bnsh(blob, 0, "pack")
        self.assertEqual(len(valid.stages), 1)
        self.assertFalse(valid.stages[0].problems)
        adjacent = blob + bytearray(0x1000)
        with self.assertRaisesRegex(ValueError, "size outside"):
            archives.parse_bnsh(adjacent, 0, "pack", len(blob) - 1)
        for offset, val in ((0x40, 0xFF0), (0x70, 0xFF0), (0xA8, 0xFF0), (0xE8, 0xFF0), (0xF0, 0xFF0)):
            broken = bytearray(adjacent)
            struct.pack_into("<Q", broken, offset, val)
            with self.subTest(offset=offset), self.assertRaisesRegex(ValueError, "BNSH data outside"):
                archives.parse_bnsh(broken, 0, "pack", len(blob))

    def test_bahs_padding_record_count_and_payload_boundaries(self):
        blob = bahs()
        valid = archives.parse_bahs(blob, 0, "pack")
        self.assertEqual(len(valid.stages), 1)
        self.assertFalse(valid.stages[0].problems)
        for offset, val, message in ((0x24, 1000, "record count"),
                                      (0x28, 0, "record outside"),
                                      (0x44, 0x1000, "control data"),
                                      (0x38, 0x700, "shader code")):
            broken = bytearray(blob)
            struct.pack_into("<I", broken, offset, val)
            with self.subTest(offset=offset), self.assertRaisesRegex(ValueError, message):
                archives.parse_bahs(broken, 0, "pack")
        blob[0x20:0x900] = bytes(0x8E0)
        with self.assertRaisesRegex(ValueError, "missing BAHS record table"):
            archives.parse_bahs(blob, 0, "pack")

    def test_nvn_detection_requires_both_full_controls_and_headers(self):
        blob = bytearray(0x1300)
        struct.pack_into("<4I", blob, 0, 0x10, 0x800, 0x1100, 0x1200)
        control(blob, 0x10)
        control(blob, 0x800)
        code(blob, 0x1100)
        code(blob, 0x1200)
        self.assertTrue(archives.is_nvn_raw(blob, 0, len(blob)))
        self.assertFalse(archives.is_nvn_raw(blob, 0, 0x1233))
        self.assertFalse(archives.is_nvn_raw(blob, 0, len(blob) + 1))

    def test_shader_scan_order_is_independent_of_creation_order(self):
        with tempfile.TemporaryDirectory() as root:
            for directory in ("SystemData/z", "LayoutData/z", "LayoutData/a"):
                target = Path(root, directory)
                target.mkdir(parents=True, exist_ok=True)
                (target / "program.bin").touch()
            names = [name for name, _ in archives.game_files(root, None)]
            self.assertEqual(names, ["LayoutData/a/program.bin", "LayoutData/z/program.bin", "SystemData/z/program.bin"])
            self.assertEqual(names, [name for name, _ in archives.game_files(root, None, True)])

    def test_a_worker_ended_from_outside_costs_no_file(self):
        with tempfile.TemporaryDirectory() as root:
            paths = []
            for k in range(8):
                path = Path(root, f"file{k}")
                path.write_bytes(bytes([k]) * (2 << 20))
                paths.append(("romfs", f"name{k}", str(path)))
            said = io.StringIO()
            with patch.object(archives, "shader_bytes", ended_from_outside), contextlib.redirect_stdout(said):
                found = [(name, data[:1], error) for name, data, error in archives.loaded_files(paths)]
            self.assertEqual(found, [(f"name{k}", bytes([k]), None) for k in range(8)])
            if (os.cpu_count() or 1) > 1:
                self.assertIn("ended from outside", said.getvalue())


if __name__ == "__main__":
    unittest.main()
