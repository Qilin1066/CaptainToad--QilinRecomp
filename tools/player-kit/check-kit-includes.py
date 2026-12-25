#!/usr/bin/env python3
"""Whether a kit's include folder has every header the player's lifted code includes.

  check-kit-includes.py <kit/include>

What the lifter writes is read from its source (recomp/*.py), as no game's code is at hand where a
download is made; then what those headers include themselves. A header the kit lacks is named, and
the exit code is 1: without this the first to know would be a player's compiler.
"""
import pathlib
import re
import sys

LIFTER = pathlib.Path(__file__).resolve().parents[2] / "recomp"
MADE = {"funcs.h"}  # by the lift itself, beside its files
WRITTEN = re.compile(r'#include [<"]((?:nx/)?\w+\.h(?:pp)?)[>"]')          # in a string of the lifter's
INCLUDE = re.compile(r'^\s*#\s*include\s*(?:"([^"]+)"|<(nx/[^>]+)>)', re.M)  # (others in <> are the C++ library's)


def missing(include, lifter=LIFTER):
    """{header: who includes it} for those not in `include`."""
    wanted = {}
    for source in sorted(lifter.glob("*.py")):
        for name in WRITTEN.findall(source.read_text(encoding="utf-8")):
            wanted.setdefault(name, f"what {source.name} writes")
    if "nx/cpu.h" not in wanted:
        sys.exit(f"check-kit-includes: the includes the lifter writes weren't found in {lifter}: this check needs a look")
    lacking, left = {}, [name for name in wanted if name not in MADE]
    while left:
        name = left.pop()
        header = include / name
        if not header.is_file():
            lacking[name] = wanted[name]
            continue
        for quoted, angled in INCLUDE.findall(header.read_text(encoding="utf-8")):
            # (Beside the header itself, or from the include folder, as the compiler looks.)
            inner = quoted or angled
            beside = header.parent / inner
            found = beside.relative_to(include).as_posix() if quoted and ".." not in inner and beside.is_file() else inner
            if found not in wanted:
                wanted[found] = name
                left.append(found)
    return lacking


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    lacking = missing(pathlib.Path(sys.argv[1]))
    for name, by in sorted(lacking.items()):
        print(f"check-kit-includes: {name} (included by {by}) is missing from the kit's include folder", file=sys.stderr)
    sys.exit(1 if lacking else 0)


if __name__ == "__main__":
    main()
