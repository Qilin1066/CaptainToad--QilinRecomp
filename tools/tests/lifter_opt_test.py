#!/usr/bin/env python3
"""Checks the lifter's optimisations (recomp.emit.Options) without game files.

1. Every instruction form of tools/tests/switch_formats_test.py, each as its own function (the form, then ret), and
   a set of sequences written here (compares and their conditions, calls between them) emit with no unhandled
   instruction in the plain form, with all optimisations, and with each optimisation alone.
2. With a C++ compiler (CXX, else zig from the ziglang package), the differential test of tools/bench/bench_main.cpp
   on them: each function, plain and optimised, from the same random registers and memory, must leave the same
   registers and memory.

Exit 0 when every check passes; the second part is skipped (and says so) without a compiler."""
import ast
import os
import platform
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, ROOT)
sys.path.insert(0, os.path.join(ROOT, "tools", "bench"))

failures = []


def check(cond, what):
    if not cond:
        failures.append(what)
        print(f"FAIL: {what}")


def forms():
    """FORMS of switch_formats_test.py, read without running that test."""
    tree = ast.parse(open(os.path.join(ROOT, "tools", "tests", "switch_formats_test.py")).read())
    for node in tree.body:
        if isinstance(node, ast.Assign) and any(getattr(t, "id", "") == "FORMS" for t in node.targets):
            return ast.literal_eval(node.value)
    raise SystemExit("FORMS not found")


RET = 0xD65F03C0
# Sequences (encoding, the text capstone must print for it). Each runs to its own ret.
SEQUENCES = [
    [(0xEB01001F, "cmp x0, x1"), (0x1A9FA7E2, "cset w2, lt"), (0x1A9F97E3, "cset w3, hi"),
     (0x1A9F17E4, "cset w4, eq"), (0x1A9F57E5, "cset w5, mi"), (0x1A9FB7E6, "cset w6, ge"),
     (0x1A9F37E7, "cset w7, hs")],
    [(0x6B01001F, "cmp w0, w1"), (0x9A84A062, "csel x2, x3, x4, ge"), (0x54000049, "b.ls #0x10"),
     (0xD2800025, "mov x5, #1")],
    [(0xF2401C1F, "tst x0, #0xff"), (0x1A9F07E1, "cset w1, ne"), (0x1A9FD7E2, "cset w2, gt"),
     (0x1A9FC7E3, "cset w3, le")],
    [(0x1E212000, "fcmp s0, s1"), (0x1A9F57E0, "cset w0, mi"), (0x1A9F97E1, "cset w1, hi"),
     (0x1A9F77E2, "cset w2, vs"), (0x1A9FC7E3, "cset w3, le"), (0x1A9FA7E4, "cset w4, lt")],
    [(0xB100041F, "cmn x0, #1"), (0x1A9F17E0, "cset w0, eq"), (0x1A9F47E1, "cset w1, pl")],
    [(0xEB01001F, "cmp x0, x1"), (0x54000020, "b.eq #4"), (0x1A9F07E0, "cset w0, ne")],  # label in between
    [(0xA9BF7BFD, "stp x29, x30, [sp, #-0x10]!"), (0xAA0003F3, "mov x19, x0"),
     (0x94000400, "bl #0x1000"), (0x8B130000, "add x0, x0, x19"), (0xA8C17BFD, "ldp x29, x30, [sp], #0x10")],
    [(0xF1000400, "subs x0, x0, #1"), (0x1A9F17E1, "cset w1, eq"), (0x54FFFFC1, "b.ne #-8")],
    [(0xF2400C01, "ands x1, x0, #0xf"), (0x9A8203E3, "csel x3, xzr, x2, eq")],
    [(0x1E602020, "fcmp d1, d0"), (0x1E22CC20, "fcsel s0, s1, s2, gt"), (0x1F020C20, "fmadd s0, s1, s2, s3"),
     (0x1E380000, "fcvtzs w0, s0")],
    # the vector forms --simd maps to nx/simd.h
    [(0x4E22CC20, "fmla v0.4s, v1.4s, v2.4s"), (0x0EA2CC20, "fmls v0.2s, v1.2s, v2.2s"),
     (0x4E22FC20, "frecps v0.4s, v1.4s, v2.4s"), (0x6EA1D820, "frsqrte v0.4s, v1.4s"),
     (0x0EA1D820, "frecpe v0.2s, v1.2s"), (0x4E020020, "tbl v0.16b, {v1.16b}, v2.16b")],
]


