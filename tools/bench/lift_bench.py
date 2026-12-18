#!/usr/bin/env python3
"""Lifts chosen functions of a module twice, plain and optimised, for tools/bench/bench_main.cpp: the micro-benchmarks
and the differential test of the lifter's optimisations (recomp.emit.Options).

    python tools/bench/lift_bench.py <module.nso> <out dir> --name main --base 0x4000000000
        [--funcs FILE] [--sample N] [--seed S] [--max-insns N] [--opt-args "--no-trust-abi ..."]

--funcs: lines of `<symbol or 0xOFFSET> [recipe]` (# comments), the functions to time; the recipe says how
bench_main.cpp builds their inputs (bench_main.cpp lists them). --sample adds N functions picked at random (seeded)
for the differential test. Calls to functions not chosen go to a stub that behaves as the calling convention allows.

Writes into <out dir> (outside the repository: it is the game's code): `gen_<name>.cpp`, the module's image
`<name>.img` (relocated for its base) and `<name>.size.txt` (the lifted C++ size of each variant). Build
bench_main.cpp with every gen_*.cpp and run it with the out dir; see bench_main.cpp.
"""
import argparse
import os
import random
import re
import shlex
import struct
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, ROOT)

from recomp import abi, analysis, emit, nso  # noqa: E402
from recomp.__main__ import MARKER, REF_BASE  # noqa: E402

# The host build's NX_BASE (nx/cpu.h): macOS moves the guest range to 0x3_0000_0000. bench_main.cpp maps the image
# at NX_BASE + (base - REF_BASE), and the image's pointers are relocated for that address.
NX_BASE = 0x300000000 if sys.platform == "darwin" else 0x4000000000


