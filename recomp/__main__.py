"""Recompile an NSO module to C++.

Usage: python -m recomp <module.nso> <out dir> --name main --base 0x4000000000 [--only 0xADDR ...] [--jobs N]
       [--stamp FILE]
       [--plain] [--no-locals] [--no-vlocals] [--no-flags-locals] [--no-lazy-flags] [--no-trust-abi] [--no-fast-fp]
       [--no-call-heavy-plain] [--no-simd] [--inline-dispatch]

The optimisations (emit.Options) are on by default; --plain turns them all off (every register in nx::CPU, the
form to compare against when one is suspected), and each --no-<name> turns one off. --inline-dispatch (indirect
calls through nx::dispatch_modules, which the runtime fills) is off unless asked for.

Writes (all symbols are prefixed with the module name, so several modules link into one program):
  funcs.h         NXB (the module's load address) and declarations of every recompiled function
  table.cpp       nx::ModuleInfo: guest offset -> function, relocations, symbols, init arrays, segments
  code_NNN.cpp    the functions, split into translation units (written on --jobs processes, recomp/files.py)
  report.txt      coverage: unhandled instructions, unresolved indirect branches
"""
import argparse
import os
import time

from . import abi, analysis, emit, files, nso
from .files import INSNS_PER_FILE, MARKER, open_if_changed  # noqa: F401 (tools/bench/lift_bench.py's MARKER)


def cstr(s):
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("nso")
    ap.add_argument("out")
    ap.add_argument("--name", default="main")
    ap.add_argument("--base", default="0x4000000000")
    ap.add_argument("--only", nargs="*", default=None, help="only these function addresses (debug)")
    ap.add_argument("--dispatched", default=None,
                    help="file of module offsets (first word of each line; # comments) whose direct calls go "
                         "through the dispatch table, so the runtime can take them over")
    ap.add_argument("--plain", action="store_true", help="no optimisations: every register in nx::CPU")
    for k, what in emit.Options.NAMES.items():
        ap.add_argument(f"--{k.replace('_', '-')}", dest=k, action=argparse.BooleanOptionalAction, default=None,
                        help=f"{what} (default on)")
    ap.add_argument("--jobs", type=int, default=None,
                    help="processes writing the files (default: QILIN_LIFT_JOBS, else the processors, at most 8)")
    ap.add_argument("--stamp", default=None,
                    help="a file recording what the lift was made from: a lift with the same inputs and its files "
                         "unchanged does nothing (recomp/files.py)")
    args = ap.parse_args()
    # What can be checked before the minutes of analysis: said as a usage error, not a traceback.
    try:
        base = int(args.base, 0)
    except ValueError:
        ap.error(f"--base {args.base}: not a number (e.g. 0x4000000000)")
    if not os.path.isfile(args.nso):
        ap.error(f"no module at {args.nso}: give the extracted exefs/main or exefs/sdk")
    if args.dispatched and not os.path.isfile(args.dispatched):
        ap.error(f"no --dispatched file at {args.dispatched}")
    if args.jobs is not None and args.jobs < 1:
        ap.error("--jobs takes 1 or more")
    name = args.name

    t = time.time()
    made_from = None
    if args.stamp:
        settings = {k: v for k, v in sorted(vars(args).items()) if k not in ("nso", "out", "jobs", "stamp", "dispatched")}
        made_from = files.inputs(args.nso, settings, [args.dispatched] if args.dispatched else [])
        if files.up_to_date(args.stamp, made_from, args.out):
            print(f"{name}: lifted already from the same module by the same lifter ({time.time() - t:.1f}s)")
            return
        files.remove_stamp(args.stamp)  # half-done from here until the end
    jobs = args.jobs if args.jobs else files.default_jobs()
    with files.Workers(jobs) as workers:  # (started now: they start up while the analysis runs)
        lift(args, name, base, t, workers)
    if made_from is not None:
        files.write_stamp(args.stamp, made_from, args.out)


