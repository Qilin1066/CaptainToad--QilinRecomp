#!/usr/bin/env python3
"""Checks the lifter's output files (recomp/files.py) without game files: a module of the instruction forms of
tools/tests/switch_formats_test.py, one function each, written into files

1. on one process and on three: the same files, byte for byte, and the same counts;
2. again over files an earlier lift left (more of them): those this lift didn't write are removed, the others kept
   as they were (their times too, so their objects are taken from the cache);
3. with --stamp's record: up to date after the lift, not after a file changed, one went missing, or the module or
   the settings changed.

Exit 0 when every check passes; skipped (and says so) without capstone."""
import ast
import os
import shutil
import struct
import sys
import tempfile
from types import SimpleNamespace

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, ROOT)

failures = []


def check(cond, what):
    if not cond:
        failures.append(what)
        print(f"FAIL: {what}")


def forms():
    tree = ast.parse(open(os.path.join(ROOT, "tools", "tests", "switch_formats_test.py")).read())
    for node in tree.body:
        if isinstance(node, ast.Assign) and any(getattr(t, "id", "") == "FORMS" for t in node.targets):
            return ast.literal_eval(node.value)
    raise SystemExit("FORMS not found")


def build():
    """Each form, then ret, as a function (16 bytes apart)."""
    words, starts = [], []
    for w, _ in forms():
        starts.append(len(words) * 4)
        words += [w, 0xD65F03C0, 0, 0]
    code = b"".join(struct.pack("<I", w) for w in words)
    fns = [SimpleNamespace(start=s, end=s + 8, name="") for s in starts]
    image = code + bytes(-len(code) % 0x1000)
    m = SimpleNamespace(image=image, bss=(len(image), 0x1000), data=(0, len(image)), relocs=[], text=(0, len(code)))
    return SimpleNamespace(module=m, functions=fns, jump_tables={}, plt={}, names={})


def read_all(folder):
    return {n: open(os.path.join(folder, n), "rb").read() for n in sorted(os.listdir(folder))}


def main():
    try:
        import capstone  # noqa: F401
    except ImportError as e:
        print(f"skip: lifter ({e})")
        return 0
    from recomp import emit, files
    an = build()
    files.INSNS_PER_FILE = 20  # ten functions a file (the split is the parent's: workers only emit)
    plan = files.plan(an.functions)
    check(len(plan) > 3 and sum(len(p) for p in plan) == len(an.functions) and
          [i for p in plan for i in p] == list(range(len(an.functions))), "plan: every function once, in order")

    import time
    started = time.time() - 1
    tmp = tempfile.mkdtemp(prefix="lift_files_")
    try:
        one, three = os.path.join(tmp, "one"), os.path.join(tmp, "three")
        counts = {}
        for folder, jobs in ((one, 1), (three, 3)):
            os.makedirs(folder)
            e = emit.Emitter(an, prefix="t")
            with files.Workers(jobs) as workers:
                names = files.write_all(e, an.functions, folder, workers)
            check(names == [files.file_name(k) for k in range(len(plan))], f"{jobs} jobs: the files' names")
            counts[jobs] = (e.handled, dict(e.unhandled))
        check(read_all(one) == read_all(three), "one process and three write the same files")
        check(counts[1] == counts[3] and counts[1][0] == len(an.functions) * 2, f"the counts: {counts}")
        check(all(open(os.path.join(one, n)).read().startswith(files.MARKER) for n in os.listdir(one)),
              "every file has the marker")

        # An earlier lift's files: more of them (a different split), one of them stale.
        extra = [files.file_name(len(plan) + k) for k in range(3)]
        for name in extra:
            with open(os.path.join(three, name), "w") as f:
                f.write("stale\n")
        with open(os.path.join(three, "code_x.cpp"), "w") as f:
            f.write("not the lifter's\n")
        first = os.path.join(three, files.file_name(0))
        os.utime(first, (1_000_000_000, 1_000_000_000))
        with files.Workers(2) as workers:
            files.write_all(emit.Emitter(an, prefix="t"), an.functions, three, workers)
        check(not [n for n in os.listdir(tempfile.gettempdir()) if n.startswith("recomp-") and n.endswith(".pickle")
                   and os.path.getmtime(os.path.join(tempfile.gettempdir(), n)) >= started],
              "the analysis handed to the workers is removed")
        left = sorted(os.listdir(three))
        check(not any(n in left for n in extra), f"stale files removed: {left}")
        check("code_x.cpp" in left, "a file not named code_NNN.cpp is left alone")
        os.remove(os.path.join(three, "code_x.cpp"))
        check(read_all(one) == read_all(three), "the rewrite gives the same files")
        check(os.stat(first).st_mtime == 1_000_000_000, "an unchanged file is not rewritten")

        # --stamp's record.
        nso = os.path.join(tmp, "module.nso")
        with open(nso, "wb") as f:
            f.write(an.module.image)
        stamp = os.path.join(tmp, "lift.stamp")
        made = files.inputs(nso, {"name": "t"})
        check(not files.up_to_date(stamp, made, one), "no stamp: not up to date")
        files.write_stamp(stamp, made, one)
        check(files.up_to_date(stamp, files.inputs(nso, {"name": "t"}), one), "stamp: up to date")
        check(not files.up_to_date(stamp, files.inputs(nso, {"name": "u"}), one), "other settings: not up to date")
        with open(os.path.join(one, files.file_name(1)), "a") as f:
            f.write("// changed\n")
        check(not files.up_to_date(stamp, made, one), "a changed file: not up to date")
        files.write_stamp(stamp, made, one)
        os.remove(os.path.join(one, files.file_name(2)))
        check(not files.up_to_date(stamp, made, one), "a missing file: not up to date")
        files.write_stamp(stamp, made, one)
        with open(nso, "ab") as f:
            f.write(b"\0")
        check(not files.up_to_date(stamp, files.inputs(nso, {"name": "t"}), one), "another module: not up to date")
        files.remove_stamp(stamp)
        check(not os.path.exists(stamp), "remove_stamp")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print(f"lift files: {len(an.functions)} functions in {len(plan)} files")
    print("ok" if not failures else f"{len(failures)} failed")
    return 1 if failures else 0


if __name__ == "__main__":  # (the workers import this file again: spawn)
    sys.exit(main())
