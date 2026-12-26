"""Guest registers in C++ locals (--locals, --vlocals, --flags-locals).

The emitters write every register access as nx::CPU state (c.x[n], c.v[n], c.nf ...). This pass rewrites one
function's statements so the registers it uses live in locals: rxN, rvN and fl_ (nx::Flags). The compiler then keeps
them in host registers, and what is never read again costs nothing (a flag nobody tests is never computed).

nx::CPU is brought up to date where other code looks at it, with the registers changed since they were last stored
there (a forward flow over the function's lines and gotos finds them):
- before a call (a direct call, nx::call, nx::svc): those the callee may read; after it, the registers the callee may
  have changed are read back. With --trust-abi a callee keeps x19-x29, SP and d8-d15
  as the calling convention says (recomp/abi.py lists the functions that do not), so those stay in their locals.
- before a tail call, a return and nx::unimpl: all of them.
- With --live-calls (recomp/liveness.py) the caller-saved registers go to and from nx::CPU only where somebody reads
  them after, and a callee-saved one is not stored at a return where nx::CPU still holds the value it came with.
- NZCV is not kept across calls and returns (the calling convention does not preserve it); it is handed over only
  to a callee that reads it before setting it (recomp/abi.py) and to tail calls whose target is not known.

Functions that call setjmp keep the plain form: their longjmp landing reloads the CPU state wholesale.
"""
import re
from functools import lru_cache

CALLER_SAVED_X = frozenset(list(range(0, 19)) + [30])
CALLEE_SAVED_X = frozenset(range(19, 30))  # with the frame pointer; SP is handled apart
CALLEE_SAVED_V = frozenset(range(8, 16))
CALLER_SAVED = sum(1 << n for n in CALLER_SAVED_X) | sum(1 << (32 + n) for n in range(32) if n not in CALLEE_SAVED_V)
RESTORED = sum(1 << n for n in range(19, 29)) | sum(1 << (32 + n) for n in CALLEE_SAVED_V)  # (x29: the backtrace's)

# Literal prefixes (no leading \b): Python's re scans for them quickly, and the generated statements hold these
# names only as the registers they stand for.
_X = re.compile(r"c\.x\[(\d+)\]")
_V = re.compile(r"c\.v\[(\d+)\]")
_F = re.compile(r"c\.(nf|zf|cf|vf)\b")
_FH = re.compile(r"nx::(adds64|adds32|subs64|subs32|logic64|logic32|set_nzcv|get_nzcv|fcmp<\w+>)\(c\b")
_FH_SET = re.compile(r"nx::(adds64|adds32|subs64|subs32|logic64|logic32|set_nzcv|fcmp<\w+>)\(fl_\b|fl_\.\w+ =(?!=)")
_WX = re.compile(r"rx(\d+) (?:=|\+=|-=)(?!=)")
_WV = re.compile(r"rv(\d+)(?:\.\w+\[[^\]]*\])? =(?!=)|&rv(\d+)\b")
_W_ANY = re.compile(_WX.pattern + "|" + _WV.pattern + "|(" + _FH_SET.pattern + ")")
_UX = re.compile(r"rx(\d+)")
_UV = re.compile(r"rv(\d+)")

@lru_cache(maxsize=32)
def _call_patterns(prefix):
    name = re.escape(prefix)
    calls = re.compile(
        rf"(\b{name}_([0-9A-F]{{8}})\(c\)|nx::call(?:_inline|_at)?\(c, [^;]*?\)|nx::svc\(c, [^;]*?\)|"
        r'nx::unimpl\(c, [^"]*"(?:[^"\\]|\\.)*"\)|nx::trace_sp\(c, [^;]*?\));(\s*return;)?')
    return calls, re.compile(rf"(?P<call>{calls.pattern})|(?P<ret>\breturn;)")


def _registers(mask):
    while mask:
        bit = mask & -mask
        yield bit.bit_length() - 1
        mask ^= bit


