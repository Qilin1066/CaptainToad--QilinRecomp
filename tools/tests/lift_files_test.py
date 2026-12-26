#!/usr/bin/env python3
"""Checks the lifter's output files (recomp/files.py) without game files: a module of the instruction forms of
tools/tests/switch_formats_test.py, one function each, written into files

1. on one process and on three: the same files, byte for byte, and the same counts;
2. again over files an earlier lift left (more of them): those this lift didn't write are removed, the others kept
   as they were (their times too, so their objects are taken from the cache);
3. recomp/reach.py keeps a function for each way of reaching it, and leaves out one that has none;
4. with --stamp's record: up to date after the lift, not after a file changed, one went missing, or the module or
   the settings changed.

Exit 0 when every check passes; skipped (and says so) without capstone."""
import ast
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
from unittest import mock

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


def check_analysis():
    from recomp import analysis, nso

    def analyze(words, frames):
        code = bytearray(struct.pack(f"<{len(words)}I", *words))
        module = nso.Module("fixture", code, (0, len(code)), (0, 0), (0, 0), (0, 0))
        with mock.patch.object(analysis.ehframe, "parse", return_value=frames):
            return analysis.analyze(module, lambda _: None)

    results = analyze([0x94000100, 0x14000003, 0xD65F03C0, 0xD503201F,
                       0xD65F03C0, 0xD503201F, 0xD61F0000, 0xD65F03C0],
                      [SimpleNamespace(start=0, size=8), SimpleNamespace(start=12, size=0),
                       SimpleNamespace(start=24, size=512)])
    check([(f.start, f.end) for f in results.functions] == [(0, 8), (16, 24), (24, 32)],
          "analysis promotes an internal branch, skips external calls and clips unwind bounds")
    check(results.unresolved_br == [24] and results.function_at(9) is None and results.function_at(28).start == 24,
          "branch reports and function lookup match the resolved ranges")
    chain = analyze([0x1400001F] + [0x17FFFFFF] * 31,
                    [SimpleNamespace(start=0, size=4), SimpleNamespace(start=4, size=124)])
    check([f.start for f in chain.functions] == list(range(0, 128, 4)),
          "long branch promotion chains reach a complete fixpoint")
    with mock.patch.object(analysis, "_jump_table", wraps=analysis._jump_table) as lookup:
        chain = analyze([0x1400001F] + [0x17FFFFFF] * 31 + [0xD61F0000],
                        [SimpleNamespace(start=0, size=4), SimpleNamespace(start=4, size=124),
                         SimpleNamespace(start=128, size=4)])
        stable = [call for call in lookup.call_args_list if call.args[2] == 128]
        check(chain.unresolved_br == [128] and len(stable) == 1,
              "analysis reuses a failed table lookup while its function bounds stay fixed")

    image = bytearray(64)
    struct.pack_into("<2i", image, 56, -4, 4)
    table_module = nso.Module("table", image, (0, 40), (56, 8), (0, 0), (0, 0))
    function = analysis.Function(0, 40)
    table_insns = {
        0: ("adr", "x0, #56"),
        4: ("cmp", "w1, #1"),
        8: ("b.hi", "#36"),
        12: ("ldr", "w2, [x0, w1, uxtw #2]"),
        16: ("adr", "x3, #32"),
        20: ("add", "x4, x3, w2, sxtw"),
        24: ("br", "x4"),
        28: ("ret", ""),
        32: ("ret", ""),
        36: ("ret", ""),
    }
    decoded = analysis.Analysis(table_module, table_insns)
    check(analysis._jump_table(decoded, function, 24) == [28, 36],
          "jump table offsets are sign extended even with an implicit zero shift")
    table_insns[4] = ("cmp", "w1, #2")
    check(analysis._jump_table(decoded, function, 24) is None,
          "a bounded table must have every entry in the image")
    # A table that isn't resolved is named; a call through a pointer isn't one.
    decoded.functions, decoded.unresolved_br = [function], [24]
    check([(br, f.start) for br, f in analysis.unresolved_tables(decoded)] == [(24, 0)], "an unresolved table is named")
    table_insns[20] = ("ldr", "x4, [x3, #8]")
    check(analysis.unresolved_tables(decoded) == [], "a call through a pointer is no table")
    table_insns[20] = ("add", "x4, x3, w2, sxtw")
    table_insns[8] = ("b.ne", "#36")
    table_insns[16] = ("b.hi", "#36")
    check(analysis._bound(decoded, function, 12, 1) is None,
          "table bounds ignore conditions after the load or after an unrelated conditional branch")