# Functions that call each other: a word, or (what: "bl" or "b", the function's name here).
LEAVES = {
    "add": [0x8B010000, RET],  # add x0, x0, x1
    "larger": [0xEB01001F, 0x54000049, 0xAA0103E0, 0x1A9F17E1, RET],  # cmp x0, x1; b.ls; mov x0, x1; cset w1, eq
    "two_ends": [0xB4000060, 0xD1000400, RET, 0xAA0203E0, RET],  # cbz x0; sub x0, x0, #1; ret; mov x0, x2; ret
}
# stp x29, x30, [sp, #-0x30]!; stp x20, x19, [sp, #0x10]; str d8, [sp, #0x20]; mov x29, sp; mov x19, x0; fmov d8, d0; mov x20, x1
SAVE = [0xA9BD7BFD, 0xA9014FF4, 0xFD0013E8, 0x910003FD, 0xAA0003F3, 0x1E604008, 0xAA0103F4]
# eor x20, x20, x19; eor x20, x20, x20, lsl #3; eor x20, x20, x20, lsr #5; fadd d8, d8, d8; fmov x3, d8; three times
WORK = [0xCA130294, 0xCA140E94, 0xCA541694, 0x1E682908, 0x9E660103] * 3
# add x0, x0, x20; fmov d0, d8; ldr d8, [sp, #0x20]; ldp x20, x19, [sp, #0x10]; ldp x29, x30, [sp], #0x30
RESTORE = [0x8B140000, 0x1E604100, 0xFD4013E8, 0xA9414FF4, 0xA8C37BFD]
CALLERS = {
    "saves": SAVE + WORK + RESTORE + [RET],
    "calls_leaves": SAVE + [("bl", "add"), ("bl", "two_ends"), 0xEB01001F, ("bl", "larger"), 0x1A9F07E2] + RESTORE + [RET],
    "calls": SAVE + [("bl", "saves")] + WORK + RESTORE + [RET],
    "mostly_calls": SAVE + [("bl", "saves"), 0x8B010000, ("bl", "calls_leaves"), ("bl", "saves")] + RESTORE + [RET],
    "indirect": [0xA9BF7BFD, 0x10000008, 0xD63F0100, 0xA8C17BFD, RET],  # stp; adr x8, (below); blr x8; ldp
    "calls_import": SAVE + [("bl", "imported"), 0x8B010000, ("bl", "imported")] + RESTORE + [RET],
    "ends_in_leaf": SAVE + WORK + RESTORE + [("b", "larger")],
    # str x19, [sp, #-0x10]!; mov x19, x0; add x0, x19, #4; ldr x19, [sp]; str x1, [sp]; ldr x2, [sp], #0x10
    "slot_reused": [0xF81F0FF3, 0xAA0003F3, 0x91001260, 0xF94003F3, 0xF90003E1, 0xF84107E2, RET],
}


