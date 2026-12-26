"""The --simd forms of the AdvSIMD (NEON) operations: whole vectors through the compiler's own vector types (nx::vl,
nx::vp and their like in nx/simd.h) instead of loops over lanes. The compiler took many of those loops apart (sixteen
bytes ANDed one by one, zips and duplicates through general registers); a vector type is one instruction on every host,
and less for the compiler to work on.

Each handler takes the operand forms it knows and leaves the others to the lane loops of emit_neon.py, emit_neon_wide.py
and emit_ext.py, which stay the reference: tools/tests/lifter_opt_test.py and cpu_semantics_test.py run both."""

import struct

from capstone import arm64_const as A

from .emit import VAS, subst

FULL = 0xFFFFFFFFFFFFFFFF

# Lane expression -> the same on vectors.
BIN = {k: k for k in ("a + b", "a - b", "a * b", "a / b", "o + a * b", "o - a * b", "a & b", "a | b", "a ^ b", "a & ~b",
                      "a | ~b", "a > b ? a : b", "a < b ? a : b")}
BIN.update({
    "(o & a) | (~o & b)": "((a ^ b) & o) ^ b",
    "(o & ~b) | (a & b)": "((a ^ o) & b) ^ o",
    "(o & b) | (a & ~b)": "((o ^ a) & b) ^ a",
})


def lane(kind, bits):
    """The C++ type of a lane: kind u, s or f."""
    if kind == "f":
        return {32: "float", 64: "double"}[bits]
    return f"{'int' if kind == 's' else 'uint'}{bits}_t"