def check_reach():
    """Functions 16 bytes apart, each reached in its own way or not at all."""
    from recomp import analysis, nso, reach

    ret, nop = 0xD65F03C0, 0xD503201F
    functions = [
        [0x94000004, ret],               # 0x00 the start: bl 0x10
        [0x90000000, 0x94000003, ret],   # 0x10 adrp x0, page 0; bl 0x20
        [0x91010000, ret],               # 0x20 add x0, x0, #0x40: the other half of an address
        [ret],                           # 0x30 nobody
        [ret],                           # 0x40 only by that address
        [0x14000004, nop],               # 0x50 by a pointer in the data; b 0x60
        [ret],                           # 0x60
        [ret],                           # 0x70 a symbol that the other module names
        [ret],                           # 0x80 a symbol that nobody names
        [nop, nop, nop, nop],            # 0x90 taken over by the runtime; runs on into 0xa0
        [0x54000080, ret],               # 0xa0 b.eq 0xb0
        [0x10000080, ret],               # 0xb0 adr x0, 0xc0
        [ret],                           # 0xc0
        [0x97FFFFFC, ret],               # 0xd0 nobody, though it calls 0xc0
    ]
    words = [w for f in functions for w in f + [nop] * (4 - len(f))]
    code = bytearray(struct.pack(f"<{len(words)}I", *words))
    size = len(code)
    module = nso.Module("fixture", code + bytes(0x1000 - size), (0, size), (0, 0), (0, 0), (0, 0))
    function = 2
    module.symbols = [nso.Symbol("_Z5namedv", 0x70, 4, function, 1, 1), nso.Symbol("_Z7unnamedv", 0x80, 4, function, 1, 1)]
    module.relocs = [nso.Reloc(0x800, nso.R_AARCH64_RELATIVE, 0, 0x50)]
    other = nso.Module("other", bytearray(16), (0, 16), (0, 0), (0, 0), (0, 0))
    other.symbols = [nso.Symbol("_Z5namedv", 0, 0, function, 1, 0)]
    frames = [SimpleNamespace(start=16 * k, size=4 * max(len(f), 1)) for k, f in enumerate(functions)]
    with mock.patch.object(analysis.ehframe, "parse", return_value=frames):
        an = analysis.analyze(module, lambda _: None)
    everything = {f.start for f in an.functions}
    check(everything == set(range(0, size, 16)), "the fixture's functions are the ones it lists")
    kept = reach.functions(an, [other], {0x90})
    check(everything - kept == {0x30, 0x80, 0xD0}, "left out: exactly what nothing reaches "
          f"({', '.join(hex(a) for a in sorted(everything - kept))})")
    check(0x90 not in reach.functions(an, [other]) and 0xC0 not in reach.functions(an, [other]),
          "what only a function left out leads to is left out with it")


def check_abi():
    from recomp import abi, analysis

    functions, insns = [], {}
    for offset in range(0, 1600, 8):
        functions.append(analysis.Function(offset, offset + 8))
        insns[offset] = ("bl", f"#{offset + 8:#x}")
        insns[offset + 4] = ("ret", "")
    terminal = 1600
    functions.append(analysis.Function(terminal, terminal + 20))
    insns[terminal] = ("mov", "x19, x0")
    insns[terminal + 4] = ("str", "x19, [sp, #16]")
    insns[terminal + 8] = ("add", "x0, x20, x0")
    insns[terminal + 12] = ("csel", "x1, x1, x0, eq")
    insns[terminal + 16] = ("ret", "")

    guard = 0x2000
    functions.append(analysis.Function(guard, guard + 20))
    insns[guard] = ("str", "x19, [sp, #16]")
    insns[guard + 4] = ("mov", "x20, #1")
    insns[guard + 8] = ("cmp", "x0, #0")
    insns[guard + 12] = ("bl", f"#{terminal:#x}")
    insns[guard + 16] = ("ret", "")
    summary = abi.summarize(SimpleNamespace(functions=functions, insns=insns, plt={}))
    check(summary.livein(0, "x") == {20} and summary.clobbers(0, "x") == {19} and summary.flags_in(0),
          "callee-saved register and flag effects propagate through a long call chain")
    check(not summary.livein(guard, "x") and summary.clobbers(guard, "x") == {20} and not summary.flags_in(guard),
          "the guard's writes and saves suppress inherited effects while keeping its own clobber")


