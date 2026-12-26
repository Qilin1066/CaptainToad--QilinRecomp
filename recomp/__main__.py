"""Recompile an NSO module to C++.

Usage: python -m recomp <module.nso> <out dir> --name main --base 0x4000000000 [--only 0xADDR ...] [--jobs N]
       [--stamp FILE] [--reach full|short] [--with OTHER.nso ...]
       [--plain] [--no-locals] [--no-vlocals] [--no-flags-locals] [--no-lazy-flags] [--no-trust-abi] [--no-fast-fp]
       [--no-call-heavy-plain] [--no-simd] [--inline-dispatch]

The optimisations (emit.Options) are on by default; --plain turns them all off (every register in nx::CPU, the
form to compare against when one is suspected), and each --no-<name> turns one off. --inline-dispatch (indirect
calls through nx::dispatch_modules, which the runtime fills) is off unless asked for.

--reach short leaves out the functions that neither the program's other modules (--with), the runtime nor this module can
reach (recomp/reach.py), about a third of Captain Toad's code. The module's table lists them: the runtime names one that
is called all the same. --reach full, the default, writes every function. The stamp holds the choice.

Writes (all symbols are prefixed with the module name, so several modules link into one program):
  funcs.h         NXB (the module's load address) for every file (each declares the functions it calls)
  table.cpp       nx::ModuleInfo: guest offset -> function, relocations, symbols, init arrays, segments
  code_NNN.cpp    the functions, split into translation units (written on --jobs processes, recomp/files.py)
  report.txt      coverage: unhandled instructions, unresolved indirect branches, unresolved jump tables by name
"""
import argparse
import os
import sys
import time

from . import abi, analysis, emit, files, liveness, nso, reach
from .files import INSNS_PER_FILE, MARKER, open_if_changed  # noqa: F401 (tools/bench/lift_bench.py's MARKER)


def cstr(s):
    escaped = []
    for ch in s:
        if ch in '"\\':
            escaped.append("\\" + ch)
        elif ord(ch) < 32 or ord(ch) == 127:
            escaped.append(f"\\{ord(ch):03o}")
        else:
            escaped.append(ch)
    return '"' + "".join(escaped) + '"'


def read_dispatched(path):
    offsets = set()
    with open(path, encoding="utf-8-sig") as f:
        for number, line in enumerate(f, 1):
            words = line.split("#", 1)[0].split()
            if not words:
                continue
            try:
                offset = int(words[0], 0)
            except ValueError:
                offset = -1
            if not 0 <= offset <= 0xffffffffffffffff:
                raise ValueError(f"{path}:{number}: expected an unsigned module offset")
            if offset % 4:
                raise ValueError(f"{path}:{number}: module offset must be aligned to 4 bytes")
            offsets.add(offset)
    return offsets