def parse_opts(text):
    """Options from command-line style text, starting from all on (as python -m recomp does)."""
    vals = {k: k not in emit.Options.OPT_IN for k in emit.Options.NAMES}  # (opt-in ones off, as recomp leaves them)
    for a in shlex.split(text or ""):
        if a == "--plain":
            vals = {k: False for k in vals}
            continue
        m = re.fullmatch(r"--(no-)?([a-z-]+)", a)
        k = m.group(2).replace("-", "_") if m else None
        if k not in vals:
            raise SystemExit(f"unknown option {a}")
        vals[k] = not m.group(1)
    return emit.Options(**vals)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("nso")
    ap.add_argument("out")
    ap.add_argument("--name", default="main")
    ap.add_argument("--base", default="0x4000000000")
    ap.add_argument("--funcs", default=None)
    ap.add_argument("--sample", type=int, default=0)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--max-insns", type=int, default=800, help="largest function --sample picks")
    ap.add_argument("--opt-args", default="", help="options of the optimised variant (default: all on)")
    args = ap.parse_args()
    name, base = args.name, int(args.base, 0)
    t = time.time()
    m = nso.load(args.nso, name)
    an = analysis.analyze(m, log=lambda *_: None)
    print(f"{name}: {len(an.functions)} functions ({time.time() - t:.0f}s)")
    by_name = {s.name: s.value for s in m.symbols if s.name and not s.imported}
    starts = {f.start: f for f in an.functions}

    chosen = {}  # offset -> (label, recipe)
    if args.funcs:
        for line in open(args.funcs):
            w = line.split("#", 1)[0].split()
            if not w:
                continue
            off = int(w[0], 0) if w[0].startswith("0x") else by_name.get(w[0])
            if off is None or off not in starts:
                print(f"  skipped (no such function): {w[0]}")
                continue
            chosen[off] = (w[0], w[1] if len(w) > 1 else "ptrs")
    if args.sample:
        rng = random.Random(args.seed)
        pool = [f for f in an.functions if f.start not in an.plt and f.start not in chosen
                and 2 <= (f.end - f.start) // 4 <= args.max_insns]
        names = {v: k for k, v in by_name.items()}
        for f in rng.sample(pool, min(args.sample, len(pool))):
            chosen[f.start] = (names.get(f.start, f"{name}+{f.start:#x}"), "random")

    write_bench(args.out, name, base, m, an, chosen, parse_opts(args.opt_args), abi.summarize(an))


def write_bench(out_dir, name, base, m, an, chosen, opt, summary, marker=MARKER):
    """Writes gen_<name>.cpp, <name>.img and <name>.layout.txt for bench_main.cpp. chosen: offset -> (label,
    recipe); m: the module (image, bss, data, relocs); an: its analysis. Returns the C++ sizes of both variants."""
    starts = {f.start: f for f in an.functions}
    variants = [("p", emit.Options(), None), ("o", opt, summary)]
    os.makedirs(out_dir, exist_ok=True)
    nxb = f"(NX_BASE + {base - REF_BASE:#x}ull)"
    bodies, sizes, refs, unhandled = [], {}, set(), {}
    for tag, o, s in variants:
        e = emit.Emitter(an, prefix=f"{tag}{name}", opts=o, abi=s)
        texts = [e.function(starts[a]) for a in sorted(chosen)]
        sizes[tag] = sum(len(x) for x in texts)
        bodies.append("\n\n".join(texts))
        for x in texts:
            refs |= {int(r, 16) for r in re.findall(rf"\b{tag}{name}_([0-9A-F]{{8}})\(c\)", x)}
        unhandled[tag] = dict(e.unhandled)
    stubs = sorted(refs - set(chosen))
    path = os.path.join(out_dir, f"gen_{name}.cpp")
    with open(path, "w") as out:
        out.write(marker)
        out.write('#include "bench.h"\n\n')
        out.write(f"#undef NXB\n#define NXB {nxb}\n\n")
        for a in sorted(set(chosen) | set(stubs)):
            out.write(f"void p{name}_{a:08X}(nx::CPU& c);\nvoid o{name}_{a:08X}(nx::CPU& c);\n")
        out.write("\n")
        for b in bodies:
            out.write(b + "\n\n")
        for a in stubs:
            for tag in "po":
                out.write(f"void {tag}{name}_{a:08X}(nx::CPU& c) {{ bench::stub(c, NXB + {a:#x}ull); }}\n")
        out.write(f"\nstatic const bench::Fn fns_{name}[] = {{\n")
        for a in sorted(chosen):
            label, recipe = chosen[a]
            out.write(f'    {{{a:#x}, p{name}_{a:08X}, o{name}_{a:08X}, "{label}", "{recipe}"}},\n')
        out.write("};\n")
        out.write(f'static const bench::Module mod_{name} = {{"{name}", NXB, fns_{name}, {len(chosen)}, '
                  f'"{opt!r}", {str(not opt.flags_locals).lower()}}};\n')
        out.write(f"static bench::Register reg_{name}(mod_{name});\n")

    # The image as the runtime loader leaves it: segments, zeroed .bss, relative relocations applied.
    load = NX_BASE + (base - REF_BASE)
    img = bytearray(m.image) + bytearray(m.bss[1])
    img += bytearray(-len(img) % 0x1000)
    for r in m.relocs:
        if r.type == nso.R_AARCH64_RELATIVE and r.offset + 8 <= len(img):
            struct.pack_into("<Q", img, r.offset, (load + r.addend) & 0xFFFFFFFFFFFFFFFF)
    with open(os.path.join(out_dir, f"{name}.img"), "wb") as out:
        out.write(img)
    with open(os.path.join(out_dir, f"{name}.layout.txt"), "w") as out:
        out.write(f"{load:#x} {len(img):#x} {m.data[0]:#x} {m.text[0] + m.text[1]:#x}\n")
    with open(os.path.join(out_dir, f"{name}.size.txt"), "w") as out:
        out.write(f"functions {len(chosen)} stubs {len(stubs)}\nplain {sizes['p']}\nopt {sizes['o']}\n")
    for tag, u in unhandled.items():
        if u:
            print(f"  {tag}: unhandled {u}")
    print(f"  {len(chosen)} functions, {len(stubs)} stubs; C++ {sizes['p']} -> {sizes['o']} bytes; {path}")
    return sizes


if __name__ == "__main__":
    main()