class VectorOps:
    def whole(self, o):
        """(lane bits, lanes, bytes) of a vector operand of 8 or 16 bytes with --simd, else None."""
        if not self.opts.simd or not o.vas:
            return None
        bits, n = VAS[o.vas]
        return (bits, n, bits * n // 8) if bits * n in (64, 128) and bits <= 64 else None

    def lanes_of(self, i, o, kind, bits):
        """A source operand as lanes; one named by element, in every lane."""
        t, r = lane(kind, bits), self.regop(i, o)
        if o.vector_index != -1:
            return f"nx::vs<{t}>(c.v[{r.n}].{kind}{bits}[{o.vector_index}])"
        return f"nx::vl<{t}>(c.v[{r.n}])"

    def put(self, i, o, size, expr):
        return f"c.v[{self.regop(i, o).n}] = nx::vp<{size}>({expr});"

    # ---- lane by lane ----

    def v_bin(self, i, ops, expr, fp=False, signed=False, lanes=None, acc=None):
        w = self.whole(ops[0])
        form = BIN.get(expr)
        if w and form is None and expr.startswith(("nx::sqadd<", "nx::sqsub<", "nx::uqadd<", "nx::uqsub<")):
            form = expr.replace("nx::", "nx::v", 1)
        if w and form is None and expr == "(a & b) ? ~0ull : 0":
            form = f"(a & b) != nx::vs<{lane('u', w[0])}>(0)"
        if not w or form is None:
            return super().v_bin(i, ops, expr, fp=fp, signed=signed, lanes=lanes, acc=acc)
        bits, _, size = w
        if lanes == "bytes":
            bits = 64
        kind = "f" if fp else ("s" if signed else "u")
        d = self.regop(i, ops[0])
        return self.put(i, ops[0], size, subst(form, a=self.lanes_of(i, ops[1], kind, bits), b=self.lanes_of(i, ops[2], kind, bits),
                                               o=f"nx::vl<{lane(kind, bits)}>(c.v[{d.n}])"))

    def v_un(self, i, ops, expr, fp=False, signed=False, lanes=None, fp_from_int=None):
        w = self.whole(ops[0])
        if w and ops[1].vector_index == -1:
            bits, _, size = w
            src = f"c.v[{self.regop(i, ops[1]).n}]"
            form = None
            if fp_from_int:
                f = lane("f", bits) if bits >= 32 else None
                whole = f"nx::vc<{f}>(nx::vl<{lane(fp_from_int, bits)}>({src}))"
                if f and expr == "a":
                    form = whole
                elif f and expr.startswith(f"{f}(a) / "):  # fixed point: by a power of two
                    form = f"{whole} / nx::vs<{f}>({expr.split(' / ', 1)[1]})"
            elif expr == "~a":
                form = f"~nx::vl<uint64_t>({src})"
            elif expr == "-a":  # (an integer one unsigned: the least number stays what it is)
                form = f"-nx::vl<{lane('f' if fp else 'u', bits)}>({src})"
            elif expr == "std::fabs(a)":
                form = f"nx::vl<{lane('u', bits)}>({src}) & nx::vs<{lane('u', bits)}>({(1 << (bits - 1)) - 1:#x}ull)"
            elif expr == "std::popcount(a)":
                form = f"nx::vcnt({src})"
            if form:
                return self.put(i, ops[0], size, form)
        return super().v_un(i, ops, expr, fp=fp, signed=signed, lanes=lanes, fp_from_int=fp_from_int)

    def cmp_mask(self, i, ops, op, kind):
        w = self.whole(ops[0])
        if not w:
            return super().cmp_mask(i, ops, op, kind)
        t = lane(kind, w[0])
        b = self.lanes_of(i, ops[2], kind, w[0]) if ops[2].type == A.ARM64_OP_REG else f"nx::vs<{t}>(0)"
        return self.put(i, ops[0], w[2], f"{self.lanes_of(i, ops[1], kind, w[0])} {op} {b}")

    def v_shift_imm(self, i, ops, expr, signed=False, acc=False):
        w = self.whole(ops[0])
        sh = ops[2].imm
        if not w or sh >= w[0]:
            return super().v_shift_imm(i, ops, expr, signed=signed, acc=acc)
        a = self.lanes_of(i, ops[1], "s" if signed else "u", w[0])
        if "<<" in expr:
            e = f"{a} << {sh}"
        else:
            rounds = "& 1" in expr
            e = f"({a} >> {sh}) + (({a} >> {sh - 1}) & 1)" if rounds else f"{a} >> {sh}"
        if acc:
            t = lane("u", w[0])
            e = f"nx::vl<{t}>(c.v[{self.regop(i, ops[0]).n}]) + (nx::Lanes<{t}>)({e})"
        return self.put(i, ops[0], w[2], e)

    # ---- widening and narrowing ----

    def widen(self, i, ops, expr, signed, second_wide=False, acc=False):
        w = self.whole(ops[0])
        if not w:
            return super().widen(i, ops, expr, signed, second_wide=second_wide, acc=acc)
        dbits, _, _ = w
        kind = "s" if signed else "u"
        wide, half, u = lane(kind, dbits), lane(kind, dbits // 2), lane("u", dbits)
        keep = " > " in expr  # an absolute difference compares: signed lanes; the others wrap: unsigned ones
        srcs = []
        for k, o in enumerate(ops[1:3] if len(ops) > 2 and ops[2].type == A.ARM64_OP_REG else ops[1:2]):
            r = self.regop(i, o)
            if o.vector_index != -1:
                e = f"nx::vs<{wide}>(c.v[{r.n}].{kind}{dbits // 2}[{o.vector_index}])"
            elif second_wide and k == 0:
                e = f"nx::vl<{wide}>(c.v[{r.n}])"
            else:
                e = f"nx::vw<{wide}, {half}, {8 if i.mnemonic.endswith('2') else 0}>(c.v[{r.n}])"
            srcs.append(e if keep or not signed else f"(nx::Lanes<{u}>){e}")
        imm = ops[2].imm if len(ops) > 2 and ops[2].type == A.ARM64_OP_IMM else 0
        if expr == "{a} << {n}" and imm == 0:
            expr = "{a}"
        d = self.regop(i, ops[0])
        return self.put(i, ops[0], 16, expr.format(a=srcs[0], b=srcs[1] if len(srcs) > 1 else "0", n=imm,
                                                   o=f"nx::vl<{u}>(c.v[{d.n}])"))

    def narrow(self, i, ops, expr, src_kind="u", dst_kind="u"):
        w = self.whole(ops[0])
        if not w:
            return super().narrow(i, ops, expr, src_kind=src_kind, dst_kind=dst_kind)
        dbits = w[0]
        d, a = self.regop(i, ops[0]), self.regop(i, ops[1])
        if expr.startswith("{a} > "):  # uqxtn
            expr = "nx::sat<uint{dbits}_t>({a})"
        imm = ops[2].imm if len(ops) > 2 and ops[2].type == A.ARM64_OP_IMM else 0
        e = expr.replace("nx::sat<", "nx::vsat<").format(a=f"nx::vl<{lane(src_kind, 2 * dbits)}>(c.v[{a.n}])", n=imm, dbits=dbits)
        t = lane(dst_kind, dbits)
        if i.mnemonic.endswith("2"):
            return f"c.v[{d.n}] = nx::vn_high<{t}>(c.v[{d.n}], {e});"
        return f"c.v[{d.n}] = nx::vn<{t}>({e});"

    # ---- moving lanes about ----

    def shuffle(self, i, ops, a, b, bits, size, index):
        """index: for each lane of the result, (0 or 1, the lane of a or b)."""
        every = 128 // bits
        picks = [k + (every if second else 0) for second, k in index]
        picks += picks[:1] * (every - len(picks))  # (the upper half of the 64-bit forms is cleared)
        return (f"c.v[{self.regop(i, ops[0]).n}] = nx::vshuf<{size}, {lane('u', bits)}, {', '.join(map(str, picks))}>"
                f"(c.v[{a.n}], c.v[{b.n}]);")

    def permute(self, i, ops, body):
        w = self.whole(ops[0])
        if not w:
            return super().permute(i, ops, body)
        bits, n, size = w
        h = n // 2
        name = i.mnemonic
        if name.startswith("zip"):
            at = h if name == "zip2" else 0
            index = [(k % 2, k // 2 + at) for k in range(n)]
        elif name.startswith("uzp"):
            at = 1 if name == "uzp2" else 0
            index = [(k // h, 2 * (k % h) + at) for k in range(n)]
        else:
            at = 1 if name == "trn2" else 0
            index = [(k % 2, k // 2 * 2 + at) for k in range(n)]
        return self.shuffle(i, ops, self.regop(i, ops[1]), self.regop(i, ops[2]), bits, size, index)

    def i_ext(self, f, i, ops):
        w = self.whole(ops[0])
        if not w:
            return super().i_ext(f, i, ops)
        size, imm = w[2], ops[3].imm
        a, b = self.regop(i, ops[1]), self.regop(i, ops[2])
        step = 8 if imm % 8 == 0 else 4 if imm % 4 == 0 else 1
        n = size // step
        index = [((k + imm // step) // n, (k + imm // step) % n) for k in range(n)]
        return self.shuffle(i, ops, a, b, 8 * step, size, index)

    def v_rev(self, i, ops, container):
        w = self.whole(ops[0])
        if not w:
            return super().v_rev(i, ops, container)
        bits, n, size = w
        per = container // bits
        a = self.regop(i, ops[1])
        return self.shuffle(i, ops, a, a, bits, size, [(0, k // per * per + per - 1 - k % per) for k in range(n)])

    def i_dup(self, f, i, ops):
        w = self.whole(ops[0])
        if not w:
            return super().i_dup(f, i, ops)
        bits, _, size = w
        n = self.regop(i, ops[1])
        v = f"uint{bits}_t({n.r()})" if n.gp else f"c.v[{n.n}].u{bits}[{ops[1].vector_index}]"
        return self.put(i, ops[0], size, f"nx::vs<uint{bits}_t>({v})")

    def constant(self, i, ops, bits, size, value):
        """Every lane of the destination set to value."""
        value &= (1 << bits) - 1
        for _ in range({8: 3, 16: 2, 32: 1, 64: 0}[bits]):
            value |= value << bits
            bits *= 2
        return f"c.v[{self.regop(i, ops[0]).n}] = nx::vk({value:#x}ull, {value if size == 16 else 0:#x}ull);"

    @staticmethod
    def shifted_imm(o):
        if o.shift.type == A.ARM64_SFT_LSL:
            return o.imm << o.shift.value
        if o.shift.type == A.ARM64_SFT_MSL:
            return (o.imm << o.shift.value) | ((1 << o.shift.value) - 1)
        return o.imm

    def i_movi(self, f, i, ops):
        w = self.whole(ops[0])
        if self.opts.simd and not ops[0].vas:  # movi d0, #imm
            return self.constant(i, ops, 64, 8, self.shifted_imm(ops[1]))
        return self.constant(i, ops, w[0], w[2], self.shifted_imm(ops[1])) if w else super().i_movi(f, i, ops)

    def i_mvni(self, f, i, ops):
        w = self.whole(ops[0])
        return self.constant(i, ops, w[0], w[2], ~self.shifted_imm(ops[1])) if w else super().i_mvni(f, i, ops)

    def i_fmov(self, f, i, ops):
        w = self.whole(ops[0]) if ops[1].type == A.ARM64_OP_FP and ops[0].vector_index == -1 else None
        if not w or w[0] not in (32, 64):
            return super().i_fmov(f, i, ops)
        value = struct.unpack("<I", struct.pack("<f", ops[1].fp)) if w[0] == 32 else struct.unpack("<Q", struct.pack("<d", ops[1].fp))
        return self.constant(i, ops, w[0], w[2], value[0])

    def v_imm_logic(self, i, ops, op):
        w = self.whole(ops[0])
        if not w:
            return super().v_imm_logic(i, ops, op)
        bits, _, size = w
        value = (ops[1].imm << (ops[1].shift.value if ops[1].shift.type else 0)) & ((1 << bits) - 1)
        t = lane("u", bits)
        old = f"nx::vl<{t}>(c.v[{self.regop(i, ops[0]).n}])"
        return self.put(i, ops[0], size, f"{old} {'|' if op == '|' else '& ~'}nx::vs<{t}>({value:#x})")

    def i_tbl(self, f, i, ops):
        w = self.whole(ops[0])
        if w and len(ops) == 4:
            d, a, b, idx = (self.regop(i, o) for o in ops)
            return f"c.v[{d.n}] = nx::vtbl2<{w[1]}>(c.v[{a.n}], c.v[{b.n}], c.v[{idx.n}]);"
        return super().i_tbl(f, i, ops)

    # ---- across the lanes ----

    def pairs(self, i, ops, kind):
        bits, n, size = self.whole(ops[0])
        a, b = self.regop(i, ops[1]), self.regop(i, ops[2])
        every, h = 128 // bits, n // 2
        out = []
        for at in (0, 1):
            picks = [2 * k + at for k in range(h)] + [every + 2 * k + at for k in range(h)]
            picks += picks[:1] * (every - n)
            out.append(f"nx::vl<{lane(kind, bits)}>(nx::vshuf<16, {lane('u', bits)}, {', '.join(map(str, picks))}>"
                       f"(c.v[{a.n}], c.v[{b.n}]))")
        return self.put(i, ops[0], size, " + ".join(out))

    def i_faddp(self, f, i, ops):
        return self.pairs(i, ops, "f") if self.whole(ops[0]) else super().i_faddp(f, i, ops)

    def i_addp(self, f, i, ops):
        return self.pairs(i, ops, "u") if self.whole(ops[0]) else super().i_addp(f, i, ops)

    def i_addv(self, f, i, ops):
        w = self.whole(ops[1])
        if not w or w[0] not in (8, 32):
            return super().i_addv(f, i, ops)
        d, a = self.regop(i, ops[0]), self.regop(i, ops[1])
        if w[0] == 32:
            return f"c.v[{d.n}] = nx::vu32({' + '.join(f'c.v[{a.n}].u32[{k}]' for k in range(w[1]))});"
        both = " + ".join(f"nx::sum_bytes(c.v[{a.n}].u64[{k}])" for k in range(w[2] // 8))
        return f"c.v[{d.n}] = nx::vu8(uint8_t({both}));"