def main():
    for stream in (sys.stdout, sys.stderr):  # (a pipe on Windows takes the PC's code page: a folder named in other
        if hasattr(stream, "reconfigure"):   # letters ended the program. Its reader, the launcher, takes UTF-8.)
            stream.reconfigure(encoding="utf-8", errors="backslashreplace")
    ap = argparse.ArgumentParser()
    ap.add_argument("nso")
    ap.add_argument("out")
    ap.add_argument("--name", default="main")
    ap.add_argument("--base", default="0x4000000000")
    ap.add_argument("--only", nargs="*", default=None, help="only these function addresses (debug)")
    ap.add_argument("--dispatched", default=None,
                    help="file of module offsets (first word of each line; # comments) whose direct calls go "
                         "through the dispatch table, so the runtime can take them over")
    ap.add_argument("--reach", choices=("full", "short"), default="full",
                    help="full (default): every function; short: without those that nothing can reach (needs --with)")
    ap.add_argument("--with", dest="others", nargs="+", default=[], metavar="NSO",
                    help="the program's other modules, which --reach short asks what they reach")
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
    if not 0 <= base <= 0xffffffffffffffff:
        ap.error("--base takes an unsigned 64-bit address")
    args.base = base  # identical numeric addresses have identical stamp inputs
    if not args.name.isidentifier():
        ap.error("--name takes a valid identifier")
    if args.only:
        try:
            args.only = sorted({int(value, 16) for value in args.only})
        except ValueError:
            ap.error("--only takes hexadecimal function offsets")
        if args.only[0] < 0 or args.only[-1] > 0xffffffffffffffff:
            ap.error("--only takes unsigned 64-bit function offsets")
    if not os.path.isfile(args.nso):
        ap.error(f"no module at {args.nso}: give the extracted exefs/main or exefs/sdk")
    if args.dispatched and not os.path.isfile(args.dispatched):
        ap.error(f"no --dispatched file at {args.dispatched}")
    for other in args.others:
        if not os.path.isfile(other):
            ap.error(f"no module at {other} (--with)")
    if args.reach == "full":
        args.others = []  # (not read: the lift doesn't depend on them)
    elif not args.others:
        ap.error("--reach short needs the program's other modules (--with)")
    elif args.only:
        ap.error("--reach short and --only exclude each other")
    if args.jobs is not None and args.jobs < 1:
        ap.error("--jobs takes 1 or more")
    name = args.name

    t = time.perf_counter()
    made_from = None
    if args.stamp:
        stamp = os.path.realpath(args.stamp)
        read = ([args.dispatched] if args.dispatched else []) + args.others
        source_paths = [args.nso] + read
        if any(stamp == os.path.realpath(source) for source in source_paths):
            ap.error("--stamp must be separate from the modules and dispatch list")
        output = os.path.realpath(args.out)
        try:
            inside_output = os.path.commonpath((output, stamp)) == output
        except ValueError:  # paths on distinct Windows drives
            inside_output = False
        if inside_output:
            ap.error("--stamp must be outside the generated output folder")
        settings = {k: v for k, v in sorted(vars(args).items()) if k not in ("nso", "out", "jobs", "stamp", "dispatched", "others")}
        made_from = files.inputs(args.nso, settings, read)
        if files.up_to_date(args.stamp, made_from, args.out):
            print(f"{name}: lifted already from the same module by the same lifter ({time.perf_counter() - t:.1f}s)")
            return
    try:
        dispatched = read_dispatched(args.dispatched) if args.dispatched else set()
    except (OSError, ValueError) as err:
        ap.error(str(err))
    jobs = args.jobs if args.jobs else files.default_jobs()
    try:
        with files.Workers(jobs) as workers:  # (started now: they start up while the analysis runs)
            missing = lift(args, name, base, t, workers, dispatched, made_from)
            if missing:
                offsets = ", ".join(f"{address:#x}" for address in missing)
                ap.error(f"--only did not match function starts at {offsets}")
    except (OSError, ValueError) as err:
        ap.error(str(err))
    except MemoryError:
        sys.exit(f"{name}: out of memory while lifting: close other programs and try again")
    if made_from is not None:
        files.write_stamp(args.stamp, made_from, args.out)