class Localizer:
    def __init__(self, emitter, f, lines, flags_only=False, saves=()):
        self.e = emitter
        self.o = emitter.opts
        self.f = f
        self.lines = lines  # [(is_label, text)]
        self.regs = not flags_only  # general and vector registers too
        self.saves = saves  # frame.saved_registers', by line
        self.live = getattr(emitter.abi, "live", None) if self.o.live_calls and self.o.trust_abi else None
        self.call_re, self.event_re = _call_patterns(emitter.prefix)
        self.nxb_re = re.compile(r"^nx::call\(c, NXB \+ (0x[0-9a-f]+)ull\)$")

    def rewrite(self, text):
        if self.o.locals and self.regs:
            text = _X.sub(r"rx\1", text)
        if self.o.vlocals and self.regs:
            text = _V.sub(r"rv\1", text)
        if self.o.flags_locals:
            text = _F.sub(r"fl_.\1", text)
            text = _FH.sub(r"nx::\1(fl_", text)
        return text

    def run(self):
        # One rewrite of the whole function (labels hold no register names; no line holds a newline).
        texts = self.rewrite("\n".join(t for _, t, _ in self.lines)).split("\n")
        if len(texts) != len(self.lines):  # a statement with a newline of its own
            texts = [self.rewrite(t) for _, t, _ in self.lines]
        body = [(lab, t, falls) for (lab, _, falls), t in zip(self.lines, texts)]
        text = "\n".join(texts)
        self.ux = sorted({int(n) for n in _UX.findall(text)})
        self.uv = sorted({int(n) for n in _UV.findall(text)})
        self.wx = {int(n) for n in _WX.findall(text)}
        self.wv = {int(a or b) for a, b in _WV.findall(text)}
        self.uf = "fl_" in text
        self.wf = bool(_FH_SET.search(text))
        self.call_cache = {}
        events = [self.events(t) if not lab else None for lab, t, _ in body]
        self.kept = self.untouched(events)
        dirty = self.flow(body, events)
        self.drop_saves(body, dirty)
        out = []
        for k, (lab, t, falls) in enumerate(body):
            if not lab:
                t = self.emit_line(t, events[k], dirty[k])
            out.append((lab, t))
        decl = []
        if self.ux:
            decl.append("uint64_t " + ", ".join(f"rx{n} = c.x[{n}]" for n in self.ux) + ";")
        if self.uv:
            decl.append("nx::V128 " + ", ".join(f"rv{n} = c.v[{n}]" for n in self.uv) + ";")
        if self.uf:
            decl.append("nx::Flags fl_{c.nf, c.zf, c.cf, c.vf};")
        return decl, out

    def untouched(self, events):
        """The callee-saved registers nx::CPU holds as they were on entry wherever this function returns: it saves them
        in its prologue and restores them, and no call in between had them stored or changed."""
        if self.live is None or not getattr(self.f, "fde", False):
            return 0
        abi, start = self.e.abi, self.f.start
        touched = sum(1 << n for n in {*abi.livein(start, "x"), *abi.clobbers(start, "x")})
        touched |= sum(1 << (32 + n) for n in {*abi.livein(start, "v"), *abi.clobbers(start, "v")})
        for ev in events:
            for _, _, kind, m, _ in ev[0] if ev else ():
                if kind == "call":
                    mask, back, _, _ = self.call_sets(m)
                    touched |= mask | back
        return RESTORED & ~touched

    def drop_saves(self, body, dirty):
        """Takes out the stores of the caller's registers into the frame, where nx::CPU holds the same value for as long
        as this function runs; what read them back takes them from there."""
        for name, stores, loads in self.saves:
            n = int(name[1:])
            bit = 1 << (n if name[0] == "x" else 32 + n)
            # Don't loosen this: frame.py also offers places that are the function's own variables, whose address it may
            # pass on. Only that the register still holds the caller's value at every store tells a save from those.
            if not self.kept & bit or any(dirty[k] & bit for k, _ in stores):
                continue
            local, own = (f"uint64_t(rx{n})", f"c.x[{n}]") if name[0] == "x" else (f"rv{n}.u64[0]", f"c.v[{n}].u64[0]")
            changes = []
            for k, place in stores:
                changes.append((k, f"nx::st<uint64_t>(a{f' + {place * 8}' if place else ''}, {local});", ";"))
            for k, place in loads:
                pair = f"nx::ld<uint64_t>(a + {place * 8})"
                changes.append((k, pair if pair in body[k][1] else "nx::ld<uint64_t>(a)", own))
            if any(body[k][1].count(old) != 1 for k, old, _ in changes):
                continue  # (not written as expected: it stays as it is)
            for k, old, new in changes:
                body[k] = (body[k][0], body[k][1].replace(old, new), body[k][2])

    # ---- which registers differ from their nx::CPU copy -------------------------------------------------------
    # A register is dirty from a write until a synchronisation stores it. Each sync point stores only the dirty
    # ones: a forward "may be dirty" flow over the function's lines (gotos and fall-through).

    def writes(self, text):
        if "rx" not in text and "rv" not in text and "fl_" not in text:
            return 0
        m = 0
        for x, v, va, _, _ in _W_ANY.findall(text):
            if x:
                m |= 1 << int(x)
            elif v or va:
                m |= 1 << (32 + int(v or va))
            else:
                m |= FLAGS
        return m

    def events(self, text):
        """[(start, end, kind, match, writes before it)]: the calls and returns of one line in order, and the
        writes after the last of them."""
        if "return;" not in text and "(c" not in text:
            return [], self.writes(text)  # no call, no return: the common line
        evs, pos = [], 0
        for m in self.event_re.finditer(text):
            w = self.writes(text[pos:m.start()])
            if m.group("ret") is not None and m.group("call") is None:
                evs.append((m.start(), m.end(), "return", None, w))
            else:
                cm = self.call_re.match(text, m.start())
                tail = cm.group(3) is not None or cm.group(1).startswith("nx::unimpl")
                evs.append((cm.start(), cm.end(), "tail" if tail else "call", cm, w))
            pos = evs[-1][1]
        return evs, self.writes(text[pos:])

    def call_sets(self, m):
        """(registers stored before the call as a mask, registers read back after it, flags handed over)."""
        key = (m.group(1), m.group(2))
        r = self.call_cache.get(key)
        if r is None:
            r = self.call_cache[key] = self._call_sets(m)
        return r

    def _call_sets(self, m):
        call = m.group(1)
        t = self.target(m)
        abi = self.e.abi
        if self.o.trust_abi:
            live_x = abi.livein(t, "x") if abi else ()
            live_v = abi.livein(t, "v") if abi else ()
            clob_x = abi.clobbers(t, "x") if abi else ()
            clob_v = abi.clobbers(t, "v") if abi else ()
            fx = {n for n in self.wx if n in CALLER_SAVED_X or n in (29, 31) or n in live_x}
            fv = {n for n in self.wv if n not in CALLEE_SAVED_V or n in live_v}
            rx = [n for n in self.ux if n in CALLER_SAVED_X or n in clob_x]
            rv = [n for n in self.uv if n not in CALLEE_SAVED_V or n in clob_v]
        else:
            fx, fv, rx, rv = self.wx, self.wv, self.ux, self.uv
        flags = self.wf and abi is not None and t is not None and abi.flags_in(t) and not call.startswith("nx::svc")
        mask = sum(1 << n for n in fx) | sum(1 << (32 + n) for n in fv) | (FLAGS if flags else 0)
        back = sum(1 << n for n in rx) | sum(1 << (32 + n) for n in rv)
        if self.live is not None and not call.startswith(("nx::svc", "nx::trace_sp")):
            mask &= ~CALLER_SAVED | self.live.before_call(self.f.start, t)
            read = ~CALLER_SAVED | self.live.after_call(self.f.start, t)
            rx = [n for n in rx if read >> n & 1]
            rv = [n for n in rv if read >> (32 + n) & 1]
        return mask, back, rx, rv

    def read_by(self, t):
        """The callee-saved registers a tail call's target takes outside the convention."""
        abi = self.e.abi
        return sum(1 << n for n in abi.livein(t, "x")) | sum(1 << (32 + n) for n in abi.livein(t, "v"))

    def transfer(self, ev):
        """A line as (kill, gen): dirty after it = (dirty before & ~kill) | gen."""
        evs, tail_w = ev
        kill = gen = 0
        for _, _, kind, m, w in evs:
            gen |= w
            if kind == "call":
                mask, back, _, _ = self.call_sets(m)
                kill |= mask | back
                gen &= ~(mask | back)
            # a return or tail call ends that path; the line goes on only where it was not taken
        return kill, gen | tail_w

    def flow(self, body, events):
        """Dirty set on entry to each line."""
        label_at = {t[2:-2]: k for k, (lab, t, _) in enumerate(body) if lab}
        succ = []
        for k, (lab, t, falls) in enumerate(body):
            s_ = [label_at[g] for g in _GOTO.findall(t) if g in label_at] if not lab else []
            if falls and k + 1 < len(body):
                s_.append(k + 1)
            succ.append(s_)
        tf = [None if lab else self.transfer(events[k]) for k, (lab, _, _) in enumerate(body)]
        din = [0] * len(body)
        dout = [None] * len(body)
        work = list(range(len(body) - 1, -1, -1))  # popped from the end: the first line first
        on = bytearray(b"\x01") * len(body)
        while work:
            k = work.pop()
            on[k] = 0
            t_ = tf[k]
            d = din[k] if t_ is None else (din[k] & ~t_[0]) | t_[1]
            if d == dout[k]:
                continue
            dout[k] = d
            for j in succ[k]:
                nd = din[j] | d
                if nd != din[j] or dout[j] is None:
                    din[j] = nd
                    if not on[j]:
                        work.append(j)
                        on[j] = 1
        return din

    # ---- synchronisation with nx::CPU --------------------------------------------------------------------------

    def target(self, m):
        if m.group(2):
            return int(m.group(2), 16)
        n = self.nxb_re.match(m.group(1))
        return int(n.group(1), 16) if n else None

    def stores(self, mask):
        s = [f"c.x[{n}] = rx{n};" for n in _registers(mask & 0xffffffff)]
        s += [f"c.v[{n}] = rv{n};" for n in _registers(mask >> 32 & 0xffffffff)]
        if mask & FLAGS:
            s.append("c.nf = fl_.nf; c.zf = fl_.zf; c.cf = fl_.cf; c.vf = fl_.vf;")
        return " ".join(s) + " " if s else ""

    def emit_line(self, text, ev, d):
        evs, _ = ev
        out, pos = [], 0
        for start, end, kind, m, w in evs:
            out.append(text[pos:start])
            d |= w
            if kind == "return":
                keep = ~FLAGS & ~self.kept
                if self.live is not None:
                    keep &= ~CALLER_SAVED | self.live.at_return(self.f.start)
                out.append(self.stores(d & keep) + "return;")
            elif kind == "tail":
                flags = 0
                if self.wf and not m.group(1).startswith("nx::unimpl"):
                    abi, t = self.e.abi, self.target(m)
                    flags = FLAGS if (abi.flags_in(t, unknown=True) if (abi and t is not None) else True) else 0
                elif m.group(1).startswith("nx::unimpl"):
                    flags = FLAGS
                keep = ~FLAGS | flags
                if self.live is not None and not m.group(1).startswith("nx::unimpl"):
                    t = self.target(m)
                    kept = self.kept & ~self.read_by(t)
                    keep &= ~kept & (~CALLER_SAVED | self.live.before_call(self.f.start, t) |
                                     self.live.at_return(self.f.start))
                out.append(self.stores(d & keep) + m.group(0))
            else:
                mask, back, rx, rv = self.call_sets(m)
                after = " ".join([f"rx{n} = c.x[{n}];" for n in rx] + [f"rv{n} = c.v[{n}];" for n in rv])
                out.append(self.stores(d & mask) + m.group(0) + (" " + after if after else ""))
                d &= ~(mask | back)
            pos = end
        out.append(text[pos:])
        return "".join(out)


FLAGS = 1 << 64
_GOTO = re.compile(r"goto L_([0-9A-F]+);")


def localize(emitter, f, lines, flags_only=False, saves=()):
    """lines: [(is_label, text, control can go on)] of one function; saves: the stores and loads of its caller's
    registers (frame.saved_registers), by line. Returns (declarations, lines)."""
    return Localizer(emitter, f, lines, flags_only, saves).run()
