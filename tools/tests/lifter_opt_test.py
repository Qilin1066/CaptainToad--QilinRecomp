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


def test_differential(m, an):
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
        flags = ["-std=c++23", "-O2", "-ffp-contract=off", "-fno-strict-aliasing", "-fno-delete-null-pointer-checks",
                 "-I", os.path.join(ROOT, "runtime", "include"), "-I", os.path.join(ROOT, "tools", "bench")]
        if platform.machine().lower() in ("x86_64", "amd64"):
            flags.append("-mcx16")
        exe = os.path.join(tmp, "bench.exe")
        libs = [] if os.name == "nt" else ["-pthread"]
        cmd = cxx + flags + ["-w", os.path.join(ROOT, "tools", "bench", "bench_main.cpp"),
                             os.path.join(tmp, "gen_forms.cpp"), "-o", exe] + libs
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
            r = subprocess.run([exe, tmp, *arguments], capture_output=True, text=True, timeout=10)
            check(r.returncode == 2 and "expects" in r.stderr, f"benchmark rejects {arguments!r}")
        layout = Path(tmp, "forms.layout.txt")
        intact = layout.read_bytes()
        layout.write_bytes(intact + b"extra")
        r = subprocess.run([exe, tmp, "diff", "1"], capture_output=True, text=True, timeout=10)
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
test_emit(an)
test_bench_output(m, an)
test_differential(m, an)
print("ok" if not failures else f"{len(failures)} failed")
sys.exit(1 if failures else 0)