def lift(args, name, base, t, workers, dispatched, made_from=None):
    def say(text):  # (each line with the module: two lifts may run at once)
        print(f"{name}: {text}", flush=True)

    m = nso.load(args.nso, name)
    an = analysis.analyze(m, say)
    say(f"analysis: {len(an.functions)} functions, {len(an.jump_tables)} jump tables ({time.perf_counter() - t:.1f}s)")

    funcs, left_out = an.functions, []
    if args.only:
        want = set(args.only)
        funcs = [f for f in funcs if f.start in want]
        missing = sorted(want.difference(f.start for f in funcs))
        if missing:
            return missing
    elif args.others:
        kept = reach.functions(an, [nso.load(other) for other in args.others], dispatched)
        every, funcs = an.functions, reach.leave_out(an, kept)
        left_out = sorted({f.start for f in every} - kept)
        code = [sum(f.end - f.start for f in some) for some in (every, funcs)]
        say(f"left out: {len(every) - len(funcs)} functions that nothing reaches, "
              f"{100 * (code[0] - code[1]) / max(code[0], 1):.1f} % of the code ({time.perf_counter() - t:.1f}s)")

    os.makedirs(args.out, exist_ok=True)
    opts = emit.Options(**{k: (getattr(args, k) if getattr(args, k) is not None else
                               not args.plain and k not in emit.Options.OPT_IN)
                           for k in emit.Options.NAMES})
    summary = None
    if opts.trust_abi or opts.flags_locals:
        summary = abi.summarize(an)
        say(f"abi: {sum(1 for f in summary.info.values() if f.livein_x or f.np_x or f.livein_v or f.np_v)} "
              f"functions outside the calling convention, {sum(1 for f in summary.info.values() if f.flags_in)} "
              f"read NZCV on entry ({time.perf_counter() - t:.1f}s)")
    if opts.live_calls and opts.trust_abi:
        summary.live = liveness.solve(an, frozenset(dispatched))
        say(f"registers alive at calls and returns ({time.perf_counter() - t:.1f}s)")
    say(f"options: {opts}")
    e = emit.Emitter(an, prefix=name, opts=opts, abi=summary)
    if args.dispatched:
        e.dispatched.update(dispatched)
        say(f"dispatched: {len(e.dispatched)} functions called through the table")
    with open_if_changed(os.path.join(args.out, "funcs.h")) as h:
        # --base is an address in the reference layout (modules at 0x40_0000_0000); the build's NX_BASE (nx/cpu.h,
        # per host) moves all modules together, so the same generated code serves every platform.
        h.write(f"#pragma once\n#include <nx/cpu.h>\n\n#undef NXB\n#define NXB (NX_BASE + {base - REF_BASE:#x}ull)\n\n")

    step = [0]

    def progress(done, total):
        if done * 10 // total > step[0] or done == total:
            step[0] = done * 10 // total
            say(f"emitted {done}/{total} files ({time.perf_counter() - t:.0f}s)")

    say(f"emitting on {workers.jobs} process{'es' if workers.jobs > 1 else ''}")
    cut_off = files.Written(args.stamp, made_from) if made_from is not None else None
    try:
        written = files.write_all(e, funcs, args.out, workers, progress, cut_off)
    finally:
        if cut_off:
            cut_off.close()

    write_table(os.path.join(args.out, "table.cpp"), m, an.functions if args.only else funcs, e, name, base, left_out)

    lines = [f"functions {len(funcs)}, handled {e.handled}, unhandled {sum(e.unhandled.values())}\n",
             f"jump tables {len(an.jump_tables)}, unresolved br (indirect tail calls) {len(an.unresolved_br)}\n\n"]
    tables = [f"{br:#x} in {f.name or 'the function'} ({f.start:#x})" for br, f in analysis.unresolved_tables(an)]
    lines.extend(f"unresolved jump table at {table}\n" for table in tables)
    lines.extend(f"{n:8} {mn}\n" for mn, n in e.unhandled.most_common())
    files.write_if_changed(os.path.join(args.out, "report.txt"), "".join(lines), with_marker=False)
    say(f"done: {len(written)} files, handled {e.handled}, unhandled {sum(e.unhandled.values())} "
          f"({time.perf_counter() - t:.0f}s)")
    for table in tables:
        say(f"unresolved jump table at {table}: the game would stop there")
    for mn, k in e.unhandled.most_common(30):
        say(f"{k:7} {mn}")
    return []


REF_BASE = 0x4000000000  # where --base addresses are measured from (NX_BASE of the reference layout)


def write_table(path, m, functions, e, name, base, left_out=()):
    with open_if_changed(path) as out:
        out.write('#include "funcs.h"\n#include <nx/module.h>\n\n')
        for f in functions:
            out.write(f"void {e.fn(f.start)}(nx::CPU& c);\n")
        out.write("\n")
        out.write("static const nx::FuncEntry funcs[] = {\n")
        for f in functions:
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
        if left_out:  # (--reach short)
            out.write("static const uint32_t left_out[] = {\n")
            for k in range(0, len(left_out), 12):
                out.write("    " + " ".join(f"{a:#x}," for a in left_out[k:k + 12]) + "\n")
            out.write("};\n\n")
        out.write(f"extern const nx::ModuleInfo nx_module_{name} = {{\n")
        out.write(f"    {cstr(name)}, NX_BASE + {base - REF_BASE:#x}ull,\n")
        out.write(f"    {m.text[0]:#x}, {m.text[1]:#x}, {m.ro[0]:#x}, {m.ro[1]:#x}, "
                  f"{m.data[0]:#x}, {m.data[1]:#x}, {m.bss[0]:#x}, {m.bss[1]:#x},\n")
        out.write(f"    funcs, {len(functions)},\n")
        out.write(f"    relocs, {len(m.relocs)},\n")
        out.write(f"    symbols, {len(m.symbols)},\n")
        out.write(f"    init_array, {len(m.init_array)}, fini_array, {len(m.fini_array)},\n")
        out.write(f"    {getattr(m, 'frame_step_offset', 0):#x},\n")
        out.write(f"    left_out, {len(left_out)},\n" if left_out else "    nullptr, 0,\n")
        out.write("};\n")


if __name__ == "__main__":
    main()
