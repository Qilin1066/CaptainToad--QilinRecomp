"""Which caller-saved registers are alive where control passes between functions, for --live-calls.

The calling convention lets a function leave anything in x0-x18, x30, v0-v7 and v16-v31, so the generated code used to
write every one it had changed back to nx::CPU before each call and at each return, and read all it uses back after
each call. Most of them hold nothing anybody reads again. This pass finds, for every function,

- live_in: the registers it may read before it sets them (its arguments, or whatever a function entered in the middle
  of another one or an outlined piece of code takes), and those it hands back as it got them (a `this` returned in x0);
- ret_live: the registers some caller may read after it returns (its results).

Both are the least solution over the whole module of the usual backward flow, over each function's own control flow, so
code that keeps to no convention is followed where it is called directly. Where the callee is not known (blr, imports, the
functions the runtime takes over) it may read the convention's argument registers, and its caller may read the
convention's result registers after it; INDIRECT_IN and INDIRECT_OUT.
"""
import re
from collections import deque

from .abi import READS_DEST, _access

X30 = 1 << 30


def _mask(xs, vs):
    return sum(1 << n for n in xs) | sum(1 << (32 + n) for n in vs)


# What a call may change: everything here is written back and read again only where it is alive.
CALLER_SAVED = _mask([*range(0, 19), 30], [*range(0, 8), *range(16, 32)])
INDIRECT_IN = _mask([*range(0, 9), 30], range(0, 8))  # arguments, the address of a result (x8), the return address
INDIRECT_OUT = _mask([0, 1], range(0, 4))  # integers and small structures; float and vector structures
SVC_REGS = _mask(range(0, 9), [])

_LANE = re.compile(r"\}\[(?:0x)?[0-9a-f]+\]")
_IMM = re.compile(r"#(-?0x[0-9a-f]+|-?\d+)")
# Destinations that are also read, beyond abi.READS_DEST: the crypto extension's rounds.
_READS_DEST = READS_DEST | frozenset({
    "aese", "aesd", "sha1c", "sha1p", "sha1m", "sha1su0", "sha1su1", "sha256h", "sha256h2", "sha256su0", "sha256su1",
    "sqdmlal", "sqdmlal2", "sqdmlsl", "sqdmlsl2", "sqrdmlah", "sqrdmlsh", "fmlal", "fmlsl", "uabal", "uabal2", "sabal",
    "sabal2", "uaba", "saba", "rsubhn2", "raddhn2", "addhn2", "subhn2", "uqshrn2",
    "uqrshrn2", "fcvtxn2", "suqadd", "usqadd"})


def reads_writes(mn, op):
    """(may read, surely writes whole) of one instruction, as masks: x0-x30 in bits 0-30, v0-v31 in bits 32-63."""
    reads, writes, saves = _access(mn, op)
    r = w = 0
    for cls, n in reads:
        r |= 1 << (n if cls == "x" else 32 + n)
    for cls, n in saves:
        r |= 1 << (n if cls == "x" else 32 + n)
    for cls, n in writes:
        w |= 1 << (n if cls == "x" else 32 + n)
    if mn in _READS_DEST or _LANE.search(op):  # (ld1 {v0.s}[1]: one lane of the register, the others stay)
        r |= w
    return r & CALLER_SAVED, w & CALLER_SAVED & ~r


class _Block:
    __slots__ = ("gen", "kill", "succ", "end", "target", "live", "may")

    # end: "" (goes on to succ), "call" (a call, then succ), "tail", "ret", "stop"; target: the callee, None unknown.
    def __init__(self):
        self.gen = self.kill = 0
        self.succ = []
        self.end = ""
        self.target = None
        self.live = self.may = 0


def _blocks(an, f, entries, unknown, memo):
    """The function's basic blocks, each ended by a call too, in address order."""
    insns = an.insns
    leaders = {f.start}
    for a in range(f.start, f.end, 4):
        ins = insns.get(a)
        if ins is None:
            leaders.add(a + 4)
            continue
        mn, op = ins
        if mn in ("b", "cbz", "cbnz", "tbz", "tbnz") or mn.startswith("b."):
            t = int(_IMM.findall(op)[-1], 0)
            if f.start <= t < f.end:
                leaders.add(t)
            leaders.add(a + 4)
        elif mn in ("bl", "blr", "svc", "ret", "br", "udf", "brk"):
            leaders.add(a + 4)
            leaders.update(an.jump_tables.get(a, ()))
    out, at = [], {}
    order = sorted(a for a in leaders if f.start <= a < f.end)
    for k, start in enumerate(order):
        b = _Block()
        at[start] = b
        out.append(b)
        end = order[k + 1] if k + 1 < len(order) else f.end
        last = None
        for a in range(start, end, 4):
            ins = insns.get(a)
            if ins is None:  # undecodable: a trap
                last = ("udf", "")
                break
            last = ins
            rw = memo.get(ins)
            if rw is None:
                rw = memo[ins] = reads_writes(*ins)
            b.gen |= rw[0] & ~b.kill
            b.kill |= rw[1]
        mn, op = last
        site = end - 4
        nxt = [end]
        if mn == "b" or mn in ("cbz", "cbnz", "tbz", "tbnz") or mn.startswith("b."):
            t = int(_IMM.findall(op)[-1], 0)
            go = [] if mn == "b" else nxt
            if f.start <= t < f.end and t not in unknown:
                b.succ = [t, *go]
            else:
                b.end, b.target, b.succ = "tail", t if t in entries and t not in unknown else None, go
        elif mn in ("bl", "blr", "svc"):
            t = int(_IMM.findall(op)[-1], 0) if mn == "bl" else None
            b.end, b.succ = "call" if mn != "svc" else "svc", nxt
            b.target = t if t in entries and t not in unknown else None
        elif mn == "ret":
            b.end = "ret" if op.strip() in ("", "x30", "lr") else "tail"
        elif mn == "br":
            b.end = "tail"
            b.succ = list(an.jump_tables.get(site, ()))
        elif mn in ("udf", "brk"):
            b.end = "stop"
        else:
            b.succ = nxt
    run_ons = []
    for b in out:
        succ = []
        for t in b.succ:
            if t in at:
                succ.append(at[t])
            elif t >= f.end and not (b.end == "call" and getattr(f, "fde", False)):
                # Runs on into what follows. (A compiled function's last instruction being a call: it never returns.)
                run_on = _Block()
                run_on.end, run_on.target = "tail", f.end if f.end in entries and f.end not in unknown else None
                succ.append(run_on)
                run_ons.append(run_on)
        b.succ = succ
    return out + run_ons


