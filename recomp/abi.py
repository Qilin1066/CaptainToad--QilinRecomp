"""What each function does with the registers the calling convention says a callee keeps, for --trust-abi.

The generated code keeps guest registers in C++ locals (recomp/locals.py). At a call it writes the caller-saved ones
back to nx::CPU and reads them again after; the callee-saved ones (x19-x29, d8-d15) stay in their locals, because
a callee that follows the AArch64 procedure call standard leaves them as it found them. This pass finds the
functions that do not: code that reads a callee-saved register it has not written (a continuation entered in the
middle of another function, hand-written code) or writes one it never saved. A call to such a function writes
those registers back first and reads them again after. It also finds the functions that read NZCV before setting
it, so a call or tail call to one hands the flags over (--flags-locals).

The scan is linear in address order, which is exact for code that saves in its prologue and restores in its
epilogue; the results only ever add write-backs and reloads.
"""
import re
from collections import defaultdict, deque

from . import analysis

CSR_X = frozenset(range(19, 30))  # x19-x28 and the frame pointer
CSR_V = frozenset(range(8, 16))  # d8-d15

_REG = re.compile(r"\b(?:([xw])(\d+)|([bhsdqv])(\d+)(?:\.\w+)?|(fp))\b")
_MEM = re.compile(r"\[([^\]]*)\](!?)")
_IMM = re.compile(r"#(-?0x[0-9a-f]+|-?\d+)")
_NONE = (frozenset(), frozenset(), frozenset())
_CSR_NAMED = re.compile(r"\b(?:[xw](?:19|2\d)|fp|[bhsdqv](?:[89]|1[0-5]))\b")

FLAG_READERS = frozenset({
    "csel", "csinc", "csinv", "csneg", "cset", "csetm", "cinc", "cinv", "cneg", "fcsel", "ccmp", "ccmn", "fccmp",
    "fccmpe", "adc", "adcs", "sbc", "sbcs", "ngc", "ngcs"})
FLAG_WRITERS = frozenset({
    "adds", "subs", "cmp", "cmn", "tst", "ands", "bics", "adcs", "sbcs", "negs", "ngcs", "ccmp", "ccmn", "fcmp",
    "fcmpe", "fccmp", "fccmpe"})
# Destinations that are also read (insert, accumulate).
READS_DEST = frozenset({
    "movk", "bfi", "bfc", "bfxil", "bfm", "ins", "fmla", "fmls", "mla", "mls", "bsl", "bit", "bif", "umlal", "umlal2",
    "smlal", "smlal2", "umlsl", "umlsl2", "smlsl", "smlsl2", "sadalp", "uadalp", "ssra", "usra", "srsra", "ursra",
    "sri", "sli", "tbx", "xtn2", "shrn2", "rshrn2", "sqxtn2", "sqxtun2", "uqxtn2", "sqshrn2", "sqrshrn2",
    "sqshrun2", "sqrshrun2", "fcvtn2", "cas", "casa", "casl", "casal", "casb", "cash", "casab", "casah", "caslb",
    "caslh", "casalb", "casalh", "casp", "caspa", "caspl", "caspal"})
_LSE = re.compile(r"^(ld(add|clr|eor|set|smax|smin|umax|umin)|swp)(al|a|l)?(b|h)?$")
_TERM = frozenset({"b", "br", "ret", "udf", "brk"})


def _regs(text):
    """('x' | 'v', n) for each register named in an operand."""
    out = []
    for m in _REG.finditer(text):
        if m.group(1):
            out.append(("x", int(m.group(2))))
        elif m.group(3):
            out.append(("v", int(m.group(4))))
        else:
            out.append(("x", 29))
    return out


def _access(mn, op):
    """(reads, writes, saves) of one instruction: sets of ('x'|'v', n). A save is a register stored to the stack
    (base sp or x29), which is not a use of its value."""
    ops = analysis._ops(op)
    reads, writes, saves = set(), set(), set()
    mem_i = next((k for k, o in enumerate(ops) if o.startswith("[")), None)
    if mem_i is not None:
        m = _MEM.match(ops[mem_i])
        inner = analysis._ops(m.group(1)) if m else []
        base = inner[0].strip() if inner else ""
        for o in inner:
            reads.update(_regs(o))
        post = mem_i + 1 < len(ops)
        if (m and m.group(2)) or post:
            reads.update(_regs(base))
            writes.update(_regs(base))
            for o in ops[mem_i + 1:]:
                reads.update(_regs(o))
        regs = [r for o in ops[:mem_i] for r in _regs(o)]
        if mn.startswith("st"):
            if mn in ("stxr", "stlxr", "stxrb", "stlxrb", "stxrh", "stlxrh", "stxp", "stlxp"):
                writes.update(regs[:1])
                regs = regs[1:]
            if base in ("sp", "x29", "fp"):
                saves.update(regs)
            else:
                reads.update(regs)
        elif _LSE.match(mn):
            reads.update(regs[:1])
            writes.update(regs[1:])
        elif mn in READS_DEST:  # cas family: compare and swap registers
            reads.update(regs)
            writes.update(regs[:2] if mn.startswith("casp") else regs[:1])
        else:  # loads
            writes.update(regs)
        return reads, writes, saves
    if mn in analysis.NO_DEST or mn.startswith("b."):
        for o in ops:
            reads.update(_regs(o))
        return reads, writes, saves
    if not ops:
        return reads, writes, saves
    dest = _regs(ops[0])
    writes.update(dest)
    # (orr v0.4s, #1 and bic v0.4s, #1 change the register they name; with registers they write another.)
    if mn in READS_DEST or "[" in ops[0] or (mn in ("orr", "bic") and len(ops) > 1 and ops[0][0] == "v" and ops[1][0] == "#"):
        reads.update(dest)
    for o in ops[1:]:
        reads.update(_regs(o))
    return reads, writes, saves


