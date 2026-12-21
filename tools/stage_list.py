#!/usr/bin/env python3
"""The game's courses, read in place from the player's RomFS (SystemData/StageList.szs).

    stage_list.py <romfs dir> [--json | --raw] [--select COURSE | --type TYPE ...]
                             [--season ID ...] [--search TEXT] [--stage-dir DIR ...]
                             [--archives | --archive-paths] [--check-archives] [--check-selectors]
    stage_list.py <romfs dir> --audit [--stage-dir DIR ...] [--check-archive-copies]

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
import re
import struct
import sys
from bisect import bisect_left
from collections import Counter
from pathlib import Path
from string import ascii_lowercase, ascii_uppercase

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "gpu"))
import shader_archives as sa  # noqa: E402  (yaz0, sarc_files)


class Byml:
    """BYML v2/v3 reader: 0xA0 string, 0xC0 array, 0xC1 hash, 0xD0 bool, 0xD1 int, 0xD2 float, 0xD3 uint,
    0xD4/0xD5 64-bit ints, 0xD6 double, 0xFF null."""

    def __init__(self, d: bytes):
        if len(d) < 16:
            raise ValueError("short BYML header")
        if d[:2] == b"YB":
            self.e = "<"
        elif d[:2] == b"BY":
            self.e = ">"
        else:
            raise ValueError("not a BYML file")
        self.d = d
        self.active = set()
        self.nodes = {}
        self.word = struct.Struct(self.e + "I")
        self.scalars = {kind: struct.Struct(self.e + fmt) for kind, fmt in (
            (0xd1, "i"), (0xd2, "f"), (0xd4, "q"), (0xd5, "Q"), (0xd6, "d")
        )}
        keys_off, strs_off, root_off = struct.unpack_from(self.e + "III", d, 4)
        self.keys = self._table(keys_off)
        self.strs = self._table(strs_off)
        if root_off and (root_off >= len(d) or d[root_off] not in (0xC0, 0xC1)):
            raise ValueError("invalid BYML root container")
        self.root = self._node(d[root_off], root_off) if root_off else None

    def _u32(self, o):
        if not 0 <= o <= len(self.d) - 4:
            raise ValueError(f"BYML word outside the file at {o:#x}")
        return self.word.unpack_from(self.d, o)[0]

    def _count(self, off):
        # A container starts with its type byte and a 24-bit count, in the file's byte order.
        w = self._u32(off)
        return w >> 8 if self.e == "<" else w & 0xFFFFFF

    def _table(self, off):
        if not off:
            return []
        if not 16 <= off < len(self.d) or self.d[off] != 0xC2:
            raise ValueError("invalid BYML string table")
        n = self._count(off)
        floor = off + 4 + n * 4
        if floor > len(self.d):
            raise ValueError("BYML string offsets outside the file")
        out = []
        decoded = {}
        for i in range(n):
            s = off + self._u32(off + 4 + i * 4)
            if s not in decoded:
                end = self.d.find(b"\0", s)
                if s < floor or end < 0:
                    raise ValueError("invalid or unterminated BYML string")
                decoded[s] = self.d[s:end].decode("utf-8")
            out.append(decoded[s])
        return out

    def _value(self, t, o):
        v = self._u32(o)
        if t == 0xA0:
            if v >= len(self.strs):
                raise ValueError("BYML value refers to a missing string")
            return self.strs[v]
        if t in (0xC0, 0xC1):
            return self._node(t, v)
        if t == 0xD0:
            return bool(v)
        if t == 0xD1:
            return self.scalars[t].unpack_from(self.d, o)[0]
        if t == 0xD2:
            return self.scalars[t].unpack_from(self.d, o)[0]
        if t == 0xD3:
            return v
        if t in (0xD4, 0xD5, 0xD6):
            if not 16 <= v <= len(self.d) - 8:
                raise ValueError("BYML 64-bit value outside the file")
            return self.scalars[t].unpack_from(self.d, v)[0]
        if t == 0xFF:
            return None
        return f"<type {t:#x}>"

    def _node(self, t, off):
        if not 16 <= off < len(self.d) or self.d[off] != t:
            raise ValueError("invalid BYML container pointer")
        if off in self.nodes:
            return self.nodes[off]
        if off in self.active:
            raise ValueError("cyclic BYML container reference")
        self.active.add(off)
        try:
            node = self._entries(t, off)
            self.nodes[off] = node
            return node
        finally:
            self.active.remove(off)

    def _entries(self, t, off):
        n = self._count(off)
        if t == 0xC0:
            vals = off + 4 + ((n + 3) & ~3)
            if vals + n * 4 > len(self.d):
                raise ValueError("BYML array outside the file")
            return [self._value(self.d[off + 4 + i], vals + i * 4) for i in range(n)]
        if off + 4 + n * 8 > len(self.d):
            raise ValueError("BYML map outside the file")
        out = {}
        for i in range(n):
            e = off + 4 + i * 8
            w = self._u32(e)
            index, ty = (w & 0xFFFFFF, w >> 24) if self.e == "<" else (w >> 8, w & 0xFF)
            if index >= len(self.keys):
                raise ValueError("BYML map refers to a missing key")
            key = self.keys[index]
            if key in out:
                raise ValueError(f"duplicate BYML map key {key!r}")
            out[key] = self._value(ty, e + 4)
        return out


def courses(romfs: str):
    raw = (Path(romfs) / "SystemData" / "StageList.szs").read_bytes()
    d = sa.yaz0(raw) if raw[:4] == b"Yaz0" else raw
    spans = [(o, n) for name, o, n in sa.sarc_files(d, 0, len(d)) if name == "StageList.byml"]
    if not spans:
        raise ValueError("StageList.szs holds no StageList.byml")
    if len(spans) != 1:
        raise ValueError("StageList.szs holds more than one StageList.byml")
    start, size = spans[0]
    return Byml(d[start:start + size]).root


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
ASCII_LOWER = str.maketrans(ascii_uppercase, ascii_lowercase)


def flatten(root, stage_dir, extra_dirs=(), include_paths=False):
    """The courses in the list's order: course id, season, stage id, name, type and the stage's archives."""
    stage_dir = Path(stage_dir)
    seasons = root.get("SeasonList") if isinstance(root, dict) else None
    if not isinstance(seasons, list):
        raise ValueError("StageList.byml has no course list")
    locations = {}
    directories = dict.fromkeys(Path(path).resolve() for path in (stage_dir, *extra_dirs))
    for directory in directories:
        for file in directory.glob("*.szs"):
            if file.is_file():
                locations.setdefault(file.name, []).append(file)
    present = sorted(locations)
    matches = {}
    owners = {}
    out = []
    for season in seasons:
        if not isinstance(season, dict) or not isinstance(season.get("StageList", []), list):
            raise ValueError("StageList.byml has an invalid season")
        for st in season.get("StageList", []):
            if not isinstance(st, dict) or not isinstance(st.get("StageName", ""), str):
                raise ValueError("StageList.byml has an invalid stage")
            name = st.get("StageName", "")
            stage_type = st.get("StageType", "")
            if not isinstance(stage_type, str):
                raise ValueError("StageList.byml has an invalid stage type")
            if name and name not in matches:
                arch = []
                exact = name + ".szs"
                if exact in locations:
                    arch.append(exact)
                for kind in ("Design", "Map", "Sound"):
                    prefix = name + kind
                    index = bisect_left(present, prefix)
                    while index < len(present) and present[index].startswith(prefix):
                        arch.append(present[index])
                        index += 1
                matches[name] = arch
                for archive in arch:
                    # The most specific stage name owns a shared prefix, including its exact archive.
                    if len(name) > len(owners.get(archive, "")):
                        owners[archive] = name
            out.append({
                "course": course_number(st, "CourseId"),
                "season": course_number(season, "SeasonId"),
                "stage": course_number(st, "StageId"),
                "name": name,
                "type": STAGE_TYPES.get(stage_type, stage_type),
            })
    for row in out:
        name = row["name"]
        row["archives"] = [archive for archive in matches.get(name, ()) if owners[archive] == name]
        if include_paths:
            row["archive_paths"] = [str(file) for archive in row["archives"] for file in locations[archive]]
    return out


def course_number(record, key):
    value = record.get(key)
    if value is not None and (type(value) is not int or not -(1 << 31) <= value < (1 << 31)):
        raise ValueError(f"StageList.byml has an invalid {key}")
    return value


def parse_selector(selector):
    selector = selector.strip(" \t\r\n\v\f")
    if not selector or selector.translate(ASCII_LOWER) == "list":
        return None, None
    if re.fullmatch(r"[0-9]{1,6}", selector):
        return "course", int(selector)
    pair = re.fullmatch(r"([0-9]{1,6})-([0-9]{1,6})", selector)
    if pair:
        return "pair", tuple(map(int, pair.groups()))
    return "name", selector


def select_course(rows, selector):
    """Find the first course that TOAD_START_STAGE would use for the selector."""
    field, value = parse_selector(selector)
    if field is None:
        return None
    if field == "course":
        return next((r for r in rows if r["course"] == value), None)
    if field == "pair":
        return next((r for r in rows if (r["season"], r["stage"]) == value), None)
    exact = next((r for r in rows if r["name"] == value), None)
    if exact is not None:
        return exact
    folded = value.translate(ASCII_LOWER)
    return next((r for r in rows if r["name"].translate(ASCII_LOWER) == folded), None)


def season_id(text):
    if re.fullmatch(r"[+-]?[0-9]{1,10}", text) and -(1 << 31) <= (value := int(text)) < (1 << 31):
        return value
    raise argparse.ArgumentTypeError("season ID must be a signed 32-bit decimal number")


def selector_conflicts(rows, selected):
    groups = {}
    for row in rows:
        course, season, stage, name = (row[key] for key in ("course", "season", "stage", "name"))
        keys = []
        if course is not None and 0 <= course <= 999999:
            keys.append(f"course ID {course}")
        if season is not None and stage is not None and 0 <= season <= 999999 and 0 <= stage <= 999999:
            keys.append(f"season-stage {season}-{stage}")
        if parse_selector(name) == ("name", name):
            keys.append(f"stage name {name.translate(ASCII_LOWER)!r}")
        for key in keys:
            groups.setdefault(key, []).append(row)
    chosen = {id(row) for row in selected}
    return {key: matches for key, matches in groups.items()
            if len(matches) > 1 and any(id(row) in chosen for row in matches)}


def archive_copies(rows):
    copies = {}
    for row in rows:
        for path in row["archive_paths"]:
            copies.setdefault(Path(path).name, set()).add(path)
    return {name: sorted(paths) for name, paths in sorted(copies.items()) if len(paths) > 1}


def course_summary(rows):
    seasons = Counter(row["season"] for row in rows)
    types = Counter(row["type"] for row in rows)
    return {
        "courses": len(rows),
        "named_courses": sum(bool(row["name"]) for row in rows),
        "matched_archive_names": len({name for row in rows for name in row["archives"]}),
        "seasons": [{"season": key, "courses": count}
                    for key, count in sorted(seasons.items(), key=lambda item: (item[0] is None, item[0]))],
        "types": [{"type": key, "courses": count} for key, count in sorted(types.items())],
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("romfs")
    output = ap.add_mutually_exclusive_group()
    output.add_argument("--json", action="store_true", help="the rows as JSON")
    output.add_argument("--raw", action="store_true", help="the whole StageList.byml as JSON")
    output.add_argument("--audit", action="store_true", help="emit a JSON report with courses, counts and both course checks")
    filters = ap.add_mutually_exclusive_group()
    filters.add_argument("--select", metavar="COURSE", help="show a course by ID, season-stage or exact name")
    filters.add_argument("--type", action="append", metavar="TYPE", help="show courses of this type (repeatable)")
    ap.add_argument("--season", action="append", type=season_id, metavar="ID", help="show seasons with these IDs")
    ap.add_argument("--search", metavar="TEXT", help="show stage names containing this text, ignoring case")
    ap.add_argument("--stage-dir", action="append", type=Path, metavar="DIR", help="search an additional StageData directory")
    archive_format = ap.add_mutually_exclusive_group()
    archive_format.add_argument("--archives", action="store_true", help="show the matched archive names in the text listing")
    archive_format.add_argument("--archive-paths", action="store_true", help="show each matching file's full path")
    ap.add_argument("--check-archives", action="store_true", help="fail if a selected named course has no matched archives")
    ap.add_argument("--check-selectors", action="store_true", help="fail if a selected course shares an ID or name")
    ap.add_argument("--check-archive-copies", action="store_true", help="fail if a selected archive exists in multiple roots")
    a = ap.parse_args()
    if a.raw and (a.select is not None or a.type or a.season or a.search is not None
                  or a.stage_dir or a.archives or a.archive_paths or a.check_archives or a.check_selectors
                  or a.check_archive_copies):
        ap.error("--raw cannot be combined with course filters or checks")
    if a.search is not None and not a.search.strip():
        ap.error("--search needs a nonempty stage name fragment")
    try:
        root = courses(a.romfs)
        extra_dirs = a.stage_dir or ()
        for folder in extra_dirs:
            if not folder.is_dir():
                raise ValueError(f"no StageData directory at {folder}")
        all_rows = root if a.raw else flatten(root, Path(a.romfs) / "StageData", extra_dirs,
                                             a.archive_paths or a.audit or a.check_archive_copies)
        rows = all_rows
        if a.select is not None:
            match = select_course(rows, a.select)
            if match is None:
                raise ValueError(f"no course matches {a.select!r}")
            rows = [match]
        if a.type:
            kinds = {kind.casefold() for kind in a.type}
            rows = [r for r in rows if r["type"].casefold() in kinds]
        if a.season:
            seasons = set(a.season)
            rows = [r for r in rows if r["season"] in seasons]
        if a.search is not None:
            query = a.search.strip().casefold()
            rows = [r for r in rows if query in r["name"].casefold()]
        if (a.check_archives or a.check_selectors or a.audit or a.check_archive_copies) and not rows:
            raise ValueError("no courses selected to check")
        missing = []
        if a.check_archives or a.audit:
            missing = [r for r in rows if r["name"] and r["type"] != "picture" and not r["archives"]]
            for name in dict.fromkeys(r["name"] for r in missing):
                print(f"stage_list: no matching StageData archives for {name}", file=sys.stderr)
        conflicts = selector_conflicts(all_rows, rows) if a.check_selectors or a.audit else {}
        for key, matches in conflicts.items():
            names = ", ".join(row["name"] or "(unnamed)" for row in matches)
            print(f"stage_list: ambiguous {key} matches {len(matches)} courses ({names})", file=sys.stderr)
        copies = archive_copies(rows) if a.audit or a.check_archive_copies else {}
        if a.check_archive_copies:
            for name, paths in copies.items():
                print(f"stage_list: {name} exists in {len(paths)} archive locations", file=sys.stderr)
        status = int(bool(missing or conflicts or (a.check_archive_copies and copies)))
        if a.audit:
            print(json.dumps({"passed": status == 0, "rows": rows, "summary": course_summary(rows),
                              "missing_archives": missing, "selector_conflicts": conflicts, "archive_copies": copies},
                             indent=1, allow_nan=False))
            return status
        if a.raw or a.json:
            if a.check_archive_copies and not a.archive_paths:
                rows = [{key: value for key, value in row.items() if key != "archive_paths"} for row in rows]
            print(json.dumps(rows, indent=1, allow_nan=False))
            return status
    except (OSError, ValueError, struct.error, RecursionError) as exc:
        ap.exit(1, f"stage_list: {exc}\n")
    if not sys.stdout.isatty():
        sys.stdout.reconfigure(encoding="utf-8")
    for r in rows:
        course, season, stage, kind = (str(r[k]) if r[k] is not None else "?" for k in ("course", "season", "stage", "type"))
        print(f"{course:>4} {season}-{stage:<3} {r['name']:36s} {kind:16s} "
              f"{len(r['archives'])} archives")
        if a.archives or a.archive_paths:
            for archive in r["archive_paths" if a.archive_paths else "archives"]:
                print(f"    {archive}")
    print(f"{len(rows)} courses", file=sys.stderr)
    return status


if __name__ == "__main__":
    sys.exit(main())
