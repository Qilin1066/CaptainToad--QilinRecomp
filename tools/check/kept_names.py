#!/usr/bin/env python3
"""recomp/kept.py: the game's functions that the runtime names (find_symbol, NX_HLE, the overrides) or takes by their
place in the module, which the lifter keeps although nothing in the game may call them (recomp/reach.py). Taken from
every string in the runtime's sources, and from every number in runtime/game's that could be such a place.

    python3 tools/check/kept_names.py [--write]
Exit: 0 the file is as the sources have it (or was written), 1 it isn't.
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEPT = ROOT / "recomp/kept.py"
HEAD = '''"""The game's functions that the runtime names. Made by tools/check/kept_names.py --write: not by hand."""
NAMES = (
'''
MIDDLE = ''')

# Offsets in main.
OFFSETS = (
'''


def sources(root):
    for path in sorted((root / "runtime").rglob("*")):
        if path.suffix in (".cpp", ".hpp", ".h", ".inc") and "tests" not in path.relative_to(root).parts:
            yield path, path.read_text(encoding="utf-8")


def offsets(root=ROOT):
    found = set()
    for path, text in sources(root):
        if (root / "runtime/game") in path.parents:
            found.update(int(number, 16) for number in re.findall(r"\b0x[0-9a-f]{4,6}\b", text))
    return {number for number in found if number % 4 == 0}


def names(root=ROOT):
    found = set()
    for _, text in sources(root):
        text = re.sub(r'"\s*\n?\s*"', "", text)  # (a string written in several pieces is one)
        found.update(re.findall(r'"[^"\n]*?(?<!\w)(_Z\w+)', text))
        found.update(re.findall(r'(?:find_symbol\(|s\.name, )"(\w+)"', text))  # (C's names: nnMain)
    return found


def text(root=ROOT):
    return HEAD + "".join(f'    "{name}",\n' for name in sorted(names(root))) + MIDDLE + "".join(
        f"    {number:#x},\n" for number in sorted(offsets(root))) + ")\n"


def main():
    if "--write" in sys.argv[1:]:
        KEPT.write_text(text(), encoding="utf-8", newline="\n")
        return 0
    if KEPT.read_text(encoding="utf-8") == text():
        return 0
    print("recomp/kept.py isn't as the runtime's sources have it: python tools/check/kept_names.py --write", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main())
