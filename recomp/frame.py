"""Where a function keeps its caller's registers, for --drop-saves.

A compiled function stores the x19-x28 and d8-d15 it uses in its stack frame and reads them back before it returns. In
the lifted code they live in locals and nx::CPU goes on holding the caller's values, so that copy on the guest's stack
is work for nobody. saved_registers finds those places, by following SP and x29 through the function: a place counts
only if nothing but the one register is ever stored there and read back from there. recomp/locals.py checks the rest
(that nx::CPU does hold the value) and leaves the stores out.

An address into the frame that the function hands on (a local array) is not looked at: compiled code doesn't reach its
saved registers through one, as --trust-abi assumes already.
"""
import re

_SAVED = re.compile(r"x(?:19|2[0-8])|d(?:8|9|1[0-5])")
_ANY_SAVE = re.compile(r"(?:x(?:19|2[0-8])|d(?:8|9|1[0-5]))\b[^\[]*\[(?:sp|x29)")
_MEM = re.compile(r"\[(sp|x29)(?:, #(-?0x[0-9a-f]+|-?\d+))?\](!?)(?:, #(-?0x[0-9a-f]+|-?\d+))?$")
_STEP = re.compile(r"(sp|x29), (sp|x29)(?:, #(0x[0-9a-f]+|\d+))?(?:, lsl #(12))?$")
_IMM = re.compile(r"#(-?0x[0-9a-f]+|-?\d+)")
_X29 = re.compile(r"\b[xw]29\b")
_SIZE = {"x": 8, "w": 4, "q": 16, "d": 8, "s": 4, "h": 2, "b": 1}
_PLAIN = frozenset({"str", "stp", "stur", "stnp", "ldr", "ldp", "ldur", "ldnp"})
_STOPS = frozenset({"ret", "br", "b", "udf", "brk"})


def _int(text):
    return int(text, 0) if text else 0


def saved_registers(f, insns, jump_tables):
    """[(register name, [(address, position in the pair) of its stores], [the same of its loads])]. insns: {address:
    (mnemonic, operands)}, None for a word that is no instruction."""
    if not any(i and i[0] in ("stp", "str") and _ANY_SAVE.match(i[1]) for i in insns.values()):
        return []
    state = {f.start: (0, None)}  # address: (SP, x29) before it, from SP on entry
    work = [f.start]
    uses = {}  # address: [(offset, size, register, is a store, position)]
    while work:
        a = work.pop()
        sp, fp = state[a]
        ins = insns.get(a)
        if ins is None:
            continue
        mn, op = ins
        if "sp" in op or "x29" in op or "w29" in op:
            step = _STEP.match(op) if mn in ("add", "sub", "mov") else None
            memory = _MEM.search(op)
            if step:
                base = sp if step[2] == "sp" else fp
                if base is not None:
                    by = _int(step[3]) << _int(step[4])
                    base += -by if mn == "sub" else by
                if step[1] == "x29":
                    fp = base
                elif base is None:
                    return []
                else:
                    sp = base
            elif memory:
                base = sp if memory[1] == "sp" else fp
                if base is None:
                    return []
                at = base + (0 if memory[4] else _int(memory[2]))
                names = [n.strip() for n in op[:memory.start()].split(",") if n.strip()]
                here = []
                for k, n in enumerate(names):
                    size = _SIZE.get(n[0], 0) if mn in _PLAIN and n[1:].isdigit() or n in ("xzr", "wzr") else 0
                    here.append((at + k * size, size, n, mn[0] == "s", k) if size else (at, 64, "", True, 0))
                if uses.setdefault(a, here) != here:
                    return []
                if mn[0] == "l" and "x29" in names:
                    fp = None
                if memory[3] or memory[4]:
                    if memory[1] != "sp":
                        return []
                    sp = at if memory[3] else sp + _int(memory[4])
            elif "[sp" in op or "[x29" in op or op.startswith(("sp", "wsp")):
                return []  # an indexed place, or SP set in a way not followed
            elif _X29.match(op):
                fp = None
        after = [] if mn in _STOPS else [a + 4]
        if mn == "br":
            after = list(jump_tables.get(a, ()))
        elif mn in ("b", "cbz", "cbnz", "tbz", "tbnz") or mn.startswith("b."):
            after.append(int(_IMM.findall(op)[-1], 0))
        for t in after:
            if not f.start <= t < f.end:
                continue
            had = state.get(t)
            if had is None:
                state[t] = (sp, fp)
            elif had == (sp, fp):
                continue
            elif had[0] != sp:
                return []
            elif had[1] is None:
                continue
            else:
                state[t] = (sp, None)
            work.append(t)
    places = {}  # offset: register
    for here in uses.values():
        for at, size, name, store, _ in here:
            if store and size == 8 and _SAVED.fullmatch(name):
                places.setdefault(at, name)
    found = {at: ([], []) for at in places}
    for a, here in uses.items():
        for at, size, name, store, k in here:
            for over in range(at - 7, at + size):
                if over in places and not (over == at and size == 8 and places[over] == name):
                    found.pop(over, None)
            if at in found:
                found[at][0 if store else 1].append((a, k))
    return [(places[at], stores, loads) for at, (stores, loads) in sorted(found.items())]
