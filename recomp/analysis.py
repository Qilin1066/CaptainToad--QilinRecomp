"""Whole-module analysis: functions, PLT stubs, jump tables.

Works on capstone's lite disassembly (mnemonic + operand string), which is fast enough for the whole text.
"""
import bisect
import re
from dataclasses import dataclass, field
from operator import attrgetter

import capstone

from . import ehframe, nso

BRANCH_OUT = {"b", "bl", "cbz", "cbnz", "tbz", "tbnz"}
IMM = re.compile(r"#(-?0x[0-9a-f]+|-?\d+)")
LOW_BITS = ("#0xff", "#0xffff")
TABLE_EXTEND = re.compile(r"(lsl|sxtw|uxtw)(?: #(\d+))?")
FUNCTION_START = attrgetter("start")


def _imm(s):
    return int(s, 0)


def _regno(r):
    """x9 / w9 -> 9; sp/xzr etc -> name."""
    r = r.strip()
    if r in ("fp", "x29", "w29"):
        return 29
    if r in ("lr", "x30", "w30"):
        return 30
    return int(r[1:]) if r[:1] in ("x", "w") and r[1:].isdecimal() else r


def _ops(op_str):
    """Split an operand string on top-level commas (keeps [..] and {..} together)."""
    if "[" not in op_str and "{" not in op_str:
        parts = [part.strip() for part in op_str.split(",")]
        if not parts[-1]:
            parts.pop()
        return parts
    out, depth, cur = [], 0, ""
    for ch in op_str:
        if ch in "[{":
            depth += 1
        elif ch in "]}":
            depth -= 1
        if ch == "," and depth == 0:
            out.append(cur.strip())
            cur = ""
        else:
            cur += ch
    if cur.strip():
        out.append(cur.strip())
    return out


# Mnemonics whose first operand is not a destination register.
NO_DEST = {"str", "strb", "strh", "stur", "sturb", "sturh", "stp", "stlr", "stlrb", "stlrh", "st1", "st2", "st3", "st4",
           "cmp", "cmn", "tst", "fcmp", "fcmpe", "ccmp", "ccmn", "fccmp", "b", "bl", "br", "blr", "ret", "cbz", "cbnz",
           "tbz", "tbnz", "prfm", "nop", "udf", "brk", "svc", "msr", "dmb", "dsb", "isb", "clrex", "hint"}


@dataclass
class Function:
    start: int
    end: int
    fde: bool = False
    name: str = ""


@dataclass
class Analysis:
    module: nso.Module
    insns: dict  # addr -> (mnemonic, op_str)
    functions: list = field(default_factory=list)  # sorted by start
    plt: dict = field(default_factory=dict)  # stub addr -> import name
    got_imports: dict = field(default_factory=dict)  # got slot -> import name
    jump_tables: dict = field(default_factory=dict)  # br addr -> sorted target list
    names: dict = field(default_factory=dict)  # addr -> symbol name
    unresolved_br: list = field(default_factory=list)

    def function_at(self, addr):
        i = bisect.bisect_right(self.functions, addr, key=FUNCTION_START) - 1
        return self.functions[i] if i >= 0 and addr < self.functions[i].end else None