def build_calls():
    """A module of LEAVES and CALLERS."""
    from recomp import nso
    import capstone
    words, at = [], {}
    for name, code in (LEAVES | CALLERS).items():
        at[name] = len(words) * 4
        words += [0xD503201F if isinstance(w, tuple) else w for w in code]
    place = at["indirect"] + 4  # adr x8, two_ends
    by = at["two_ends"] - place
    words[place // 4] = 0x10000008 | (by & 3) << 29 | (by >> 2 & 0x7FFFF) << 5
    at["imported"] = len(words) * 4
    for name, code in CALLERS.items():
        for k, w in enumerate(code):
            if isinstance(w, tuple):
                here = at[name] + 4 * k
                words[here // 4] = (0x94000000 if w[0] == "bl" else 0x14000000) | (at[w[1]] - here) // 4 & 0x3FFFFFF
    words += [0xB0000010, 0xF9400E11, 0x91006210, 0xD61F0220]  # adrp x16, #0x1000; ldr x17, [x16, #0x18]; add x16, x16, #0x18; br x17
    size = len(words) * 4
    image = struct.pack(f"<{len(words)}I", *words).ljust(0x2000, b"\0")
    starts = list(at.values())
    fns = [SimpleNamespace(start=s, end=e, name=n, fde=True) for n, s, e in zip(at, starts, starts[1:] + [size])]
    cs = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
    m = SimpleNamespace(image=image, bss=(0x2000, 0), data=(0x1000, 0x1000), text=(0, size),
                        relocs=[SimpleNamespace(offset=0x1018, type=nso.R_AARCH64_RELATIVE, sym=0, addend=at["two_ends"])])
    an = SimpleNamespace(module=m, functions=fns, jump_tables={}, plt={at["imported"]: "imported"}, names={},
                         insns={a: (mn, op) for a, _, mn, op in cs.disasm_lite(image[:size], 0)})
    return m, an


def test_calls(an):
    """What each of the options for calls and frames leaves in the text."""
    from recomp import abi, emit, liveness
    summary = abi.summarize(an)
    summary.live = liveness.solve(an)
    by_name = {f.name: f for f in an.functions}

    def text(name, **changes):
        o = emit.Options(**{k: k not in emit.Options.OPT_IN and changes.get(k, True) for k in emit.Options.NAMES})
        return emit.Emitter(an, prefix="t", opts=o, abi=summary).function(by_name[name])
    saves = text("saves")
    check(saves.count("nx::st<") == 2 and "rx19 = c.x[19]" in saves, "drop_saves: only x29 and x30 go to the stack")
    check(text("saves", drop_saves=False).count("nx::st<") == 5, "drop_saves off: every register goes to the stack")
    check(text("slot_reused").count("nx::st<") == 2, "drop_saves: a slot something else is written to keeps its store")
    inline = text("calls_leaves")
    check("(c);" not in inline and "(c);" in text("calls_leaves", leaf_inline=False), "leaf_inline: no call of a leaf left")
    check("(c);" not in text("ends_in_leaf"), "leaf_inline: a tail call of a leaf")
    check("nx::call_at(c, t)" in text("indirect") and "nx::call(c, t)" in text("indirect", own_jumps=False), "own_jumps")
    check("nx::call_import(c, at)" in text("imported") and "0x1018ull" in text("imported"), "bound_imports: the stub")
    check("nx::call_import" not in text("imported", bound_imports=False), "bound_imports off: the stub as it is")
    check("(c);" in text("calls"), "leaf_inline: a function that calls or is long stays a call")
    return summary


def build_module():
    """An image holding each form and each sequence as a function, at 16-byte steps."""
    words, funcs = [], []
    for w, _ in forms():
        funcs.append(len(words) * 4)
        words += [w, RET, 0, 0]
    for seq in SEQUENCES:
        funcs.append(len(words) * 4)
        words += [w for w, _ in seq] + [RET]
        words += [0] * (-len(words) % 4)
    code = b"".join(struct.pack("<I", w) for w in words)
    ends = funcs[1:] + [len(code)]
    import capstone
    cs = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
    insns = {a: (mn, op) for a, _, mn, op in cs.disasm_lite(code, 0)}
    fns = [SimpleNamespace(start=s, end=e, name="") for s, e in zip(funcs, ends)]
    for f in fns:  # trailing padding words are not part of a function
        while f.end > f.start + 4 and struct.unpack_from("<I", code, f.end - 4)[0] == 0:
            f.end -= 4
    image = code + bytes(-len(code) % 0x1000)
    m = SimpleNamespace(image=image, bss=(len(image), 0x1000), data=(0, len(image)), relocs=[], text=(0, len(code)))
    an = SimpleNamespace(module=m, functions=fns, jump_tables={}, plt={}, insns=insns, names={})
    return m, an, cs


def test_sequences_decode(cs):
    for seq in SEQUENCES:
        for w, text in seq:
            got = [f"{i.mnemonic} {i.op_str}".strip() for i in cs.disasm(struct.pack("<I", w), 0)]
            want = text
            if got and "#" in want and got[0].split("#")[0] == want.split("#")[0]:
                continue  # branch offsets print relative to address 0 here
            check(got == [want], f"sequence encoding {w:#010x}: {got} is not {want}")


def test_destinations_read(cs):
    """What only changes part of its destination reads it: taken for overwritten whole, a value kept in a local wasn't
    stored before a call this instruction follows."""
    from recomp import liveness
    for word, reads in ((0x331E03E1, True), (0x33030441, True), (0x4F001421, True), (0x6F009421, True), (0x4D401C41, True),
                        (0x0D400041, True), (0x4D402841, True), (0x4D40C841, False), (0x4EA31C41, False), (0x4E631C41, False),
                        (0x4F000421, False), (0x4F402441, False), (0x4F403441, True), (0x6F0C9441, True), (0x6F0C9C41, True),
                        (0x6E616841, True), (0x4E203841, True), (0x6E203841, True)):
        ins = next(cs.disasm(struct.pack("<I", word), 0))
        integer = ins.op_str[0] in "wx"
        read, written = liveness.reads_writes(ins.mnemonic, ins.op_str)
        bit = 1 << (1 if integer else 33)
        check(bool(read & bit) == reads and bool(written & bit) != reads, f"{ins.mnemonic} {ins.op_str}: destination {'also' if reads else 'not'} read")


def test_jump_table():
    """A switch over a byte whose table's address is taken long before it, compared in a copy of its own."""
    from recomp import analysis
    text = {0x1000: ("adrp", "x9, #0x2000"), 0x1004: ("add", "x9, x9, #0x10"), 0x1008: ("b", "#0x1020"),
            0x100c: ("mov", "x9, x3"), 0x1010: ("ret", ""),
            0x1020: ("and", "w6, w5, #0xff"), 0x1024: ("cmp", "w6, #2"), 0x1028: ("b.hi", "#0x1010"),
            0x102c: ("and", "x5, x5, #0xff"), 0x1030: ("ldrsw", "x5, [x9, x5, lsl #2]"), 0x1034: ("add", "x5, x5, x9"),
            0x1038: ("br", "x5"), 0x103c: ("ret", ""), 0x1040: ("ret", ""), 0x1044: ("ret", "")}
    image = bytearray(0x3000)
    struct.pack_into("<4i", image, 0x2010, *(target - 0x2010 for target in (0x1044, 0x103c, 0x1040, 0x1000)))
    module = SimpleNamespace(image=bytes(image), in_image=lambda a: 0 <= a < len(image))
    f = SimpleNamespace(start=0x1000, end=0x1048)

    def targets(**changes):
        insns = text | {int(a[1:], 16): op for a, op in changes.items()}
        return analysis._jump_table(SimpleNamespace(module=module, insns=insns), f, 0x1038)
    check(targets() == [0x103c, 0x1040, 0x1044], f"byte switch with a far table: {targets()}")
    check(targets(x1024=("cmp", "w7, #2")) is None, "byte switch: another register's compare is no bound")
    check(targets(x1020=("and", "w6, w4, #0xff")) is None, "byte switch: another register's byte is no bound")


def test_emit(an):
    from recomp import abi, emit
    summary = abi.summarize(an)
    variants = [("plain", emit.Options()), ("optimised", emit.Options.optimized())]
    variants += [(k, emit.Options(**{k: True})) for k in emit.Options.NAMES]
    for label, o in variants:
        e = emit.Emitter(an, prefix="t", opts=o, abi=summary)
        for f in an.functions:
            code = e.function(f)
            check("undecodable" not in code, f"{label}: undecodable word in function {f.start:#x}")
        check(not e.unhandled, f"{label}: unhandled {dict(e.unhandled)}")
    print(f"emit: {len(an.functions)} functions in {len(variants)} option sets")


def compiler():
    cxx = os.environ.get("CXX")
    if cxx:
        return [cxx]
    try:
        import ziglang  # noqa: F401
        return [sys.executable, "-m", "ziglang", "c++"]
    except ImportError:
        return shutil.which("clang++") and ["clang++"] or shutil.which("g++") and ["g++"]


def test_bench_output(m, an):
    from recomp import abi, emit
    import lift_bench

    with tempfile.TemporaryDirectory(prefix="lifter_files_") as tmp:
        folder = Path(tmp).resolve()
        module = SimpleNamespace(**vars(m))
        bss = len(m.image) + 0x1000
        module.bss = (bss, 8)
        module.relocs = [SimpleNamespace(type=lift_bench.nso.R_AARCH64_RELATIVE, offset=bss, addend=64)]
        chosen = {an.functions[0].start: ('name "quoted" \u00e9', "random")}
        args = (folder, "fixture", lift_bench.REF_BASE, module, an, chosen,
                emit.Options.optimized(), abi.summarize(an))
        lift_bench.write_bench(*args)
        expected = {name: (folder / name).read_bytes() for name in lift_bench.output_names("fixture")}
        check(b'name \\"quoted\\" \xc3\xa9' in expected["gen_fixture.cpp"], "benchmark labels are escaped UTF-8")
        check(expected["fixture.img"][len(m.image):bss] == bytes(0x1000) and
              struct.unpack_from("<Q", expected["fixture.img"], bss)[0] == lift_bench.NX_BASE + 64,
              "benchmark images preserve the BSS address and its relocations")

        replace = Path.replace

        def fail_image_install(path, target):
            if path.name == "fixture.img" and Path(target).parent == folder and path.parent.name.startswith(".bench-"):
                raise PermissionError("simulated benchmark publication failure")
            return replace(path, target)

        try:
            with mock.patch.object(Path, "replace", fail_image_install):
                lift_bench.write_bench(*args)
        except PermissionError:
            pass
        else:
            check(False, "benchmark publication reports a failed replacement")
        check(all((folder / name).read_bytes() == contents for name, contents in expected.items()),
              "failed benchmark publication restores every previous file")
        check(not list(folder.glob(".bench-*")), "failed benchmark publication cleans staging")


def test_differential(m, an, calls):
    cxx = compiler()
    if not cxx:
        print("skip: differential (no C++ compiler: set CXX)")
        return
    from recomp import abi, emit
    import lift_bench
    tmp = tempfile.mkdtemp(prefix="lifter_opt_")
    try:
        chosen = {f.start: (f"f{k}", "random") for k, f in enumerate(an.functions)}
        lift_bench.write_bench(tmp, "forms", lift_bench.REF_BASE, m, an, chosen, emit.Options.optimized(),
                               abi.summarize(an), marker="")
        called, called_an, summary = calls
        lift_bench.write_bench(tmp, "calls", lift_bench.REF_BASE + 0x10000000, called, called_an,
                               {f.start: (f.name, "random") for f in called_an.functions}, emit.Options.optimized(),
                               summary, marker="")
        flags = ["-std=c++23", "-O2", "-ffp-contract=off", "-fno-strict-aliasing", "-fno-delete-null-pointer-checks",
                 "-I", os.path.join(ROOT, "runtime", "include"), "-I", os.path.join(ROOT, "tools", "bench")]
        if platform.machine().lower() in ("x86_64", "amd64"):
            flags.append("-mcx16")
        exe = os.path.join(tmp, "bench.exe")
        libs = [] if os.name == "nt" else ["-pthread"]
        cmd = cxx + flags + ["-w", os.path.join(ROOT, "tools", "bench", "bench_main.cpp"),
                             os.path.join(tmp, "gen_forms.cpp"), os.path.join(tmp, "gen_calls.cpp"), "-o", exe] + libs
        # zig builds the C++ library for the target into its global cache. A fresh cache each run rebuilt it every
        # time (most of the test: about a minute idle, past 300 s while other builds loaded every core); one shared
        # between runs (zig locks it, so parallel runs are safe) builds it once. This run's own objects stay in tmp.
        zig_cache = os.environ.get("ZIG_GLOBAL_CACHE_DIR") or os.path.join(tempfile.gettempdir(), "qilin-toad-zig-cache")
        env = dict(os.environ, ZIG_GLOBAL_CACHE_DIR=zig_cache, ZIG_LOCAL_CACHE_DIR=os.path.join(tmp, "zc"))
        r = subprocess.run(cmd, capture_output=True, text=True, env=env)
        check(r.returncode == 0, f"differential: build failed: {r.stderr[-2000:]}")
        if r.returncode:
            return
        for arguments in (("diff", "0"), ("time", "nan"), ("sample", "1", "-2")):
            r = subprocess.run([exe, tmp, *arguments], capture_output=True, text=True, timeout=60)
            check(r.returncode == 2 and "expects" in r.stderr, f"benchmark rejects {arguments!r}")
        layout = Path(tmp, "forms.layout.txt")
        intact = layout.read_bytes()
        layout.write_bytes(intact + b"extra")
        r = subprocess.run([exe, tmp, "diff", "1"], capture_output=True, text=True, timeout=60)
        check(r.returncode == 2 and "layout.txt" in r.stderr, "benchmark rejects trailing layout data")
        layout.write_bytes(intact)
        r = subprocess.run([exe, tmp, "diff", "64"], capture_output=True, text=True, timeout=600)
        print(r.stdout.strip().splitlines()[-1] if r.stdout.strip() else r.stderr[-500:])
        check(r.returncode == 0, f"differential: {r.stdout[-3000:]}{r.stderr[-500:]}")
        # The vector helpers (--simd) against their lane forms, on the cases their fast paths hand on.
        sc = os.path.join(tmp, "simd_check.exe")
        cmd = cxx + flags + ["-w", os.path.join(ROOT, "tools", "tests", "simd_check.cpp"), "-o", sc]
        r = subprocess.run(cmd, capture_output=True, text=True, env=env)
        check(r.returncode == 0, f"simd_check: build failed: {r.stderr[-2000:]}")
        if r.returncode == 0:
            r = subprocess.run([sc, "1000000"], capture_output=True, text=True, timeout=600)
            print(r.stdout.strip().splitlines()[-1] if r.stdout.strip() else r.stderr[-500:])
            check(r.returncode == 0, f"simd_check: {r.stdout[-3000:]}")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


try:
    import capstone  # noqa: F401
except ImportError as e:
    print(f"skip: lifter ({e})")
    sys.exit(0)
m, an, cs = build_module()
test_sequences_decode(cs)
test_destinations_read(cs)
test_jump_table()
test_emit(an)
test_bench_output(m, an)
called, called_an = build_calls()
test_differential(m, an, (called, called_an, test_calls(called_an)))
print("ok" if not failures else f"{len(failures)} failed")
sys.exit(1 if failures else 0)