def check_nso(tmp):
    import lz4.block
    from recomp import nso
    from recomp.stats import instruction_counts

    text, ro, data = bytearray(0x40), bytearray(0xf0), bytearray(0x30)
    struct.pack_into("<I", text, 4, 0x10)
    struct.pack_into("<4siiiii", text, 0x10, b"MOD0", 0x140, 0x220, 0x250, 0, 0)
    ro[:9] = b"\0example\0"
    struct.pack_into("<IBBHQQ", ro, 0x28, 1, 0x12, 0, 0, 0, 0)
    struct.pack_into("<II", ro, 0x40, 1, 2)
    tags = [(nso.DT_STRTAB, 0x100), (nso.DT_STRSZ, 9), (nso.DT_SYMTAB, 0x110),
            (nso.DT_SYMENT, 24), (nso.DT_HASH, 0x140), (nso.DT_RELA, 0x210), (nso.DT_RELASZ, 24),
            (nso.DT_JMPREL, 0x210), (nso.DT_PLTRELSZ, 24), (nso.DT_NULL, 0)]
    for i, (tag, value) in enumerate(tags):
        struct.pack_into("<qQ", ro, 0x50 + i * 16, tag, value)
    struct.pack_into("<QQq", data, 0x10, 0x250, (1 << 32) | nso.R_AARCH64_JUMP_SLOT, 0)

    def blob():
        header = bytearray(nso.HEADER_SIZE)
        header[:4] = b"NSO0"
        struct.pack_into("<I", header, 0x0C, 2)
        struct.pack_into("<I", header, 0x3C, 0x30)
        packed = lz4.block.compress(ro, store_size=False)
        position = len(header)
        for i, (segment, stored, offset) in enumerate(((text, text, 0), (ro, packed, 0x100), (data, data, 0x200))):
            struct.pack_into("<III", header, 0x10 + i * 0x10, position, offset, len(segment))
            struct.pack_into("<I", header, 0x60 + 4 * i, len(stored) if i == 1 else 0)
            position += len(stored)
        return header + text + packed + data

    path = os.path.join(tmp, "sample.nso")
    valid = blob()
    with open(path, "wb") as f:
        f.write(valid)
    parsed = nso.load(path)
    check(parsed.ro == (0x100, len(ro)) and parsed.image[:len(text)] == text and
          parsed.image[0x100:0x100 + len(ro)] == ro, "mixed compressed and uncompressed segments decode exactly")
    check(parsed.eh_frame_hdr == (0, 0) and parsed.bss == (0x230, 0x30), "empty unwind metadata and BSS are handled")
    check(len(parsed.relocs) == 1 and nso.plt_imports(parsed) == {0x250: "example"},
          "the symbol-count table allows strings before symbols and overlapping relocation inventories are deduplicated")
    # The segments' own checksums, looked at where the header says so.
    summed = bytearray(valid)
    struct.pack_into("<I", summed, 0x0C, 2 | 0x38)
    for i, segment in enumerate((text, ro, data)):
        summed[0xA0 + 0x20 * i:0xC0 + 0x20 * i] = hashlib.sha256(segment).digest()
    with open(path, "wb") as f:
        f.write(summed)
    check(nso.load(path).image == parsed.image, "a module whose checksums are right is read")
    summed[-1] ^= 1
    with open(path, "wb") as f:
        f.write(summed)
    try:
        nso.load(path)
        check(False, "a module with a damaged byte must be refused")
    except ValueError as error:
        check("data segment isn't as the file's own checksum says" in str(error), f"a damaged byte is named: {error}")
    with open(path, "wb") as f:
        f.write(valid)
    report = os.path.join(tmp, "module report.txt")
    result = subprocess.run([sys.executable, "-m", "recomp.stats", path, report], cwd=ROOT,
                            capture_output=True, text=True, timeout=120, check=False)
    text_report = ""
    if os.path.isfile(report):
        with open(report, encoding="utf-8") as f:
            text_report = f.read()
    check(result.returncode == 0 and "plt/got imports 1" in text_report, "NSO stats publishes a complete report")
    bad_report = subprocess.run([sys.executable, "-m", "recomp.stats", path, path], cwd=ROOT,
                                capture_output=True, text=True, timeout=120, check=False)
    with open(path, "rb") as f:
        check(bad_report.returncode == 2 and f.read() == valid, "a stats output cannot overwrite its input module")

    bins, invalid_words = instruction_counts([(0, 4, "add", "v0.16b, v1.16b, v2.16b"),
                                               (4, 8, ".byte", "0"), (12, 4, "add", "x0, x1, x2")], 0, 18)
    check(bins == {"add.v": 1, "add": 1} and invalid_words == 3,
          "NSO stats counts undecoded bytes and distinguishes vector instructions")

    def invalid(contents, message):
        with open(path, "wb") as f:
            f.write(contents)
        try:
            nso.load(path)
        except ValueError as error:
            check(message in str(error), f"invalid NSO reports {message}")
        else:
            check(False, f"invalid NSO accepted: {message}")

    invalid(valid[:8], "truncated NSO header")
    invalid(valid[:-1], "segment is outside the file")
    overlapping = bytearray(valid)
    struct.pack_into("<I", overlapping, 0x24, 0)
    invalid(overlapping, "segments overlap")
    ro[8] = ord("!")
    invalid(blob(), "terminating NUL")