def analyze(m, log=print):
    cs = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
    cs.skipdata = True
    t0, tn = m.text
    insns = {}
    one = {}  # the same text again is the same object: most of it is, and it is most of the memory
    # A piece at a time: capstone holds some 250 bytes for each instruction of what it is given, until the last is read.
    for piece in range(t0, t0 + tn, 0x10000):
        for a, _, mn, op in cs.disasm_lite(bytes(m.image[piece:min(piece + 0x10000, t0 + tn)]), piece):
            if mn != ".byte":
                text = (mn, op)
                insns[a] = one.setdefault(text, text)
    del one
    an = Analysis(m, insns)
    text_end = t0 + tn

    an.got_imports = nso.plt_imports(m)
    for s in m.symbols:
        if s.name and not s.imported and m.in_text(s.value):
            an.names[s.value] = s.name

    # PLT stubs: adrp x16, page / ldr x17, [x16, #off] / add x16, x16, #off / br x17
    for a, (mn, op) in insns.items():
        if mn == "adrp" and op.startswith("x16,"):
            nxt = [insns.get(a + 4 * k, ("", "")) for k in (1, 2, 3)]
            if nxt[0][0] == "ldr" and nxt[0][1].startswith("x17, [x16") and nxt[2] == ("br", "x17"):
                page = _imm(IMM.search(op).group(1))
                off = IMM.search(nxt[0][1])
                got = page + (_imm(off.group(1)) if off else 0)
                an.plt[a] = an.got_imports.get(got, f"got_{got:x}")

    # Seeds.
    fdes = [f for f in ehframe.parse(m) if f.size > 0 and t0 <= f.start < text_end]
    entries = {f.start for f in fdes} | set(an.plt) | set(an.names)
    entries |= {a for a in m.init_array + m.fini_array if t0 <= a < text_end}
    for r in m.relocs:
        if r.type == nso.R_AARCH64_RELATIVE and t0 <= r.addend < text_end and r.addend in insns:
            entries.add(r.addend)
    branches = {}
    indirect = []
    for a, (mn, op) in insns.items():
        if mn == "br":
            branches[a] = None
            indirect.append(a)
        elif mn in BRANCH_OUT or mn.startswith("b."):
            immediates = IMM.findall(op)
            if not immediates:
                continue
            target = _imm(immediates[-1])
            if mn == "bl":
                if t0 <= target < text_end:
                    entries.add(target)
            elif target in insns:
                branches[a] = target
        elif mn == "adr":
            t = _imm(IMM.search(op).group(1))
            if t0 <= t < text_end and t in insns:
                if _looks_like_code_pointer(an, a):
                    entries.add(t)
    entries.add(t0) if t0 in insns else None
    fde_bounds = {f.start: min(f.start + f.size, text_end) for f in fdes}
    fde_starts = sorted(fde_bounds)
    sites = sorted(branches)
    log(f"  seeds: {len(fdes)} FDE, {len(an.plt)} PLT stubs, {len(entries)} entries")

    # Fixpoint: build ranges, resolve jump tables, promote out-of-range branch targets to entries.
    iteration = 0
    previous_tables = {}
    while True:
        an.functions = _ranges(an, sorted(entries), fde_starts, fde_bounds)
        an.jump_tables = {}
        current_tables = {}
        new = set()
        left = 0
        for f in an.functions:
            if f.start in an.plt:
                continue
            left = bisect.bisect_left(sites, f.start, left)
            if left == len(sites):
                break
            if sites[left] >= f.end:
                continue
            right = bisect.bisect_left(sites, f.end, left)
            for index in range(left, right):
                a = sites[index]
                t = branches[a]
                if t is None:
                    key = (f.start, f.end, a)
                    if key in previous_tables:
                        tg = previous_tables[key]
                    else:
                        tg = _jump_table(an, f, a)
                    current_tables[key] = tg
                    if tg is not None:
                        an.jump_tables[a] = tg
                elif not (f.start <= t < f.end) and t not in entries:
                    new.add(t)
        log(f"  pass {iteration}: {len(an.functions)} functions, {len(an.jump_tables)} jump tables, +{len(new)} entries")
        if not new:
            break
        previous_tables = current_tables
        entries |= new
        iteration += 1

    an.unresolved_br = [a for a in indirect if a not in an.jump_tables and not _in_plt(an, a)]
    return an


def unresolved_tables(an):
    """The indirect branches to an address computed as a jump table's is (a loaded entry added to an anchor) whose cases
    were not found: (branch, function), for the lift to name. Their cases are called as if they were functions, which
    stops the game there; the other unresolved branches are calls through a pointer, and right as they are."""
    found = []
    for br in an.unresolved_br:
        f = an.function_at(br)
        d = _find_def(an, f, br, _regno(an.insns[br][1])) if f else None
        if not d or d[1] != "add":
            continue
        for operand in d[2][1:3]:
            entry = None if operand.startswith("#") else _find_def(an, f, d[0], _regno(operand))
            if entry and entry[1].startswith("ldr") and len(entry[2]) > 1 and re.match(r"\[\w+, [xw]\d", entry[2][1]):
                found.append((br, f))
                break
    return found


def _in_plt(an, a):
    return any(s in an.plt for s in (a - 12, a - 8, a - 4, a))


def _looks_like_code_pointer(an, a):
    # adr used for jump-table anchors is followed by an add ..., lsl #2 into a br; those are not functions.
    for k in range(1, 4):
        mn, op = an.insns.get(a + 4 * k, ("", ""))
        if mn == "add" and "lsl #2" in op:
            return False
    return True