class _Function:
    __slots__ = ("blocks", "live_in", "may_in", "ret_live", "extra", "compiled", "callers")


class Liveness:
    """What the emitter asks for (recomp/locals.py), as masks of caller-saved registers."""

    def __init__(self, functions, unknown):
        self.unknown = unknown
        self.info = functions  # {start: (live_in, ret_live, extra)}

    def before_call(self, caller, target):
        """What nx::CPU has to hold at a call or tail call; target None: an unknown callee."""
        extra = self.info[caller][2]
        t = None if target is None or target in self.unknown else self.info.get(target)
        return (t[0] if t else INDIRECT_IN) | extra | X30  # (x30 always: a crash report names the caller by it)

    def after_call(self, caller, target):
        """What may be worth reading back from nx::CPU after a call."""
        extra = self.info[caller][2]
        t = None if target is None or target in self.unknown else self.info.get(target)
        return (t[1] if t else INDIRECT_OUT) | extra

    def at_return(self, function):
        return self.info[function][1]


def solve(an, unknown=frozenset()):
    """The Liveness of a module, None without its decoded instructions. `unknown`: functions called through the dispatch
    table.

    Two sets go backward. `live` holds registers some instruction reads; `may` those only the convention says an unknown
    callee or caller could read. The second kind doesn't reach back over a call: a call leaves nothing in an argument
    register that a later call could be meant to receive, but for its results, which count at every return.

    Compiled functions (those with unwind data) that seem to take a register the convention has no use for read an
    undefined value there: a lane of a register filled one by one, or a variable without a value on some path. Without
    this rule those few would make x12 or v16 look alive in most of the module."""
    if getattr(an, "insns", None) is None:
        return None
    entries = {f.start for f in an.functions}
    memo = {}
    functions = {}
    for f in an.functions:
        g = functions[f.start] = _Function()
        g.live_in, g.may_in, g.ret_live, g.extra = 0, 0, 0, 0
        g.compiled = bool(getattr(f, "fde", False))
        g.callers = set()
        if f.start in an.plt:  # adrp x16, ldr x17, add x16, br x17
            g.blocks, g.may_in = None, INDIRECT_IN
            continue
        g.blocks = _blocks(an, f, entries, unknown, memo)
    for start, g in functions.items():
        for b in g.blocks or ():
            if b.target is not None:
                functions[b.target].callers.add(start)
    work = deque(functions)
    queued = set(work)

    def later(start):
        if start not in queued:
            queued.add(start)
            work.append(start)

    while work:
        start = work.popleft()
        queued.discard(start)
        g = functions[start]
        if g.blocks is None:
            continue
        changed = True
        while changed:
            changed = False
            for b in reversed(g.blocks):
                live = may = 0
                for s in b.succ:
                    live |= s.live
                    may |= s.may
                if b.end == "ret":
                    live, may = g.ret_live, INDIRECT_OUT
                elif b.end == "svc":
                    live |= SVC_REGS
                elif b.end in ("call", "tail"):
                    after = live if b.end == "call" else g.ret_live
                    if b.end == "call":
                        live = may = 0
                    # A callee that is not known hands registers over untouched (a thread-local variable's resolver
                    # keeps all but x0); a compiled one can't be asked to.
                    kept = after & ~INDIRECT_OUT
                    if b.target is None:
                        may |= INDIRECT_IN
                    else:
                        t = functions[b.target]
                        if after & ~t.ret_live:
                            t.ret_live |= after
                            later(b.target)
                        live |= t.live_in
                        may |= t.may_in
                        if t.blocks is not None and (g.compiled or not t.compiled):
                            kept = 0
                    live |= kept
                    g.extra |= kept
                live = (live & ~b.kill) | b.gen
                may &= ~b.kill
                if live != b.live or may != b.may:
                    b.live, b.may = live, may
                    changed = True
        first = g.blocks[0]
        live_in = first.live & INDIRECT_IN if g.compiled else first.live
        if live_in != g.live_in or first.may != g.may_in:
            g.live_in, g.may_in = live_in, first.may
            for c in g.callers:
                later(c)
    return Liveness({start: (g.live_in | g.may_in, g.ret_live | INDIRECT_OUT, g.extra)
                     for start, g in functions.items()}, frozenset(unknown))