def check_unwind():
    from recomp import ehframe

    image = bytearray(0x100)
    hdr, cie, fde = 0x40, 0x60, 0x80
    image[hdr:hdr + 4] = bytes((1, ehframe.DW_EH_PE_omit, ehframe.DW_EH_PE_udata4, ehframe.DW_EH_PE_udata4))
    struct.pack_into("<IIIII", image, hdr + 4, 2, 4, fde, 4, fde)
    body = b"\x00\x00\x00\x00\x04zR\0\x08\0\x01\x78\x1e\x01\x03"
    struct.pack_into("<I", image, cie, len(body))
    image[cie + 4:cie + 4 + len(body)] = body
    struct.pack_into("<IIII", image, fde, 12, fde + 4 - cie, 4, 20)
    module = SimpleNamespace(image=image, eh_frame_hdr=(hdr, 24))
    records = ehframe.parse(module)
    check([(record.start, record.size) for record in records] == [(4, 20)],
          "version 4 unwind records and repeated table entries are parsed")

    def invalid(description):
        try:
            ehframe.parse(module)
        except ValueError:
            return
        check(False, description)

    struct.pack_into("<I", image, hdr + 4, 40)
    invalid("a table count larger than the unwind header is rejected")
    struct.pack_into("<I", image, hdr + 4, 2)
    struct.pack_into("<I", image, fde, 8)
    invalid("truncated FDE pointers cannot read into the next record")
    struct.pack_into("<I", image, fde, 12)
    image[cie + 4 + len(body) - 2] = 20
    invalid("CIE augmentation cannot extend beyond its record")