def lift(args, name, base, t, workers):
    m = nso.load(args.nso, name)
    an = analysis.analyze(m)
    print(f"analysis: {len(an.functions)} functions, {len(an.jump_tables)} jump tables ({time.time() - t:.1f}s)")

    os.makedirs(args.out, exist_ok=True)
    opts = emit.Options(**{k: (getattr(args, k) if getattr(args, k) is not None else
                               not args.plain and k not in emit.Options.OPT_IN)
                           for k in emit.Options.NAMES})
    summary = None
    if opts.trust_abi or opts.flags_locals:
        summary = abi.summarize(an)
        print(f"abi: {sum(1 for f in summary.info.values() if f.livein_x or f.np_x or f.livein_v or f.np_v)} "
              f"functions outside the calling convention, {sum(1 for f in summary.info.values() if f.flags_in)} "
              f"read NZCV on entry ({time.time() - t:.1f}s)")
    print(f"options: {opts}")
    e = emit.Emitter(an, prefix=name, opts=opts, abi=summary)
    if args.dispatched:
        with open(args.dispatched) as f:
            for line in f:
                word = line.split("#", 1)[0].split()
                if word:
                    e.dispatched.add(int(word[0], 0))
        print(f"dispatched: {len(e.dispatched)} functions called through the table")
    funcs = an.functions
    if args.only:
        want = {int(x, 16) for x in args.only}
        funcs = [f for f in funcs if f.start in want]

    with open_if_changed(os.path.join(args.out, "funcs.h")) as h:
        # --base is an address in the reference layout (modules at 0x40_0000_0000); the build's NX_BASE (nx/cpu.h,
        # per host) moves all modules together, so the same generated code serves every platform.
        h.write(f"#pragma once\n#include <nx/cpu.h>\n\n#undef NXB\n#define NXB (NX_BASE + {base - REF_BASE:#x}ull)\n\n")
        for f in an.functions:
            h.write(f"void {e.fn(f.start)}(nx::CPU& c);\n")

    step = [0]

    def progress(done, total):
        if done * 10 // total > step[0] or done == total:
            step[0] = done * 10 // total
            print(f"  emitted {done}/{total} files ({time.time() - t:.0f}s)", flush=True)

    print(f"emitting on {workers.jobs} process{'es' if workers.jobs > 1 else ''}", flush=True)
    written = files.write_all(e, funcs, args.out, workers, progress)

    write_table(os.path.join(args.out, "table.cpp"), m, an, e, name, base)

    with open(os.path.join(args.out, "report.txt"), "w") as out:
        out.write(f"functions {len(funcs)}, handled {e.handled}, unhandled {sum(e.unhandled.values())}\n")
        out.write(f"jump tables {len(an.jump_tables)}, unresolved br (indirect tail calls) {len(an.unresolved_br)}\n\n")
        for mn, n in e.unhandled.most_common():
            out.write(f"{n:8} {mn}\n")
    print(f"done: {len(written)} files, handled {e.handled}, unhandled {sum(e.unhandled.values())} "
          f"({time.time() - t:.0f}s)")
    for mn, k in e.unhandled.most_common(30):
        print(f"  {k:7} {mn}")


REF_BASE = 0x4000000000  # where --base addresses are measured from (NX_BASE of the reference layout)


def write_table(path, m, an, e, name, base):
    with open_if_changed(path) as out:
        out.write('#include "funcs.h"\n#include <nx/module.h>\n\n')
        out.write("static const nx::FuncEntry funcs[] = {\n")
        for f in an.functions:
            out.write(f"    {{{f.start:#x}, {e.fn(f.start)}}},\n")
        out.write("};\n\n")
        out.write("static const nx::Reloc relocs[] = {\n")
        for r in m.relocs:
            out.write(f"    {{{r.offset:#x}, {r.type}, {r.sym}, {r.addend}ll}},\n")
        out.write("};\n\n")
        out.write("static const nx::Symbol symbols[] = {\n")
        for s in m.symbols:
            out.write(f"    {{{cstr(s.name)}, {s.value:#x}, {s.size}, {s.type}, {s.bind}, {int(s.imported)}}},\n")
        out.write("};\n\n")
        ia = ", ".join(f"{a:#x}" for a in m.init_array + [0])
        fa = ", ".join(f"{a:#x}" for a in m.fini_array + [0])
        out.write(f"static const uint64_t init_array[] = {{{ia}}};\n")
        out.write(f"static const uint64_t fini_array[] = {{{fa}}};\n\n")
        out.write(f"extern const nx::ModuleInfo nx_module_{name} = {{\n")
        out.write(f"    {cstr(name)}, NX_BASE + {base - REF_BASE:#x}ull,\n")
        out.write(f"    {m.text[0]:#x}, {m.text[1]:#x}, {m.ro[0]:#x}, {m.ro[1]:#x}, "
                  f"{m.data[0]:#x}, {m.data[1]:#x}, {m.bss[0]:#x}, {m.bss[1]:#x},\n")
        out.write(f"    funcs, {len(an.functions)},\n")
        out.write(f"    relocs, {len(m.relocs)},\n")
        out.write(f"    symbols, {len(m.symbols)},\n")
        out.write(f"    init_array, {len(m.init_array)}, fini_array, {len(m.fini_array)},\n")
        out.write(f"    {getattr(m, 'frame_step_offset', 0):#x},\n")
        out.write("};\n")


if __name__ == "__main__":
    main()
