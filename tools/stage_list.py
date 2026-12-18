#!/usr/bin/env python3
"""The game's courses, read in place from the player's RomFS (SystemData/StageList.szs).

    stage_list.py <romfs dir> [--json]

Prints one line per course: course id, season (book), stage number in it, stage name and the archives of that stage
present in StageData. The names are what TOAD_START_STAGE takes (docs/testing.md). Nothing is copied: the list is
read from the player's own files each time.

StageList.szs is a Yaz0-compressed SARC holding StageList.byml (BYML version 2, little endian). The game builds its
StageListHolder from it (StageInfoFunction::createSeasonInfoList); the runtime's start-stage hook reads the same
list from the game's memory, so the two agree.
"""
from __future__ import annotations

import argparse
import json
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "gpu"))
import shader_archives as sa  # noqa: E402  (yaz0, sarc_files)


class Byml:
    """BYML v2/v3 reader: 0xA0 string, 0xC0 array, 0xC1 hash, 0xD0 bool, 0xD1 int, 0xD2 float, 0xD3 uint,
    0xD4/0xD5 64-bit ints, 0xD6 double, 0xFF null."""

    def __init__(self, d: bytes):
        if d[:2] == b"YB":
            self.e = "<"
        elif d[:2] == b"BY":
            self.e = ">"
        else:
            raise ValueError("not a BYML file")
        self.d = d
        keys_off, strs_off, root_off = struct.unpack_from(self.e + "III", d, 4)
        self.keys = self._table(keys_off)
        self.strs = self._table(strs_off)
        self.root = self._node(d[root_off], root_off) if root_off else None

    def _u32(self, o):
        return struct.unpack_from(self.e + "I", self.d, o)[0]

    def _count(self, off):
        # A container starts with its type byte and a 24-bit count, in the file's byte order.
        w = self._u32(off)
        return w >> 8 if self.e == "<" else w & 0xFFFFFF

    def _table(self, off):
        if not off:
            return []
        n = self._count(off)
        out = []
        for i in range(n):
            s = off + self._u32(off + 4 + i * 4)
            out.append(self.d[s:self.d.index(b"\0", s)].decode("utf-8", "replace"))
        return out

    def _value(self, t, o):
        v = self._u32(o)
        if t == 0xA0:
            return self.strs[v]
        if t in (0xC0, 0xC1):
            return self._node(t, v)
        if t == 0xD0:
            return bool(v)
        if t == 0xD1:
            return struct.unpack_from(self.e + "i", self.d, o)[0]
        if t == 0xD2:
            return struct.unpack_from(self.e + "f", self.d, o)[0]
        if t == 0xD3:
            return v
        if t in (0xD4, 0xD5, 0xD6):
            fmt = {0xD4: "q", 0xD5: "Q", 0xD6: "d"}[t]
            return struct.unpack_from(self.e + fmt, self.d, v)[0]
        if t == 0xFF:
            return None
        return f"<type {t:#x}>"

    def _node(self, t, off):
        n = self._count(off)
        if t == 0xC0:
            types = self.d[off + 4:off + 4 + n]
            vals = off + 4 + ((n + 3) & ~3)
            return [self._value(types[i], vals + i * 4) for i in range(n)]
        if t == 0xC1:
            out = {}
            for i in range(n):
                e = off + 4 + i * 8
                w = self._u32(e)
                key = self.keys[w & 0xFFFFFF] if self.e == "<" else self.keys[w >> 8]
                ty = (w >> 24) if self.e == "<" else (w & 0xFF)
                out[key] = self._value(ty, e + 4)
            return out
        return self._value(t, off)


def courses(romfs: str):
    raw = open(os.path.join(romfs, "SystemData", "StageList.szs"), "rb").read()
    d = sa.yaz0(raw) if raw[:4] == b"Yaz0" else raw
    files = {name: d[o:o + n] for name, o, n in sa.sarc_files(d, 0, len(d))}
    byml = files.get("StageList.byml")
    if byml is None:
        raise SystemExit("StageList.szs holds no StageList.byml")
    return Byml(byml).root


# StageType, as the list spells it, in English (GameDataFunction::isStageNormal, isStagePicture, ...).
STAGE_TYPES = {
    "\u30d7\u30ed\u30ed\u30fc\u30b0": "prologue",
    "\u633f\u7d75": "picture",
    "\u633f\u7d75\u30c7\u30e2": "picture-demo",
    "\u901a\u5e38": "normal",
    "\u30dc\u30fc\u30ca\u30b9": "bonus",
    "\u30df\u30cb\u30b2\u30fc\u30e0": "minigame",
    "\u30c8\u30ea\u30c3\u30af\u30a2\u30fc\u30c8": "trick-art",
    "\u7279\u6b8a(3D\u30ef\u30fc\u30eb\u30c9)": "special-3dworld",
    "\u7279\u6b8a(\u30c1\u30a7\u30ea\u30fc)": "special-cherry",
    "\u7279\u6b8a(\u30de\u30cd\u30c3\u30af)": "special-maneck",
    "\u7279\u6b8a(\u30d7\u30ed\u30ed\u30fc\u30b0)": "special-prologue",
    "\u7279\u6b8a(\u30dc\u30fc\u30ca\u30b9)": "special-bonus",
    "\u7279\u6b8a(\u305d\u306e\u4ed6)": "special-other",
    "Labyrinth": "labyrinth",
}


def flatten(root, stage_dir):
    """The courses in the list's order: course id, season, stage id, name, type and the stage's archives."""
    present = set(os.listdir(stage_dir)) if os.path.isdir(stage_dir) else set()
    out = []
    for season in root.get("SeasonList", []):
        for st in season.get("StageList", []):
            name = st.get("StageName", "")
            arch = sorted(f for f in present if f == name + ".szs" or any(
                f.startswith(name + part) for part in ("Map", "Design", "Sound")))
            out.append({
                "course": st.get("CourseId"),
                "season": season.get("SeasonId"),
                "stage": st.get("StageId"),
                "name": name,
                "type": STAGE_TYPES.get(st.get("StageType", ""), st.get("StageType", "")),
                "archives": arch,
            })
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("romfs")
    ap.add_argument("--json", action="store_true", help="the rows as JSON")
    ap.add_argument("--raw", action="store_true", help="the whole StageList.byml as JSON")
    a = ap.parse_args()
    root = courses(a.romfs)
    if a.raw:
        json.dump(root, sys.stdout, indent=1)
        return
    rows = flatten(root, os.path.join(a.romfs, "StageData"))
    if a.json:
        json.dump(rows, sys.stdout, indent=1)
        return
    for r in rows:
        print(f"{r['course']:4} {r['season']}-{r['stage']:<3} {r['name']:36s} {r['type']:16s} "
              f"{len(r['archives'])} archives")
    print(f"{len(rows)} courses", file=sys.stderr)


if __name__ == "__main__":
    main()