def main():
    try:
        import capstone  # noqa: F401
    except ImportError as e:
        print(f"skip: lifter ({e})")
        return 0
    from recomp import emit, files
    from recomp.__main__ import cstr, read_dispatched
    check_analysis()
    check_reach()
    check_abi()
    check_unwind()
    an = build()
    files.INSNS_PER_FILE = 20  # ten functions a file (the split is the parent's: workers only emit)
    plan = files.plan(an.functions)
    check(len(plan) > 3 and sum(len(p) for p in plan) == len(an.functions) and
          [i for p in plan for i in p] == list(range(len(an.functions))), "plan: every function once, in order")

    tmp = tempfile.mkdtemp(prefix="lift_files_")
    try:
        check_nso(tmp)
        one, three = os.path.join(tmp, "one"), os.path.join(tmp, "three[threads]")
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

        # Workers ended from outside part way (Android does so when memory is short): the lift goes on, with those that
        # are left and with none.
        for survivors in (1, 0):
            lone = os.path.join(tmp, f"lone{survivors}")
            os.makedirs(lone)
            e = emit.Emitter(an, prefix="t")
            with files.Workers(3) as workers:
                for process in workers.running[survivors:]:
                    process.kill()
                files.write_all(e, an.functions, lone, workers)
            check(read_all(one) == read_all(lone) and (e.handled, dict(e.unhandled)) == counts[1],
                  f"the same files with {survivors} of 3 workers left")
        # A lift that was cut off after two files (the phone ended it) goes on from there: the same files, the same counts,
        # and nothing written twice; one that changed since is written again, and other inputs begin anew.
        cut, stamp = os.path.join(tmp, "cut"), os.path.join(tmp, "cut.stamp")
        os.makedirs(cut)
        write, calls = files.write_code, []

        def counted(e, funcs, out, k, members, end=None):
            if len(calls) == end:
                raise KeyboardInterrupt
            calls.append(k)
            return write(e, funcs, out, k, members)

        def lift(made, end=None):
            calls.clear()
            e, record = emit.Emitter(an, prefix="t"), files.Written(stamp, made)
            try:
                with mock.patch.object(files, "write_code", lambda *task: counted(*task, end)):
                    files.write_all(e, an.functions, cut, None, None, record)
            except KeyboardInterrupt:
                pass
            finally:
                record.close()
            return list(calls), (e.handled, dict(e.unhandled))

        check(lift("a", 2)[0] == [0, 1], "a lift cut off after two files")
        with open(stamp + ".part", "a") as f:
            f.write('["code_002.cpp", "ab')  # (the line it was at)
        with open(os.path.join(cut, files.file_name(1)), "a") as f:
            f.write("// changed\n")
        again, total = lift("a")
        check(again == [1] + list(range(2, len(plan))) and total == counts[1] and read_all(cut) == read_all(one),
              f"the lift goes on from the files it has: wrote {again}")
        check(lift("a")[0] == [] and len(lift("b")[0]) == len(plan), "another module's or lifter's files are written anew")
        with files.Workers(2) as workers:
            record = files.Written(stamp, "a")
            files.write_all(emit.Emitter(an, prefix="t"), an.functions, cut, workers, None, record)
            record.close()
        check(lift("a")[0] == [] and read_all(cut) == read_all(one), "what the workers wrote is recorded too")
        # What goes wrong in a worker is said by the lift.
        with files.Workers(2) as workers:
            try:
                files.write_all(emit.Emitter(an, prefix="t"), an.functions, os.path.join(tmp, "no such folder"), workers)
                check(False, "a worker's error reaches the lift")
            except OSError:
                pass

        # An earlier lift's files: more of them (a different split), one of them stale.
        extra = [files.file_name(len(plan) + k) for k in range(3)]
        for name in extra:
            with open(os.path.join(three, name), "w") as f:
                f.write(files.MARKER + "stale\n")
        with open(os.path.join(three, "code_x.cpp"), "w") as f:
            f.write("not the lifter's\n")
        handwritten = "code_50000.cpp"
        with open(os.path.join(three, handwritten), "w") as f:
            f.write("handwritten\n")
        first = os.path.join(three, files.file_name(0))
        os.utime(first, (1_000_000_000, 1_000_000_000))
        state_files = []
        mkstemp = tempfile.mkstemp

        def remember(**kwargs):
            result = mkstemp(**kwargs)
            if kwargs.get("prefix") == "recomp-":
                state_files.append(result[1])
            return result

        with files.Workers(2) as workers, mock.patch.object(tempfile, "mkstemp", side_effect=remember):
            files.write_all(emit.Emitter(an, prefix="t"), an.functions, three, workers)
        check(state_files and not any(os.path.exists(path) for path in state_files),
              "this lift removes the analysis handed to its workers")
        left = sorted(os.listdir(three))
        check(not any(n in left for n in extra), f"stale files removed: {left}")
        check("code_x.cpp" in left, "a file not named code_NNN.cpp is left alone")
        check(handwritten in left, "a numbered file without the generated marker is left alone")
        os.remove(os.path.join(three, "code_x.cpp"))
        os.remove(os.path.join(three, handwritten))
        check(read_all(one) == read_all(three), "the rewrite gives the same files")
        check(os.stat(first).st_mtime == 1_000_000_000, "an unchanged file is not rewritten")
        before = read_all(three)
        with mock.patch.object(files.os, "replace", side_effect=OSError("rename interrupted")):
            try:
                files.write_if_changed(first, "// updated\n")
            except OSError:
                pass
        check(read_all(three) == before, "a failed generated source replacement preserves the previous file")
        sharing = PermissionError("synthetic sharing violation")
        sharing.winerror = 32
        real_replace = os.replace
        attempts = []

        def replace_on_retry(source, path):
            attempts.append(path)
            if len(attempts) == 1:
                raise sharing
            real_replace(source, path)

        with mock.patch.object(os, "replace", side_effect=replace_on_retry):
            files.write_if_changed(first, "// updated\n")
        check(len(attempts) == 2 and read_all(three)[os.path.basename(first)].endswith(b"// updated\r\n" if os.name == "nt"
              else b"// updated\n"), "a temporary sharing violation can be retried")

        # --stamp's record.
        nso = os.path.join(tmp, "module.nso")
        with open(nso, "wb") as f:
            f.write(an.module.image)
        stamp = os.path.join(tmp, "lift.stamp")
        made = files.inputs(nso, {"name": "t"})
        check(not files.up_to_date(stamp, made, one), "no stamp: not up to date")
        with open(stamp + ".tmp", "w") as f:
            f.write("existing sibling")
        files.write_stamp(stamp, made, one)
        with open(stamp + ".tmp") as f:
            check(f.read() == "existing sibling", "the stamp leaves an existing sibling temporary alone")
        with open(os.path.join(one, ".qilin-lift-abc012_.tmp"), "w") as f:
            f.write("interrupted generated write")
        check(files.up_to_date(stamp, files.inputs(nso, {"name": "t"}), one), "stamp: up to date")
        check(not files.up_to_date(stamp, files.inputs(nso, {"name": "u"}), one), "other settings: not up to date")
        with open(os.path.join(one, files.file_name(1)), "a") as f:
            f.write("// changed\n")
        check(not files.up_to_date(stamp, made, one), "a changed file: not up to date")
        files.write_stamp(stamp, made, one)
        os.remove(os.path.join(one, files.file_name(2)))
        with mock.patch.object(files, "_sha256", wraps=files._sha256) as checksum:
            check(not files.up_to_date(stamp, made, one) and checksum.call_count == 0,
                  "a missing output skips unnecessary content checks")
        files.write_stamp(stamp, made, one)
        with open(nso, "ab") as f:
            f.write(b"\0")
        check(not files.up_to_date(stamp, files.inputs(nso, {"name": "t"}), one), "another module: not up to date")
        files.remove_stamp(stamp)
        check(not os.path.exists(stamp), "remove_stamp")

        dispatch_a = os.path.join(one, "dispatch.txt")
        dispatch_b = os.path.join(three, "dispatch.txt")
        with open(dispatch_a, "w", encoding="utf-8-sig") as f:
            f.write("0x40 # some function\n0x10\n0x40\n")
        with open(dispatch_b, "w", encoding="utf-8") as f:
            f.write("invalid\n")
        check(read_dispatched(dispatch_a) == {0x40, 0x10}, "dispatch offsets accept BOM, comments and duplicate entries")
        made = files.inputs(nso, {"name": "t"}, [dispatch_a, dispatch_b])
        check(len(made["files"]) == 2, "same-named additional inputs each affect the stamp")
        check(cstr('one\ntwo"\\\x01') == '"one\\012two\\"\\\\\\001"', "control bytes and quotes are escaped in C++")

        def bad_options(*args):
            return subprocess.run([sys.executable, "-m", "recomp", nso, one, *args], cwd=ROOT,
                                  capture_output=True, text=True, timeout=120, check=False)

        for args, reason in [
            (("--stamp", nso), "--stamp must be separate"),
            (("--stamp", os.path.join(one, "stamp")), "--stamp must be outside"),
            (("--name", "bad-name"), "--name takes"),
            (("--base", "-1"), "--base takes"),
            (("--only", "oops"), "--only takes"),
            (("--with", os.path.join(three, "missing")), "no module at"),
            (("--reach", "short"), "--reach short needs"),
            (("--reach", "short", "--with", nso, "--only", "0"), "exclude each other"),
            (("--reach", "some"), "invalid choice"),
            (("--dispatched", dispatch_b), ":1: expected an unsigned module offset"),
        ]:
            result = bad_options(*args)
            check(result.returncode == 2 and reason in result.stderr, f"{args[0]} rejected before lifting")
        check(os.path.isfile(nso), "bad stamp options preserve the original module")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print(f"lift files: {len(an.functions)} functions in {len(plan)} files")
    print("ok" if not failures else f"{len(failures)} failed")
    return 1 if failures else 0


if __name__ == "__main__":  # (the workers import this file again: spawn)
    sys.exit(main())
