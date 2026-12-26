#!/usr/bin/env python3
"""Refuses calls in the app's classes that are newer than its oldest Android.

The Java compiler knows only the newest SDK (compileSdk): a method that came
later than minSdk compiles, and ends the app with a NoSuchMethodError on the
older phone.

    check-java-api.py --sdk <platform folder> --min <level> <folder of .class files>

Calls that the app makes only behind a question for Build.VERSION.SDK_INT are
named in GUARDED, with the level they need.
"""
import argparse
import struct
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

# class.method -> the level the app asks for before calling it.
GUARDED: dict[str, int] = {}


def references(data: bytes) -> tuple[str, str, list[tuple[str, str, str]]]:
    """(the class, its parent, [(class, member, descriptor)...]) of a class file."""
    if len(data) < 10 or data[:4] != b"\xca\xfe\xba\xbe":
        raise ValueError("not a class file")
    count = struct.unpack_from(">H", data, 8)[0]
    pool: list = [None] * count
    at, index = 10, 1
    while index < count:
        tag = data[at]
        if tag == 1:
            size = struct.unpack_from(">H", data, at + 1)[0]
            pool[index] = data[at + 3:at + 3 + size].decode("utf-8", "replace")
            at += 3 + size
        elif tag in (3, 4, 9, 10, 11, 12, 17, 18):
            pool[index] = (tag, *struct.unpack_from(">HH", data, at + 1))
            at += 5
        elif tag in (5, 6):
            at += 9
            index += 1  # (a long or a double takes two places)
        elif tag in (7, 8, 16, 19, 20):
            pool[index] = (tag, struct.unpack_from(">H", data, at + 1)[0])
            at += 3
        elif tag == 15:
            at += 4
        else:
            raise ValueError(f"unknown constant {tag}")
        index += 1
    own, parent = struct.unpack_from(">HH", data, at + 2)

    def name(i: int) -> str:
        return pool[pool[i][1]] if i else ""

    found = []
    for entry in pool:
        if isinstance(entry, tuple) and entry[0] in (9, 10, 11):
            member = pool[entry[2]]
            found.append((name(entry[1]), pool[member[1]], pool[member[2]]))
        elif isinstance(entry, tuple) and entry[0] == 7:
            found.append((pool[entry[1]], "", ""))
    return name(own), name(parent), found


class Levels:
    """The level each class and member of the SDK came with (its api-versions.xml)."""

    def __init__(self, xml: Path):
        self.classes = {c.get("name"): c for c in ET.parse(xml).getroot().iter("class")}

    def of(self, cls: str, member: str, seen: frozenset = frozenset()) -> int | None:
        """The lowest level `member` can be called at through `cls`; None: not the SDK's."""
        entry = self.classes.get(cls)
        if entry is None or cls in seen:
            return None
        base = int(float(entry.get("since", "1")))
        if not member:
            return base
        levels = []
        for item in entry:
            since = int(float(item.get("since", base)))
            if item.tag in ("method", "field"):
                if item.get("name") == member:
                    levels.append(max(base, since))
            elif item.tag in ("extends", "implements"):
                inherited = self.of(item.get("name"), member, seen | {cls})
                if inherited is not None:
                    levels.append(max(since, inherited))
        return min(levels) if levels else None


def check(folder: Path, levels: Levels, oldest: int) -> tuple[int, list[str]]:
    """(references looked up, the ones that are too new)."""
    files = {}
    for path in sorted(folder.rglob("*.class")):
        own, parent, found = references(path.read_bytes())
        files[own] = (parent, found)
    looked, bad = 0, set()
    for own, (_, found) in files.items():
        for cls, name, descriptor in found:
            while cls in files and name:  # (an inherited method is named through the app's own class)
                cls = files[cls][0]
            cls = cls.lstrip("[").removeprefix("L").removesuffix(";") if cls.startswith("[") else cls
            level = levels.of(cls, name + descriptor if descriptor.startswith("(") else name)
            if level is None:
                continue
            looked += 1
            key = f"{cls}.{name}" if name else cls
            if level > oldest and GUARDED.get(key, 0) < level:
                bad.add(f"{own}: {key} needs Android API {level}, the app runs from {oldest}")
    return looked, sorted(bad)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--sdk", type=Path, required=True, help="the SDK's platform folder (platforms/android-35)")
    parser.add_argument("--min", type=int, required=True, help="the app's minSdk")
    parser.add_argument("classes", type=Path)
    args = parser.parse_args()
    looked, bad = check(args.classes, Levels(args.sdk / "data" / "api-versions.xml"), args.min)
    for line in bad:
        print(line, file=sys.stderr)
    if not looked:
        print("No call into the SDK found: wrong folder?", file=sys.stderr)
        return 2
    print(f"{looked} uses of the SDK looked up, {len(bad)} too new")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