def _ranges(an, entries, fde_starts, fde_bounds):
    """Function ranges: FDE bounds when known, otherwise up to the next entry. Entries inside an FDE function
    become separate functions that run to that FDE's end (shared tails)."""
    t0, tn = an.module.text
    text_end = t0 + tn
    funcs = []
    for i, e in enumerate(entries):
        if e in an.plt:
            funcs.append(Function(e, e + 16))
            continue
        if e in fde_bounds:
            funcs.append(Function(e, fde_bounds[e], fde=True))
            continue
        # Inside an FDE function?
        j = bisect.bisect_right(fde_starts, e) - 1
        if j >= 0 and e < fde_bounds[fde_starts[j]]:
            funcs.append(Function(e, fde_bounds[fde_starts[j]]))
            continue
        nxt = entries[i + 1] if i + 1 < len(entries) else text_end
        k = bisect.bisect_right(fde_starts, e)
        if k < len(fde_starts):
            nxt = min(nxt, fde_starts[k])
        funcs.append(Function(e, nxt))
    for f in funcs:
        f.name = an.names.get(f.start, "")
    return funcs


def _find_def(an, f, before, reg):
    """Last instruction in f before `before` (linear, backwards) that writes register number `reg`."""
    a = before - 4
    while a >= f.start:
        mn, op = an.insns.get(a, ("", ""))
        if mn and mn not in NO_DEST:
            ops = _ops(op)
            if ops and _regno(ops[0]) == reg:
                return a, mn, ops
            # ldp writes two registers.
            if mn in ("ldp", "ldpsw") and len(ops) > 1 and _regno(ops[1]) == reg:
                return a, mn, ops
        a -= 4
    return None


def _const(an, f, before, reg, depth=0):
    """Constant value of `reg` at `before` if it comes from adrp[+add] / adr / mov."""
    if depth > 4:
        return None
    d = _find_def(an, f, before, reg)
    if not d:
        return None
    a, mn, ops = d
    if mn in ("adr", "adrp") and len(ops) == 2:
        imm = IMM.fullmatch(ops[1])
        return _imm(imm.group(1)) if imm else None
    if mn == "add" and len(ops) == 3 and ops[2].startswith("#") and _regno(ops[1]) != "sp":
        base = _const(an, f, a, _regno(ops[1]), depth + 1)
        return None if base is None else base + _imm(ops[2][1:])
    if mn == "mov" and len(ops) == 2:
        imm = IMM.fullmatch(ops[1])
        if imm:
            return _imm(imm.group(1))
        return _const(an, f, a, _regno(ops[1]), depth + 1)
    return None


def _jump_table(an, f, br):
    """Targets of a compressed clang jump table ending at `br`, or None."""
    m = an.module
    reg = _regno(an.insns[br][1])
    d = _find_def(an, f, br, reg)
    if not d or d[1] != "add" or len(d[2]) not in (3, 4):
        return None
    a_add, _, ops = d
    shift, extension = 0, None
    if len(ops) == 4:
        modifier = TABLE_EXTEND.fullmatch(ops[3])
        if not modifier:
            return None
        extension, amount = modifier.groups()
        shift = int(amount) if amount else 0
    # Either operand can be the loaded entry; the other one is the anchor (anchor + entry << shift).
    ld = anchor = near = None
    for entry_index, anchor_index in ((2, 1), (1, 2)):
        if anchor_index == 2 and (shift or extension in ("sxtw", "uxtw")):
            continue
        cand = _find_def(an, f, a_add, _regno(ops[entry_index]))
        if not cand or not cand[1].startswith("ldr") or len(cand[2]) < 2 or not cand[2][1].startswith("["):
            continue
        anchor = _const(an, f, a_add, _regno(ops[anchor_index]))
        if anchor is not None:
            ld = cand
            break
        near = near or (cand, _regno(ops[anchor_index]))
    if ld is None:
        # The entries are distances from the table itself, and its address was taken further away than _const looks.
        if near is None or not re.match(rf"\[[xw]{near[1]},", near[0][2][1]):
            return None
        ld = near[0]
    a_ld, ld_mn, ld_ops = ld
    size = {"ldrb": 1, "ldrh": 2, "ldrsb": 1, "ldrsh": 2, "ldrsw": 4, "ldr": 4}.get(ld_mn)
    if ld_mn == "ldr" and ld_ops[0].startswith("x"):
        size = 8
    signed = ld_mn in ("ldrsb", "ldrsh", "ldrsw")
    mem = re.match(r"\[(\w+)(?:, (\w+))?", ld_ops[1])
    if not size or not mem or not mem.group(2):
        return None
    base_reg = _regno(mem.group(1))
    idx = _regno(mem.group(2))
    count = _bound(an, f, a_ld, idx)

    def entries(table):
        """(targets, misses) of the table at `table`."""
        start = table if anchor is None else anchor
        # Without a bound, take every entry that lands on an instruction of this function (up to 256): a superset
        # only adds labels, while a missing target would be a call into the middle of the function at run time.
        limit = count if count is not None else 256
        available = (len(m.image) - table) // size
        if count is not None and available < limit:
            return [], limit
        out = []
        misses = 0
        for k in range(min(limit, available)):
            p = table + k * size
            v = int.from_bytes(m.image[p:p + size], "little", signed=signed)
            if extension in ("sxtw", "uxtw"):
                v &= 0xffffffff
                if extension == "sxtw" and v >= 0x80000000:
                    v -= 0x100000000
            t = start + (v << shift)
            if not (f.start <= t < f.end) or t not in an.insns:
                misses += 1
                if count is None and misses > 4:
                    break
                continue
            out.append(t)
        return out, misses

    table = _const(an, f, a_ld, base_reg)
    if table is not None and m.in_image(table):
        out, _ = entries(table)
        return sorted(set(out)) if out else None
    # The base register's last definition in address order is not a constant (control flow reaches the load from
    # another path: one game's main takes x24 from an adrp/add 0x5000 bytes earlier, the linear search found an
    # unrelated movk). With a known bound, try every constant the function puts in that register and keep one whose
    # entries all land on instructions of this function.
    if count is None:
        return None
    candidates = set()
    a = f.start
    while a < f.end:
        mn, op = an.insns.get(a, ("", ""))
        if mn in ("adrp", "adr", "add"):
            ops = _ops(op)
            if ops and _regno(ops[0]) == base_reg:
                c = _const(an, f, a + 4, base_reg)
                if c is not None and m.in_image(c):
                    candidates.add(c)
        a += 4
    # Several constants can pass that test (main+28b3bc: an add x24, x23, #0x90 as well as the real adrp/add), and
    # extra labels are harmless (a case only fires on its exact target), so the union of all of them is taken.
    found = set()
    for c in candidates:
        out, misses = entries(c)
        if out and misses == 0:
            found.update(out)
    return sorted(found) if found else None