class FunctionAbi:
    __slots__ = ("livein_x", "livein_v", "np_x", "np_v", "flags_in", "saved", "written", "edges")

    def __init__(self):
        self.livein_x, self.livein_v, self.np_x, self.np_v = set(), set(), set(), set()
        self.flags_in = False
        self.saved, self.written = set(), set()
        self.edges = []  # (target, flags written before it)


class AbiSummary:
    """Per function entry (module offset): see the module docstring. Unknown addresses (indirect calls, imports)
    are taken to follow the standard."""

    def __init__(self, info):
        self.info = info
        self.live = None  # recomp.liveness.Liveness, for live_calls

    def livein(self, t, cls):
        fa = self.info.get(t)
        return (fa.livein_x if cls == "x" else fa.livein_v) if fa else frozenset()

    def clobbers(self, t, cls):
        fa = self.info.get(t)
        return (fa.np_x if cls == "x" else fa.np_v) if fa else frozenset()

    def flags_in(self, t, unknown=False):
        fa = self.info.get(t)
        return fa.flags_in if fa else unknown


def _callee_saved(registers):
    return frozenset((cls, n) for cls, n in registers if n in (CSR_X if cls == "x" else CSR_V))


def summarize(an):
    insns = getattr(an, "insns", None)
    if insns is None:
        return AbiSummary({})
    entries = {f.start for f in an.functions}
    info = {}
    seen = {}  # (mnemonic, operands) -> _access: many instructions repeat
    for f in an.functions:
        fa = FunctionAbi()
        info[f.start] = fa
        if f.start in an.plt:
            continue
        flag_written = False
        last = None
        for a in range(f.start, f.end, 4):
            ins = insns.get(a)
            if ins is None:
                last = None
                continue
            mn, op = ins
            last = mn
            if mn.startswith("b.") or mn in FLAG_READERS or (mn == "mrs" and "nzcv" in op):
                if not flag_written:
                    fa.flags_in = True
            if mn in ("bl", "b", "cbz", "cbnz", "tbz", "tbnz") or mn.startswith("b."):
                m = _IMM.findall(op)
                t = int(m[-1], 0) if m else None
                if t is not None and not (f.start <= t < f.end) and t in entries:
                    fa.edges.append((t, flag_written))
            if mn in FLAG_WRITERS or mn in ("bl", "blr") or (mn == "msr" and "nzcv" in op):
                flag_written = True
            key = (mn, op)
            acc = seen.get(key)
            if acc is None:
                # only the callee-saved registers matter here
                acc = seen[key] = tuple(_callee_saved(group) for group in _access(mn, op)) if _CSR_NAMED.search(op) else _NONE
            reads, writes, saves = acc
            for cls, n in reads:
                if (cls, n) not in fa.written:
                    (fa.livein_x if cls == "x" else fa.livein_v).add(n)
            fa.saved.update(saves.difference(fa.written))
            fa.written.update(writes)
        if last is not None and last not in _TERM and f.end in entries:
            fa.edges.append((f.end, flag_written))
        for cls, n in fa.written:
            if (cls, n) not in fa.saved:
                if cls == "x" and n in CSR_X:
                    fa.np_x.add(n)
                elif cls == "v" and n in CSR_V:
                    fa.np_v.add(n)
    # Propagate only from a function whose summary has changed. Multiple
    # calls to the same callee need flags if any are reached before a write.
    callers = defaultdict(dict)
    work = deque()
    for address, fa in info.items():
        for target, flags_written in fa.edges:
            if target != address and target in info:
                incoming = callers[target]
                incoming[address] = incoming.get(address, False) or not flags_written
        if fa.livein_x or fa.livein_v or fa.np_x or fa.np_v or fa.flags_in:
            work.append(address)
    queued = set(work)
    while work:
        target = work.popleft()
        queued.remove(target)
        g = info[target]
        for address, needs_flags in callers.get(target, {}).items():
            fa = info[address]
            before = len(fa.livein_x) + len(fa.livein_v) + len(fa.np_x) + len(fa.np_v) + fa.flags_in
            fa.livein_x.update(n for n in g.livein_x if ("x", n) not in fa.written)
            fa.livein_v.update(n for n in g.livein_v if ("v", n) not in fa.written)
            fa.np_x.update(n for n in g.np_x if ("x", n) not in fa.saved)
            fa.np_v.update(n for n in g.np_v if ("v", n) not in fa.saved)
            fa.flags_in |= g.flags_in and needs_flags
            after = len(fa.livein_x) + len(fa.livein_v) + len(fa.np_x) + len(fa.np_v) + fa.flags_in
            if before != after and address not in queued:
                work.append(address)
                queued.add(address)
    for fa in info.values():
        fa.saved = fa.written = fa.edges = None  # keep only what the emitter asks for
    return AbiSummary(info)
