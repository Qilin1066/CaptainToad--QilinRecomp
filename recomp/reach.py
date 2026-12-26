"""Which functions of a module the program can reach at all. The others needn't be written, compiled or linked: Nintendo's
library is there whole, with everything a game might ask of it, and the game's own module holds code that nothing calls.

Kept is whatever any of these can lead to, each taken in its widest sense, so that what is left out has no address
anywhere that could be called:

- where the system and the other modules come in: the start of the module, its constructors and destructors, every symbol
  that another module names;
- the functions that the runtime names or takes by their place (kept.py) and those it takes over (--dispatched);
- every pointer into the code that the module's data holds, whether or not anything reads that data;
- from each function kept: where it branches to or runs on into, and every address of a function that any page it forms
  (ADRP) can make with any offset it uses, whichever registers they are in, its own or those of a function that it calls or that
  calls it.

A call that arrives at a function left out all the same ends the program with its name, and the next build is a full one
(runtime/src/left_out.hpp).
"""
import struct
from array import array

from . import kept, nso

SYMBOLIC = (nso.R_AARCH64_ABS64, nso.R_AARCH64_GLOB_DAT, nso.R_AARCH64_JUMP_SLOT)
DT_INIT, DT_FINI = 12, 13


def _signed(value, bits):
    return value - (1 << bits) if value >> (bits - 1) & 1 else value


def named_by(m):
    """The symbols that a module asks others for, or lets them replace."""
    return {s.name for s in m.symbols if s.imported} | {m.symbols[r.sym].name for r in m.relocs if r.type in SYMBOLIC}


def names_of(m):
    return {s.name for s in m.symbols if not s.imported}


class Reach:
    def __init__(self, an):
        self.an = an
        self.starts = {f.start for f in an.functions}
        m = self.m = an.module
        self.text = m.text[0] + m.text[1]
        self.words = array("I", struct.unpack_from(f"<{m.text[1] // 4}I", m.image, m.text[0]))
        self.symbols = {}
        for s in m.symbols:
            if s.name and not s.imported and m.in_text(s.value):
                self.symbols.setdefault(s.name, s.value)
        # The addresses in the module's tables of pointers: loaded, they are as good as formed.
        self.slots = {r.offset: self.symbols.get(m.symbols[r.sym].name) for r in m.relocs if r.type == nso.R_AARCH64_JUMP_SLOT}

    def _function(self, address):
        if address is None or not self.m.in_text(address):
            return None
        f = self.an.function_at(address)
        return f.start if f else None

    def _parts(self, f):
        """(where it goes, the pages it forms, the offsets it uses)"""
        goes, pages, offsets = set(), set(), {0}
        base = self.m.text[0]
        pc = f.start
        w = 0
        for w in self.words[(f.start - base) // 4:(f.end - base) // 4]:
            top = w >> 24
            if w & 0x7C000000 == 0x14000000:  # b, bl
                to = pc + 4 * _signed(w & 0x3FFFFFF, 26)
                if not f.start <= to < f.end:
                    goes.add(to)
            elif top == 0x54 or w & 0x7E000000 == 0x34000000:  # b.cond, cbz, cbnz
                to = pc + 4 * _signed(w >> 5 & 0x7FFFF, 19)
                if not f.start <= to < f.end:
                    goes.add(to)
            elif w & 0x7E000000 == 0x36000000:  # tbz, tbnz
                to = pc + 4 * _signed(w >> 5 & 0x3FFF, 14)
                if not f.start <= to < f.end:
                    goes.add(to)
            elif w & 0x9F000000 == 0x90000000:  # adrp
                pages.add((pc & ~0xFFF) + (_signed((w >> 5 & 0x7FFFF) << 2 | w >> 29 & 3, 21) << 12))
            elif w & 0x9F000000 == 0x10000000:  # adr
                goes.add(pc + _signed((w >> 5 & 0x7FFFF) << 2 | w >> 29 & 3, 21))
            elif w & 0xFF800000 == 0x91000000:  # add x, x, #offset
                offsets.add((w >> 10 & 0xFFF) << (12 if w >> 22 & 1 else 0))
            elif w & 0xFFC00000 == 0xF9400000:  # ldr x, [x, #offset]
                offsets.add((w >> 10 & 0xFFF) * 8)
            pc += 4
        # Not ended by b, ret, br, brk or udf: it runs on into the next one.
        if not (w & 0xFC000000 == 0x14000000 or w & 0xFF9FFC1F == 0xD61F0000 or w & 0xFFE0001F == 0xD4200000 or w >> 16 == 0):
            goes.add(f.end)
        return goes, pages, offsets

    def roots(self, names):
        m = self.m
        out = {m.text[0], m.dynamic.get(DT_INIT), m.dynamic.get(DT_FINI), *m.init_array, *m.fini_array}
        out.update(value for name, value in self.symbols.items() if name in names)
        for r in m.relocs:
            if r.type == nso.R_AARCH64_RELATIVE:
                out.add(r.addend)
            elif r.type in (nso.R_AARCH64_ABS64, nso.R_AARCH64_GLOB_DAT):
                out.add(self.symbols.get(m.symbols[r.sym].name))
        return out

    def functions(self, names, also=()):
        """The starts of the functions kept."""
        starts = self.starts
        tables = {}
        for br, targets in self.an.jump_tables.items():
            tables.setdefault(self._function(br), set()).update(targets)
        found, todo = set(), []

        def add(address):
            start = self._function(address)
            if start is not None and start not in found:
                found.add(start)
                todo.append(start)

        for address in (*self.roots(names), *also):
            add(address)
        parts = {}

        def of(start):
            if start not in parts:
                parts[start] = self._parts(self.an.function_at(start))
            return parts[start]

        def formed(pages, offsets):
            for page in pages:
                for offset in offsets:
                    address = page + offset
                    if address in starts:
                        add(address)
                    elif address in self.slots:
                        add(self.slots[address])

        while todo:
            start = todo.pop()
            goes, pages, offsets = of(start)
            for address in goes:
                add(address)
            for address in tables.get(start, ()):
                add(address)
            formed(pages, offsets)
            for address in goes:
                other = self._function(address)
                if other is not None:  # (a compiler may put the two halves of an address on either side of a call)
                    its = of(other)
                    formed([page for page in pages if page < self.text], its[2])
                    formed([page for page in its[1] if page < self.text], offsets)
        return found


def leave_out(an, kept):
    """The analysis made one of the functions kept only: what follows is done sooner, in less memory, and knows of no
    callers that never call. Returns the functions."""
    an.functions = [f for f in an.functions if f.start in kept]
    an.insns = {a: an.insns[a] for f in an.functions for a in range(f.start, f.end, 4) if a in an.insns}
    an.jump_tables = {a: targets for a, targets in an.jump_tables.items() if a in an.insns}
    an.unresolved_br = [a for a in an.unresolved_br if a in an.insns]
    return an.functions


def functions(an, others, also=()):
    names = set(kept.NAMES)
    for other in others:
        names |= named_by(other)
    places = kept.OFFSETS if "nnMain" in names_of(an.module) else ()
    return Reach(an).functions(names, (*also, *places))