def _bound(an, f, before, idx):
    """Number of table entries from `cmp idx, #N` + b.hi/b.hs before the load. The index may be a zero/sign
    extended copy of the compared register (and x8, x22, #0xffffffff / mov / uxtw / sxtw), or both may be the same
    low bits of a third (and w6, w5, #0xff; cmp w6, #5; b.hi; and x5, x5, #0xff)."""
    regs = {idx}
    low_bits = None  # the mask the index was taken through on the way back
    a = before - 4
    while a >= max(f.start, before - 4 * 40):
        mn, op = an.insns.get(a, ("", ""))
        ops = _ops(op)
        copy = (len(ops) >= 2 and ops[1].startswith(("x", "w")) and
                (mn in ("mov", "uxtw", "sxtw") or
                 (mn == "and" and len(ops) == 3 and ops[2] in ("#0xffffffff", "#4294967295"))))
        if copy and _regno(ops[0]) in regs:
            # Before this point the index lives in the source register.
            regs.discard(_regno(ops[0]))
            regs.add(_regno(ops[1]))
            a -= 4
            continue
        if mn == "and" and low_bits is None and len(ops) == 3 and ops[2] in LOW_BITS and _regno(ops[0]) in regs:
            regs = {_regno(ops[1])}
            low_bits = ops[2]
            a -= 4
            continue
        if low_bits and mn == "cmp" and len(ops) == 2 and ops[1].startswith("#"):
            # The same bits of the same register, taken right before: this compares the index.
            before_mn, before_op = an.insns.get(a - 4, ("", ""))
            taken = _ops(before_op)
            if (before_mn != "and" or len(taken) != 3 or taken[2] != low_bits or _regno(taken[0]) != _regno(ops[0]) or
                    _regno(taken[1]) not in regs):
                return None
        if mn == "cmp" and len(ops) == 2 and (low_bits or _regno(ops[0]) in regs) and ops[1].startswith("#"):
            n = _imm(ops[1][1:])
            # Find the branch that uses these flags; a cmp guarding anything else (b.ne, ...) is no bound.
            for site in range(a + 4, min(a + 24, before), 4):
                bm = an.insns.get(site, ("", ""))[0]
                if bm == "b.hi":
                    return n + 1
                if bm in ("b.hs", "b.cs"):
                    return n
                if bm.startswith("b.") or bm in ("cmp", "cmn", "tst", "ccmp", "ccmn", "fcmp", "fcmpe", "fccmp"):
                    break
            return None
        if mn and mn not in NO_DEST and ops and _regno(ops[0]) in regs:
            # The index was produced here (e.g. ldrb w8, [x27, #3]) with no bounds check after it: an older cmp of
            # the same register guards another value. One game's main lost a case to exactly that (the cmp
            # w8, #2 of a previous branch capped the table at 3 entries).
            return None
        a -= 4
    return None
