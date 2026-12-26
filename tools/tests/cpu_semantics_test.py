#!/usr/bin/env python3
"""Checks the lifter's AArch64 semantics against a reference model written from the Arm ARM pseudocode, without
game files. For floating point, AdvSIMD and the flag-setting integer forms of the game's main and sdk (one encoding
of each operand shape, FORMS below):

1. Each form is lifted alone (recomp/emit.py), plain and with all optimisations; a form that sets NZCV is followed
   by a CSET of every condition, so the optimised variant's conditions are checked as well.
2. With a C++ compiler (CXX, else zig from the ziglang package), tools/tests/cpu_semantics_main.cpp runs each from
   random and edge-case registers (NaNs with payloads, zeros, infinities, denormals, rounding halfway points,
   saturation limits) and compares registers, NZCV and memory with tools/tests/cpu_ref.cpp, which decodes the
   instruction word itself.

A NaN result that differs only in its sign (the host makes 0xFFC00000 where AArch64's default NaN is 0x7FC00000)
or only in its payload is reported as a note; any other difference fails. Exit 0 when every check passes; the run
is skipped (and says so) without a compiler."""
import os
import platform
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, ROOT)
HERE = os.path.dirname(os.path.abspath(__file__))

RET = 0xD65F03C0
FLAG_SETTERS = {"adds", "subs", "cmp", "cmn", "adcs", "sbcs", "ccmp", "ccmn", "negs", "ngcs", "ands", "bics", "tst",
                "fcmp", "fcmpe", "fccmp", "fccmpe"}

# One encoding of every operand shape of the floating point, AdvSIMD (the crypto ones: crypto()) and flag-setting instructions in
# Captain Toad: Treasure Tracker 1.3.0's main and sdk, with its disassembly. Instruction words only, no game code.
FORMS = [
    (0x3a080084, 'adcs w4, w4, w8'),
    (0xba0c0084, 'adcs x4, x4, x12'),
    (0x4ee48463, 'add v3.2d, v3.2d, v4.2d'),
    (0x0ea08421, 'add v1.2s, v1.2s, v0.2s'),
    (0x4ea08421, 'add v1.4s, v1.4s, v0.4s'),
    (0x4e628421, 'add v1.8h, v1.8h, v2.8h'),
    (0x5ef1b842, 'addp d2, v2.2d'),
    (0x3100054a, 'adds w10, w10, #1'),
    (0x2b080129, 'adds w9, w9, w8'),
    (0x2b020d0a, 'adds w10, w8, w2, lsl #3'),
    (0xb1000529, 'adds x9, x9, #1'),
    (0xab20c320, 'adds x0, x25, w0, sxtw'),
    (0xab28cd28, 'adds x8, x9, w8, sxtw #3'),
    (0xab2a4129, 'adds x9, x9, w10, uxtw'),
    (0xab0a0135, 'adds x21, x9, x10'),
    (0xab8a6d2a, 'adds x10, x9, x10, asr #27'),
    (0xab090516, 'adds x22, x8, x9, lsl #1'),
    (0xab40fd08, 'adds x8, x8, x0, lsr #63'),
    (0x0e31b801, 'addv b1, v0.8b'),
    (0x4e71b842, 'addv h2, v2.8h'),
    (0x4eb1bb9c, 'addv s28, v28.4s'),
    (0x4e211c42, 'and v2.16b, v2.16b, v1.16b'),
    (0x0e221c21, 'and v1.8b, v1.8b, v2.8b'),
    (0x7200054a, 'ands w10, w10, #3'),
    (0x6a090109, 'ands w9, w8, w9'),
    (0xf2400908, 'ands x8, x8, #7'),
    (0xea080148, 'ands x8, x10, x8'),
    (0x4e621c00, 'bic v0.16b, v0.16b, v2.16b'),
    (0x6a28013f, 'bics wzr, w9, w8'),
    (0x6a7a237f, 'bics wzr, w27, w26, lsr #8'),
    (0xea28013f, 'bics xzr, x9, x8'),
    (0x6ea41ca2, 'bit v2.16b, v5.16b, v4.16b'),
    (0x6e721e33, 'bsl v19.16b, v17.16b, v18.16b'),
    (0x2e781ef3, 'bsl v19.8b, v23.8b, v24.8b'),
    (0x3a411904, 'ccmn w8, #1, #4, ne'),
    (0xba411924, 'ccmn x9, #1, #4, ne'),
    (0x7a400924, 'ccmp w9, #0, #4, eq'),
    (0x7a4ca140, 'ccmp w10, w12, #0, ge'),
    (0xfa401ac4, 'ccmp x22, #0, #4, ne'),
    (0xfa481024, 'ccmp x1, x8, #4, ne'),
    (0x4e209842, 'cmeq v2.16b, v2.16b, #0'),
    (0x6e208c20, 'cmeq v0.16b, v1.16b, v0.16b'),
    (0x6ee28c84, 'cmeq v4.2d, v4.2d, v2.2d'),
    (0x0ea09801, 'cmeq v1.2s, v0.2s, #0'),
    (0x4ea09822, 'cmeq v2.4s, v1.4s, #0'),
    (0x6ea18c43, 'cmeq v3.4s, v2.4s, v1.4s'),
    (0x4e609821, 'cmeq v1.8h, v1.8h, #0'),
    (0x6e618c84, 'cmeq v4.8h, v4.8h, v1.8h'),
    (0x4e223403, 'cmgt v3.16b, v0.16b, v2.16b'),
    (0x4e633421, 'cmgt v1.8h, v1.8h, v3.8h'),
    (0x6e213402, 'cmhi v2.16b, v0.16b, v1.16b'),
    (0x6eb13405, 'cmhi v5.4s, v0.4s, v17.4s'),
    (0x6e603463, 'cmhi v3.8h, v3.8h, v0.8h'),
    (0x2ea43c24, 'cmhs v4.2s, v1.2s, v4.2s'),
    (0x3100069f, 'cmn w20, #1'),
    (0x3140411f, 'cmn w8, #0x10, lsl #12'),
    (0x2b0002bf, 'cmn w21, w0'),
    (0xb100051f, 'cmn x8, #1'),
    (0xab21cd1f, 'cmn x8, w1, sxtw #3'),
    (0xab0e019f, 'cmn x12, x14'),
    (0xab8a653f, 'cmn x9, x10, asr #25'),
    (0xab080d3f, 'cmn x9, x8, lsl #3'),
    (0x7100051f, 'cmp w8, #1'),
    (0x7140191f, 'cmp w8, #6, lsl #12'),
    (0x6b0802df, 'cmp w22, w8'),
    (0x6b88041f, 'cmp w0, w8, asr #1'),
    (0x6b08055f, 'cmp w10, w8, lsl #1'),
    (0x6b480d3f, 'cmp w9, w8, lsr #3'),
    (0x6b29815f, 'cmp w10, w9, sxtb'),
    (0x6b2aa2bf, 'cmp w21, w10, sxth'),
    (0x6b28013f, 'cmp w9, w8, uxtb'),
    (0x6b20219f, 'cmp w12, w0, uxth'),
    (0xf100011f, 'cmp x8, #0'),
    (0xf142015f, 'cmp x10, #0x80, lsl #12'),
    (0xeb2882df, 'cmp x22, w8, sxtb'),
    (0xeb29a11f, 'cmp x8, w9, sxth'),
    (0xeb28c29f, 'cmp x20, w8, sxtw'),
    (0xeb2802bf, 'cmp x21, w8, uxtb'),
    (0xeb2822ff, 'cmp x23, w8, uxth'),
    (0xeb2842ff, 'cmp x23, w8, uxtw'),
    (0xeb08013f, 'cmp x9, x8'),
    (0xeb88787f, 'cmp x3, x8, asr #30'),
    (0xeb08053f, 'cmp x9, x8, lsl #1'),
    (0xeb4a091f, 'cmp x8, x10, lsr #2'),
    (0x0e205800, 'cnt v0.8b, v0.8b'),
    (0x4e010402, 'dup v2.16b, v0.b[0]'),
    (0x4e010c80, 'dup v0.16b, w4'),
    (0x4e180401, 'dup v1.2d, v0.d[1]'),
    (0x4e080d02, 'dup v2.2d, x8'),
    (0x0e0c0447, 'dup v7.2s, v2.s[1]'),
    (0x0e040d21, 'dup v1.2s, w9'),
    (0x0e020c60, 'dup v0.4h, w3'),
    (0x4e1c0411, 'dup v17.4s, v0.s[3]'),
    (0x4e040d46, 'dup v6.4s, w10'),
    (0x4e020d43, 'dup v3.8h, w10'),
    (0x6e201c20, 'eor v0.16b, v1.16b, v0.16b'),
    (0x6e014000, 'ext v0.16b, v0.16b, v1.16b, #8'),
    (0x2e0520a0, 'ext v0.8b, v5.8b, v5.8b, #4'),
    (0x7ea3d420, 'fabd s0, s1, s3'),
    (0x1e60c000, 'fabs d0, d0'),
    (0x1e20c031, 'fabs s17, s1'),
    (0x1e622821, 'fadd d1, d1, d2'),
    (0x1e2028c0, 'fadd s0, s6, s0'),
    (0x4e63d421, 'fadd v1.2d, v1.2d, v3.2d'),
    (0x0e22d462, 'fadd v2.2s, v3.2s, v2.2s'),
    (0x4e30d4a0, 'fadd v0.4s, v5.4s, v16.4s'),
    (0x7e30d884, 'faddp s4, v4.2s'),
    (0x2e25d484, 'faddp v4.2s, v4.2s, v5.2s'),
    (0x1e61a402, 'fccmp d0, d1, #2, ge'),
    (0x1e21a400, 'fccmp s0, s1, #0, ge'),
    (0x4ea0d881, 'fcmeq v1.4s, v4.4s, #0.0'),
    (0x2ea0c8d3, 'fcmge v19.2s, v6.2s, #0.0'),
    (0x6ea0c8d3, 'fcmge v19.4s, v6.4s, #0.0'),
    (0x6e24e4b0, 'fcmge v16.4s, v5.4s, v4.4s'),
    (0x2ea2e422, 'fcmgt v2.2s, v1.2s, v2.2s'),
    (0x6eb3e466, 'fcmgt v6.4s, v3.4s, v19.4s'),
    (0x1e602068, 'fcmp d3, #0.0'),
    (0x1e622020, 'fcmp d1, d2'),
    (0x1e202008, 'fcmp s0, #0.0'),
    (0x1e212000, 'fcmp s0, s1'),
    (0x1e620c21, 'fcsel d1, d1, d2, eq'),
    (0x1e21cc00, 'fcsel s0, s0, s1, gt'),
    (0x1e22c000, 'fcvt d0, s0'),
    (0x1e624000, 'fcvt s0, d0'),
    (0x9e640000, 'fcvtas x0, d0'),
    (0x9e240000, 'fcvtas x0, s0'),
    (0x0e617821, 'fcvtl v1.2d, v1.2s'),
    (0x1e700008, 'fcvtms w8, d0'),
    (0x1e300094, 'fcvtms w20, s4'),
    (0x9e700038, 'fcvtms x24, d1'),
    (0x0e616800, 'fcvtn v0.2s, v0.2d'),
    (0x1e28002b, 'fcvtps w11, s1'),
    (0x1e290008, 'fcvtpu w8, s0'),
    (0x4f7cfc00, 'fcvtzs v0.2d, v0.2d, #4'),
    (0x0ea1b8c6, 'fcvtzs v6.2s, v6.2s'),
    (0x4ea1b8c6, 'fcvtzs v6.4s, v6.4s'),
    (0x1e780008, 'fcvtzs w8, d0'),
    (0x1e58f029, 'fcvtzs w9, d1, #4'),
    (0x1e3800c9, 'fcvtzs w9, s6'),
    (0x1e18e160, 'fcvtzs w0, s11, #8'),
    (0x9e780002, 'fcvtzs x2, d0'),
    (0x9e380074, 'fcvtzs x20, s3'),
    (0x6ea1b863, 'fcvtzu v3.4s, v3.4s'),
    (0x1e790028, 'fcvtzu w8, d1'),
    (0x1e390009, 'fcvtzu w9, s0'),
    (0x1e19d808, 'fcvtzu w8, s0, #0xa'),
    (0x9e790000, 'fcvtzu x0, d0'),
    (0x9e59d00c, 'fcvtzu x12, d0, #0xc'),
    (0x9e390028, 'fcvtzu x8, s1'),
    (0x1e621821, 'fdiv d1, d1, d2'),
    (0x1e201820, 'fdiv s0, s1, s0'),
    (0x6e25fc80, 'fdiv v0.4s, v4.4s, v5.4s'),
    (0x1f410800, 'fmadd d0, d0, d1, d2'),
    (0x1f010800, 'fmadd s0, s0, s1, s2'),
    (0x1e224802, 'fmax s2, s0, s2'),
    (0x1e616800, 'fmaxnm d0, d0, d1'),
    (0x1e216800, 'fmaxnm s0, s0, s1'),
    (0x1e215801, 'fmin s1, s0, s1'),
    (0x1e617800, 'fminnm d0, d0, d1'),
    (0x1e217800, 'fminnm s0, s0, s1'),
    (0x0e23cc44, 'fmla v4.2s, v2.2s, v3.2s'),
    (0x0f8110a6, 'fmla v6.2s, v5.2s, v1.s[0]'),
    (0x4e21ce51, 'fmla v17.4s, v18.4s, v1.4s'),
    (0x4fa01090, 'fmla v16.4s, v4.4s, v0.s[1]'),
    (0x0f8250c1, 'fmls v1.2s, v6.2s, v2.s[0]'),
    (0x4eb6ce15, 'fmls v21.4s, v16.4s, v22.4s'),
    (0x4fb05003, 'fmls v3.4s, v0.4s, v16.s[1]'),
    (0x1e6e1001, 'fmov d1, #1.00000000'),
    (0x9e6703e2, 'fmov d2, xzr'),
    (0x1e2e1001, 'fmov s1, #1.00000000'),
    (0x1e2703e0, 'fmov s0, wzr'),
    (0x6f03f403, 'fmov v3.2d, #0.50000000'),
    (0x0f03f614, 'fmov v20.2s, #1.00000000'),
    (0x4f03f603, 'fmov v3.4s, #1.00000000'),
    (0x1e260009, 'fmov w9, s0'),
    (0x9e66000a, 'fmov x10, d0'),
    (0x1e610800, 'fmul d0, d0, d1'),
    (0x1e230886, 'fmul s6, s4, s3'),
    (0x5f8190c3, 'fmul s3, s6, v1.s[0]'),
    (0x6e62dc21, 'fmul v1.2d, v1.2d, v2.2d'),
    (0x2e21dc22, 'fmul v2.2s, v1.2s, v1.2s'),
    (0x0f8192e1, 'fmul v1.2s, v23.2s, v1.s[0]'),
    (0x6e32de22, 'fmul v2.4s, v17.4s, v18.4s'),
    (0x4f809070, 'fmul v16.4s, v3.4s, v0.s[0]'),
    (0x1e614001, 'fneg d1, d0'),
    (0x1e214001, 'fneg s1, s0'),
    (0x6ee0f884, 'fneg v4.2d, v4.2d'),
    (0x6ea0f8c3, 'fneg v3.4s, v6.4s'),
    (0x1e6b8801, 'fnmul d1, d0, d11'),
    (0x1e248824, 'fnmul s4, s1, s4'),
    (0x4ea1d887, 'frecpe v7.4s, v4.4s'),
    (0x4e24fcf3, 'frecps v19.4s, v7.4s, v4.4s'),
    (0x1e664000, 'frinta d0, d0'),
    (0x1e264000, 'frinta s0, s0'),
    (0x1e67c000, 'frinti d0, d0'),
    (0x1e27c000, 'frinti s0, s0'),
    (0x1e654084, 'frintm d4, d4'),
    (0x1e254092, 'frintm s18, s4'),
    (0x4e619800, 'frintm v0.2d, v0.2d'),
    (0x1e64c000, 'frintp d0, d0'),
    (0x1e24c000, 'frintp s0, s0'),
    (0x1e674000, 'frintx d0, d0'),
    (0x1e274000, 'frintx s0, s0'),
    (0x1e65c000, 'frintz d0, d0'),
    (0x1e25c000, 'frintz s0, s0'),
    (0x6ea1d843, 'frsqrte v3.4s, v2.4s'),
    (0x4ea4fc64, 'frsqrts v4.4s, v3.4s, v4.4s'),
    (0x1e61c020, 'fsqrt d0, d1'),
    (0x1e21c020, 'fsqrt s0, s1'),
    (0x6ea1f800, 'fsqrt v0.4s, v0.4s'),
    (0x1e603822, 'fsub d2, d1, d0'),
    (0x1e203820, 'fsub s0, s1, s0'),
    (0x0ea1d484, 'fsub v4.2s, v4.2s, v1.2s'),
    (0x4ea5d484, 'fsub v4.4s, v4.4s, v5.4s'),
    (0x4cdf27e0, 'ld1 {v0.8h, v1.8h, v2.8h, v3.8h}, [sp], #64'),
    (0x4c402570, 'ld1 {v16.8h, v17.8h, v18.8h, v19.8h}, [x11]'),
    (0x4cdf2570, 'ld1 {v16.8h, v17.8h, v18.8h, v19.8h}, [x11], #64'),
    (0x4cdfa7e0, 'ld1 {v0.8h, v1.8h}, [sp], #32'),
    (0x4c40a570, 'ld1 {v16.8h, v17.8h}, [x11]'),
    (0x4cdfa570, 'ld1 {v16.8h, v17.8h}, [x11], #32'),
    (0x4d408500, 'ld1 {v0.d}[1], [x8]'),
    (0x0ddf403e, 'ld1 {v30.h}[0], [x1], #2'),
    (0x4d409125, 'ld1 {v5.s}[3], [x9]'),
    (0x4ddf9107, 'ld1 {v7.s}[3], [x8], #4'),
    (0x4dd89341, 'ld1 {v1.s}[3], [x26], x24'),
    (0x4d40c040, 'ld1r {v0.16b}, [x2]'),
    (0x4ddfc100, 'ld1r {v0.16b}, [x8], #1'),
    (0x0ddfc825, 'ld1r {v5.2s}, [x1], #4'),
    (0x4d40c944, 'ld1r {v4.4s}, [x10]'),
    (0x4ddfca06, 'ld1r {v6.4s}, [x16], #4'),
    (0x4c408180, 'ld2 {v0.16b, v1.16b}, [x12]'),
    (0x4c408dc4, 'ld2 {v4.2d, v5.2d}, [x14]'),
    (0x4c4089e3, 'ld2 {v3.4s, v4.4s}, [x15]'),
    (0x4cdf89a1, 'ld2 {v1.4s, v2.4s}, [x13], #32'),
    (0x0dff403e, 'ld2 {v30.h, v31.h}[0], [x1], #4'),
    (0x4c404dc3, 'ld3 {v3.2d, v4.2d, v5.2d}, [x14]'),
    (0x4cdf4dc0, 'ld3 {v0.2d, v1.2d, v2.2d}, [x14], #48'),
    (0x0c400900, 'ld4 {v0.2s, v1.2s, v2.2s, v3.2s}, [x8]'),
    (0x4c400843, 'ld4 {v3.4s, v4.4s, v5.4s, v6.4s}, [x2]'),
    (0x0d606204, 'ld4 {v4.h, v5.h, v6.h, v7.h}[0], [x16]'),
    (0x0dff603c, 'ld4 {v28.h, v29.h, v30.h, v31.h}[0], [x1], #8'),
    (0x0deea020, 'ld4 {v0.s, v1.s, v2.s, v3.s}[0], [x1], x14'),
    (0x6d4123e9, 'ldp d9, d8, [sp, #0x10]'),
    (0x6d4007e0, 'ldp d0, d1, [sp]'),
    (0x6cc323e9, 'ldp d9, d8, [sp], #0x30'),
    (0x6d420420, 'ldp d0, d1, [x1, #0x20]'),
    (0x6d400901, 'ldp d1, d2, [x8]'),
    (0xad4413e3, 'ldp q3, q4, [sp, #0x80]'),
    (0xad4007e0, 'ldp q0, q1, [sp]'),
    (0xacc103e1, 'ldp q1, q0, [sp], #0x20'),
    (0xad4b1263, 'ldp q3, q4, [x19, #0x160]'),
    (0xad400c02, 'ldp q2, q3, [x0]'),
    (0xacc20dc2, 'ldp q2, q3, [x14], #0x40'),
    (0x2d4613e3, 'ldp s3, s4, [sp, #0x30]'),
    (0x2d4007e0, 'ldp s0, s1, [sp]'),
    (0x2d418aa1, 'ldp s1, s2, [x21, #0xc]'),
    (0x2d401524, 'ldp s4, s5, [x9]'),
    (0x2cc20961, 'ldp s1, s2, [x11], #0x10'),
    (0x3d4063e0, 'ldr b0, [sp, #0x18]'),
    (0x3d416800, 'ldr b0, [x0, #0x5a]'),
    (0x3c6ac900, 'ldr b0, [x8, w10, sxtw]'),
    (0x3c696900, 'ldr b0, [x8, x9]'),
    (0x3d400100, 'ldr b0, [x8]'),
    (0xfd400be8, 'ldr d8, [sp, #0x10]'),
    (0xfd4003e3, 'ldr d3, [sp]'),
    (0xfc4407e8, 'ldr d8, [sp], #0x40'),
    (0xfd43bd01, 'ldr d1, [x8, #0x778]'),
    (0xfc408c02, 'ldr d2, [x0, #8]!'),
    (0xfc68d820, 'ldr d0, [x1, w8, sxtw #3]'),
    (0xfc715a41, 'ldr d1, [x18, w17, uxtw #3]'),
    (0xfc687820, 'ldr d0, [x1, x8, lsl #3]'),
    (0xfc6a6920, 'ldr d0, [x9, x10]'),
    (0xfd400260, 'ldr d0, [x19]'),
    (0xfc408501, 'ldr d1, [x8], #8'),
    (0x7d419fe0, 'ldr h0, [sp, #0xce]'),
    (0x7d4003e0, 'ldr h0, [sp]'),
    (0x7d406207, 'ldr h7, [x16, #0x30]'),
    (0x7c6b5986, 'ldr h6, [x12, w11, uxtw #1]'),
    (0x7c697900, 'ldr h0, [x8, x9, lsl #1]'),
    (0x7c6a6900, 'ldr h0, [x8, x10]'),
    (0x7d400103, 'ldr h3, [x8]'),
    (0x3dc00be2, 'ldr q2, [sp, #0x20]'),
    (0x3dc003e5, 'ldr q5, [sp]'),
    (0x3cc307e0, 'ldr q0, [sp], #0x30'),
    (0x3dc06264, 'ldr q4, [x19, #0x180]'),
    (0x3cc10f64, 'ldr q4, [x27, #0x10]!'),
    (0x3ce8d920, 'ldr q0, [x9, w8, sxtw #4]'),
    (0x3ce85921, 'ldr q1, [x9, w8, uxtw #4]'),
    (0x3ce97900, 'ldr q0, [x8, x9, lsl #4]'),
    (0x3cf96b80, 'ldr q0, [x28, x25]'),
    (0x3dc00283, 'ldr q3, [x20]'),
    (0x3cc20743, 'ldr q3, [x26], #0x20'),
    (0xbd4027e0, 'ldr s0, [sp, #0x24]'),
    (0xbd4003e0, 'ldr s0, [sp]'),
    (0xbd411660, 'ldr s0, [x19, #0x114]'),
    (0xbc424ea2, 'ldr s2, [x21, #0x24]!'),
    (0xbc69d901, 'ldr s1, [x8, w9, sxtw #2]'),
    (0xbc695909, 'ldr s9, [x8, w9, uxtw #2]'),
    (0xbc697901, 'ldr s1, [x8, x9, lsl #2]'),
    (0xbc756900, 'ldr s0, [x8, x21]'),
    (0xbd400001, 'ldr s1, [x0]'),
    (0xbc404521, 'ldr s1, [x9], #4'),
    (0x3c5da3a0, 'ldur b0, [x29, #-0x26]'),
    (0xfc454100, 'ldur d0, [x8, #0x54]'),
    (0x7c5d83a0, 'ldur h0, [x29, #-0x28]'),
    (0x3cc483e0, 'ldur q0, [sp, #0x48]'),
    (0x3cce8260, 'ldur q0, [x19, #0xe8]'),
    (0xbc5fc3a1, 'ldur s1, [x29, #-4]'),
    (0x4eb19410, 'mla v16.4s, v0.4s, v17.4s'),
    (0x5e1c0400, 'mov s0, v0.s[3]'),
    (0x4ea01c08, 'mov v8.16b, v0.16b'),
    (0x6e1804a4, 'mov v4.d[1], v5.d[0]'),
    (0x4e181d56, 'mov v22.d[1], x10'),
    (0x4e061d63, 'mov v3.h[1], w11'),
    (0x6e1c2625, 'mov v5.s[3], v17.s[1]'),
    (0x4e041d22, 'mov v2.s[0], w9'),
    (0x0e1c3c09, 'mov w9, v0.s[3]'),
    (0x4e183e69, 'mov x9, v19.d[1]'),
    (0x2f00e401, 'movi d1, #0000000000000000'),
    (0x4f00e541, 'movi v1.16b, #0xa'),
    (0x6f00e407, 'movi v7.2d, #0000000000000000'),
    (0x0f000420, 'movi v0.2s, #1'),
    (0x0f0567f8, 'movi v24.2s, #0xbf, lsl #24'),
    (0x4f000420, 'movi v0.4s, #1'),
    (0x4f0167e3, 'movi v3.4s, #0x3f, lsl #24'),
    (0x4f0387e0, 'movi v0.8h, #0x7f'),
    (0x4f07a700, 'movi v0.8h, #0xf8, lsl #8'),
    (0x4eb09c30, 'mul v16.4s, v1.4s, v16.4s'),
    (0x4fa08000, 'mul v0.4s, v0.4s, v0.s[1]'),
    (0x6e205821, 'mvn v1.16b, v1.16b'),
    (0x6f000511, 'mvni v17.4s, #8'),
    (0x6f04a402, 'mvni v2.8h, #0x80, lsl #8'),
    (0x2ea0b821, 'neg v1.2s, v1.2s'),
    (0x6ea0b8c6, 'neg v6.4s, v6.4s'),
    (0xeb0f03ef, 'negs x15, x15'),
    (0xfa0e03ee, 'ngcs x14, x14'),
    (0x4ea41c63, 'orr v3.16b, v3.16b, v4.16b'),
    (0x0ea41ca4, 'orr v4.8b, v5.8b, v4.8b'),
    (0x4e201800, 'rev16 v0.16b, v0.16b'),
    (0x6e200863, 'rev32 v3.16b, v3.16b'),
    (0x4e200800, 'rev64 v0.16b, v0.16b'),
    (0x0ea00800, 'rev64 v0.2s, v0.2s'),
    (0x4ea00842, 'rev64 v2.4s, v2.4s'),
    (0x7a080084, 'sbcs w4, w4, w8'),
    (0xfa0c0084, 'sbcs x4, x4, x12'),
    (0x5e61d821, 'scvtf d1, d1'),
    (0x1e620321, 'scvtf d1, w25'),
    (0x9e620101, 'scvtf d1, x8'),
    (0x5e21d8c6, 'scvtf s6, s6'),
    (0x1e220040, 'scvtf s0, w2'),
    (0x9e220000, 'scvtf s0, x0'),
    (0x4e61d800, 'scvtf v0.2d, v0.2d'),
    (0x0e21d8c6, 'scvtf v6.2s, v6.2s'),
    (0x4e21d8c6, 'scvtf v6.4s, v6.4s'),
    (0x4f0f5610, 'shl v16.16b, v16.16b, #7'),
    (0x4f435442, 'shl v2.2d, v2.2d, #3'),
    (0x4f245463, 'shl v3.4s, v3.4s, #4'),
    (0x4f1f5484, 'shl v4.8h, v4.8h, #0xf'),
    (0x2ea13825, 'shll v5.2d, v1.2s, #32'),
    (0x0f208491, 'shrn v17.2s, v4.2d, #0x20'),
    (0x4ea76442, 'smax v2.4s, v2.4s, v7.4s'),
    (0x4eb0a800, 'smaxv s0, v0.4s'),
    (0x0ea58040, 'smlal v0.2d, v2.2s, v5.2s'),
    (0x0f862080, 'smlal v0.2d, v4.2s, v6.s[0]'),
    (0x0e78821c, 'smlal v28.4s, v16.4h, v24.4h'),
    (0x4e78821c, 'smlal2 v28.4s, v16.8h, v24.8h'),
    (0x0ea1c000, 'smull v0.2d, v0.2s, v1.2s'),
    (0x4ea1c044, 'smull2 v4.2d, v2.4s, v1.4s'),
    (0x0ea00c42, 'sqadd v2.2s, v2.2s, v0.2s'),
    (0x4ea00c20, 'sqadd v0.4s, v1.4s, v0.4s'),
    (0x5f119f9c, 'sqrshrn h28, s28, #0xf'),
    (0x0f329c06, 'sqrshrn v6.2s, v0.2d, #0xe'),
    (0x4f319c61, 'sqrshrn2 v1.4s, v3.2d, #0xf'),
    (0x0f229400, 'sqshrn v0.2s, v0.2d, #0x1e'),
    (0x0ea02c42, 'sqsub v2.2s, v2.2s, v0.2s'),
    (0x0f20a421, 'sshll v1.2d, v1.2s, #0'),
    (0x0f10a4c6, 'sshll v6.4s, v6.4h, #0'),
    (0x4f090610, 'sshr v16.16b, v16.16b, #7'),
    (0x4f310600, 'sshr v0.4s, v16.4s, #0xf'),
    (0x4f110484, 'sshr v4.8h, v4.8h, #0xf'),
    (0x4c002570, 'st1 {v16.8h, v17.8h, v18.8h, v19.8h}, [x11]'),
    (0x4c9f2570, 'st1 {v16.8h, v17.8h, v18.8h, v19.8h}, [x11], #64'),
    (0x4c00a570, 'st1 {v16.8h, v17.8h}, [x11]'),
    (0x4c9fa5a0, 'st1 {v0.8h, v1.8h}, [x13], #32'),
    (0x4d008500, 'st1 {v0.d}[1], [x8]'),
    (0x0d9f405c, 'st1 {v28.h}[0], [x2], #2'),
    (0x4d009100, 'st1 {v0.s}[3], [x8]'),
    (0x0d9f8006, 'st1 {v6.s}[0], [x0], #4'),
    (0x0d998020, 'st1 {v0.s}[0], [x1], x25'),
    (0x4c0081a1, 'st2 {v1.16b, v2.16b}, [x13]'),
    (0x4c008dc0, 'st2 {v0.2d, v1.2d}, [x14]'),
    (0x4c9f8d04, 'st2 {v4.2d, v5.2d}, [x8], #32'),
    (0x0c008904, 'st2 {v4.2s, v5.2s}, [x8]'),
    (0x0c9f8923, 'st2 {v3.2s, v4.2s}, [x9], #16'),
    (0x4c0089c1, 'st2 {v1.4s, v2.4s}, [x14]'),
    (0x0dbf405c, 'st2 {v28.h, v29.h}[0], [x2], #4'),
    (0x0c000a00, 'st4 {v0.2s, v1.2s, v2.2s, v3.2s}, [x16]'),
    (0x0dbf605c, 'st4 {v28.h, v29.h, v30.h, v31.h}[0], [x2], #8'),
    (0x6d0123e9, 'stp d9, d8, [sp, #0x10]'),
    (0x6dbd23e9, 'stp d9, d8, [sp, #-0x30]!'),
    (0x6d011943, 'stp d3, d6, [x10, #0x10]'),
    (0x6d000941, 'stp d1, d2, [x10]'),
    (0x6cbf06e0, 'stp d0, d1, [x23], #-0x10'),
    (0xad031fe6, 'stp q6, q7, [sp, #0x60]'),
    (0xadbf7bff, 'stp q31, q30, [sp, #-0x20]!'),
    (0xad0007e0, 'stp q0, q1, [sp]'),
    (0xad0b0660, 'stp q0, q1, [x19, #0x160]'),
    (0xad000660, 'stp q0, q1, [x19]'),
    (0xac810540, 'stp q0, q1, [x10], #0x20'),
    (0x2d0207e0, 'stp s0, s1, [sp, #0x10]'),
    (0x2db45bf4, 'stp s20, s22, [sp, #-0x60]!'),
    (0x2d0017e4, 'stp s4, s5, [sp]'),
    (0x2d010000, 'stp s0, s0, [x0, #8]'),
    (0x2d000a61, 'stp s1, s2, [x19]'),
    (0x2c817408, 'stp s8, s29, [x0], #8'),
    (0xfd000be8, 'str d8, [sp, #0x10]'),
    (0xfc1c0fe8, 'str d8, [sp, #-0x40]!'),
    (0xfd0003e0, 'str d0, [sp]'),
    (0xfd008107, 'str d7, [x8, #0x100]'),
    (0xfc008d00, 'str d0, [x8, #8]!'),
    (0xfc28d920, 'str d0, [x9, w8, sxtw #3]'),
    (0xfc285b00, 'str d0, [x24, w8, uxtw #3]'),
    (0xfc297981, 'str d1, [x12, x9, lsl #3]'),
    (0xfc296948, 'str d8, [x10, x9]'),
    (0xfd000261, 'str d1, [x19]'),
    (0xfc008500, 'str d0, [x8], #8'),
    (0x3d800fe0, 'str q0, [sp, #0x30]'),
    (0x3c9f0fe0, 'str q0, [sp, #-0x10]!'),
    (0x3d8003e5, 'str q5, [sp]'),
    (0x3d806262, 'str q2, [x19, #0x180]'),
    (0x3c888e80, 'str q0, [x20, #0x88]!'),
    (0x3cba7a81, 'str q1, [x20, x26, lsl #4]'),
    (0x3cb96904, 'str q4, [x8, x25]'),
    (0x3d800280, 'str q0, [x20]'),
    (0x3c810400, 'str q0, [x0], #0x10'),
    (0xbd001be2, 'str s2, [sp, #0x18]'),
    (0xbd0003e0, 'str s0, [sp]'),
    (0xbd000800, 'str s0, [x0, #8]'),
    (0xbc028c2c, 'str s12, [x1, #0x28]!'),
    (0xbc2bd903, 'str s3, [x8, w11, sxtw #2]'),
    (0xbc285a60, 'str s0, [x19, w8, uxtw #2]'),
    (0xbc287ae9, 'str s9, [x23, x8, lsl #2]'),
    (0xbc356900, 'str s0, [x8, x21]'),
    (0xbd000000, 'str s0, [x0]'),
    (0xbc0046c0, 'str s0, [x22], #4'),
    (0xfc01c3e0, 'stur d0, [sp, #0x1c]'),
    (0xfc004020, 'stur d0, [x1, #4]'),
    (0x3c8d83e0, 'stur q0, [sp, #0xd8]'),
    (0x3c858000, 'stur q0, [x0, #0x58]'),
    (0xbc1e83a0, 'stur s0, [x29, #-0x18]'),
    (0x2ea88400, 'sub v0.2s, v0.2s, v8.2s'),
    (0x6ebc879c, 'sub v28.4s, v28.4s, v28.4s'),
    (0x71000673, 'subs w19, w19, #1'),
    (0x714021b0, 'subs w16, w13, #8, lsl #12'),
    (0x6b080149, 'subs w9, w10, w8'),
    (0x6b4a4129, 'subs w9, w9, w10, lsr #16'),
    (0x6b34214a, 'subs w10, w10, w20, uxth'),
    (0xf1000515, 'subs x21, x8, #1'),
    (0xf1400718, 'subs x24, x24, #1, lsl #12'),
    (0xeb090100, 'subs x0, x8, x9'),
    (0xeb04802a, 'subs x10, x1, x4, lsl #32'),
    (0x4e010000, 'tbl v0.16b, {v0.16b}, v1.16b'),
    (0x0e0220a1, 'tbl v1.8b, {v5.16b, v6.16b}, v2.8b'),
    (0x0e000224, 'tbl v4.8b, {v17.16b}, v0.8b'),
    (0x4e802840, 'trn1 v0.4s, v2.4s, v0.4s'),
    (0x4e806820, 'trn2 v0.4s, v1.4s, v0.4s'),
    (0x721d011f, 'tst w8, #8'),
    (0x6a08013f, 'tst w9, w8'),
    (0x6a48155f, 'tst w10, w8, lsr #5'),
    (0xf240017f, 'tst x11, #1'),
    (0xea09011f, 'tst x8, x9'),
    (0x2e303800, 'uaddlv h0, v0.8b'),
    (0x2ea51021, 'uaddw v1.2d, v1.2d, v5.2s'),
    (0x7e61d800, 'ucvtf d0, d0'),
    (0x1e630140, 'ucvtf d0, w10'),
    (0x9e630000, 'ucvtf d0, x0'),
    (0x7e21d800, 'ucvtf s0, s0'),
    (0x1e230061, 'ucvtf s1, w3'),
    (0x9e230101, 'ucvtf s1, x8'),
    (0x6e61d800, 'ucvtf v0.2d, v0.2d'),
    (0x0e153c49, 'umov w9, v2.b[0xa]'),
    (0x0e173c50, 'umov w16, v2.b[0xb]'),
    (0x0e193c4f, 'umov w15, v2.b[0xc]'),
    (0x0e1b3c4b, 'umov w11, v2.b[0xd]'),
    (0x0e1d3c48, 'umov w8, v2.b[0xe]'),
    (0x0e1f3c49, 'umov w9, v2.b[0xf]'),
    (0x0e033c48, 'umov w8, v2.b[1]'),
    (0x0e023c4a, 'umov w10, v2.h[0]'),
    (0x6ef344d3, 'ushl v19.2d, v6.2d, v19.2d'),
    (0x2ea14400, 'ushl v0.2s, v0.2s, v1.2s'),
    (0x6ea64406, 'ushl v6.4s, v0.4s, v6.4s'),
    (0x2f20a400, 'ushll v0.2d, v0.2s, #0'),
    (0x2f10a443, 'ushll v3.4s, v2.4h, #0'),
    (0x2f08a422, 'ushll v2.8h, v1.8b, #0'),
    (0x6f10a442, 'ushll2 v2.4s, v2.8h, #0'),
    (0x6f08a421, 'ushll2 v1.8h, v1.16b, #0'),
    (0x2f3f0466, 'ushr v6.2s, v3.2s, #1'),
    (0x0ea128c0, 'xtn v0.2s, v6.2d'),
    (0x0e612863, 'xtn v3.4h, v3.4s'),
    (0x0e212865, 'xtn v5.8b, v3.8h'),
    (0x4e212864, 'xtn2 v4.16b, v3.8h'),
    (0x0e933a45, 'zip1 v5.2s, v18.2s, v19.2s'),
    (0x4e933a46, 'zip1 v6.4s, v18.4s, v19.4s'),
    (0x0e817860, 'zip2 v0.2s, v3.2s, v1.2s'),
    (0x4e807820, 'zip2 v0.4s, v1.4s, v0.4s'),
]


def cset(rd, cond):
    """CSET w<rd>, <cond>: CSINC w<rd>, wzr, wzr, invert(cond)."""
    return 0x1A9F07E0 | ((cond ^ 1) << 12) | rd


def random_integers(count, seed):
    """Integer instructions that don't set NZCV, each field anything the encoding allows (registers, shifts, rotated
    masks, conditions): the forms above are the shapes one game uses. The same ones for a seed."""
    r = random.Random(seed)
    shapes = [  # (the fixed bits, how many of the low bits are free, how often)
        (0x12000000, 23, 0x60000000, 3), (0x12800000, 23, 0x60000000, 2), (0x13000000, 23, 0x60000000, 4),
        (0x13800000, 21, 0x00400000, 1), (0x0A000000, 24, 0x60000000, 3), (0x1A800000, 21, 0x40000000, 2),
        (0x1B000000, 16, 0x40008000 & 0, 1), (0x1B008000, 15, 0, 1), (0x9B200000, 15, 0x00808000, 1),
        (0x9B407C00, 10, 0x00800000, 1), (0x1AC00800, 10, 0x00000400, 1), (0x1AC02000, 10, 0x00000C00, 2),
        (0x5AC00000, 10, 0x00001C00, 2), (0x1AC04000, 10, 0x00001C00, 1), (0x11000000, 23, 0x40000000, 1),
        (0x0B000000, 24, 0x40000000, 2), (0x0B200000, 13, 0x4000E000, 1), (0x1A000000, 10, 0x40000000, 1)]
    weights = [s[3] for s in shapes]
    words = []
    while len(words) < count:
        fixed, free, also, _ = r.choices(shapes, weights)[0]
        w = fixed | r.getrandbits(free) | (r.getrandbits(32) & also)
        if not fixed >> 31:
            w |= r.getrandbits(1) << 31
        if (fixed & 0x1F000000) in (0x1A000000, 0x1B000000):  # (the second source, where the free bits don't reach it)
            w |= r.getrandbits(5) << 16 if fixed != 0x5AC00000 else 0
        if fixed in (0x13000000, 0x13800000):
            w = w & ~(1 << 22) | (w >> 31) << 22
        words.append(w)
    return words


def crypto(seed):
    """Every instruction of the crypto extension, with registers at random out of six."""
    r = random.Random(seed)
    two = [0x4E284800, 0x4E285800, 0x4E286800, 0x4E287800, 0x5E280800, 0x5E281800, 0x5E282800]
    three = [0x5E000000 | k << 12 for k in range(7)] + [0x0EE0E000, 0x4EE0E000]
    return [w | r.randrange(6) | r.randrange(6) << 5 | (r.randrange(6) << 16 if w in three else 0)
            for w in two + three for _ in range(4)]


def rounded_shifts():
    """SRSHR, SRSRA, URSHR and URSRA (this game has none): every lane size by one, by half and by the whole lane, where
    only the rounding bit is left."""
    words = []
    for opcode in (0x0F002400, 0x0F003400, 0x2F002400, 0x2F003400):
        for bits in (8, 16, 32, 64):
            for shift in (1, bits // 2, bits):
                word = opcode | (2 * bits - shift) << 16 | 1 << 5 | 2
                words += [word | 1 << 30] + ([word | 0x50000000] if bits == 64 else [word])
    return words


def other_registers(cs, seed):
    """Each form above that isn't a load or store, once more with registers at random out of four, so that the target
    is often a source as well (a write before the last read of it shows)."""
    r = random.Random(seed)
    numbers = re.compile(r"\b([bhsdqvwx])\d+\b|\b[wx]zr\b|\bw?sp\b")
    words = []
    for w, _ in FORMS:
        was = next(cs.disasm(struct.pack("<I", w), 0))
        if was.mnemonic.startswith(("ld", "st", "prfm")):
            continue
        shape = lambda i: (i.mnemonic, re.sub(r"\[[0-3]?\d?\]$", "[]", numbers.sub(lambda m: m[1] or "x", i.op_str)))
        for _ in range(8):  # (a field that is no register changes the shape: tried again with fewer)
            now = w
            for at in (0, 5, 16, 10):
                if r.random() < 0.7 and (at != 10 or w & 0xFF000000 == 0x1F000000):
                    now = now & ~(31 << at) | r.randrange(4) << at
            ins = next(cs.disasm(struct.pack("<I", now), 0), None)
            if now != w and ins and shape(ins) == shape(was):
                words.append(now)
                break
    return words


def build():
    import capstone
    cs = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
    words, funcs, info = [], [], []
    seed = int(os.environ.get("CPU_SEMANTICS_SEED", "1"))
    count = int(os.environ.get("CPU_SEMANTICS_RANDOM", "300"))
    for w, text in FORMS + [(w, None) for w in random_integers(count, seed) + other_registers(cs, seed) + crypto(seed) + rounded_shifts()]:
        ins = next(cs.disasm(struct.pack("<I", w), 0), None)
        if not ins and text is None:  # no such instruction
            continue
        op = ins.op_str
        xs = {int(n) for n in re.findall(r"\b[wx](\d+)\b", op)}
        vs = {int(n) for n in re.findall(r"\b[vqdshb](\d+)\b", op)}
        m = re.search(r"\[(x\d+|sp)", op)
        base = -1 if not m else (31 if m.group(1) == "sp" else int(m.group(1)[1:]))
        m = re.search(r"\[\w+, [wx](\d+)", op) or re.search(r"\], x(\d+)$", op)
        index = int(m.group(1)) if m else -1
        seq = [w]
        if ins.mnemonic in FLAG_SETTERS:
            free = [r for r in range(29) if r not in xs and r != base and r != index]
            seq += [cset(free[k], k) for k in range(14)]
        funcs.append(len(words) * 4)
        words += seq + [RET]
        words += [0] * (-len(words) % 16)
        info.append(SimpleNamespace(words=seq, text=f"{ins.mnemonic} {op}", base=base, index=index,
                                    xin=sum(1 << r for r in xs if r < 32), vin=sum(1 << r for r in vs)))
        if text is not None and f"{ins.mnemonic} {op}".strip() != text:
            print(f"FAIL: {w:#010x} disassembles as {ins.mnemonic} {op}, not {text}")
            return None
    code = b"".join(struct.pack("<I", w) for w in words)
    ends = funcs[1:] + [len(code)]
    insns = {a: (mn, op) for a, _, mn, op in cs.disasm_lite(code, 0)}
    fns = [SimpleNamespace(start=s, end=e, name="") for s, e in zip(funcs, ends)]
    for f in fns:  # trailing padding words are not part of a function
        while f.end > f.start + 4 and struct.unpack_from("<I", code, f.end - 4)[0] == 0:
            f.end -= 4
    image = code + bytes(-len(code) % 0x1000)
    mod = SimpleNamespace(image=image, bss=(len(image), 0x1000), data=(0, len(image)), relocs=[], text=(0, len(code)))
    an = SimpleNamespace(module=mod, functions=fns, jump_tables={}, plt={}, insns=insns, names={})
    return an, info


def write(path, an, info):
    from recomp import abi, emit
    summary = abi.summarize(an)
    opt = emit.Options.optimized()
    bodies = []
    for tag, o, s in (("p", emit.Options(), None), ("o", opt, summary)):
        e = emit.Emitter(an, prefix=tag, opts=o, abi=s)
        bodies += [e.function(f) for f in an.functions]
        if e.unhandled:
            print(f"FAIL: {tag}: unhandled {dict(e.unhandled)}")
            return False
    with open(path, "w") as out:
        out.write('#include "cpu_semantics.h"\n\n#define NXB 0ull\n\n')
        for f in an.functions:
            out.write(f"void p_{f.start:08X}(nx::CPU& c);\nvoid o_{f.start:08X}(nx::CPU& c);\n")
        out.write("\n" + "\n\n".join(bodies) + "\n\nnamespace sem {\nconst Form forms[] = {\n")
        for f, i in zip(an.functions, info):
            ws = ", ".join(f"{w:#010x}" for w in i.words)
            out.write(f'    {{{{{ws}}}, {len(i.words)}, "{i.text}", p_{f.start:08X}, o_{f.start:08X}, {i.base}, '
                      f'{i.index}, {i.xin:#x}u, {i.vin:#x}u, {str(not opt.flags_locals).lower()}}},\n')
        out.write("};\nconst size_t count = sizeof(forms) / sizeof(forms[0]);\n}  // namespace sem\n")
    return True


def compiler():
    cxx = os.environ.get("CXX")
    if cxx:
        return [cxx]
    try:
        import ziglang  # noqa: F401
        return [sys.executable, "-m", "ziglang", "c++"]
    except ImportError:
        return shutil.which("clang++") and ["clang++"] or shutil.which("g++") and ["g++"]


def main():
    try:
        import capstone  # noqa: F401
    except ImportError as e:
        print(f"skip: cpu semantics ({e})")
        return 0
    built = build()
    if not built:
        return 1
    an, info = built
    cxx = compiler()
    if not cxx:
        print("skip: cpu semantics run (no C++ compiler: set CXX)")
        return 0
    tmp = tempfile.mkdtemp(prefix="cpu_semantics_")
    try:
        gen = os.path.join(tmp, "gen_forms.cpp")
        if not write(gen, an, info):
            return 1
        flags = ["-std=c++23", "-O2", "-ffp-contract=off", "-fno-strict-aliasing", "-I", os.path.join(ROOT, "runtime", "include"),
                 "-I", HERE]
        if platform.machine().lower() in ("x86_64", "amd64"):
            flags.append("-mcx16")
        exe = os.path.join(tmp, "cpu_semantics.exe")
        libs = [] if os.name == "nt" else ["-pthread"]
        cmd = cxx + flags + ["-w", os.path.join(HERE, "cpu_semantics_main.cpp"), os.path.join(HERE, "cpu_ref.cpp"), gen,
                             "-o", exe] + libs
        # zig builds the C++ library for the target into its global cache. A fresh cache each run rebuilt it every
        # time (most of the test: about a minute idle, past 300 s while other builds loaded every core); one shared
        # between runs (zig locks it, so parallel runs are safe) builds it once. This run's own objects stay in tmp.
        zig_cache = os.environ.get("ZIG_GLOBAL_CACHE_DIR") or os.path.join(tempfile.gettempdir(), "qilin-toad-zig-cache")
        env = dict(os.environ, ZIG_GLOBAL_CACHE_DIR=zig_cache, ZIG_LOCAL_CACHE_DIR=os.path.join(tmp, "zc"))
        r = subprocess.run(cmd, capture_output=True, text=True, env=env)
        if r.returncode:
            print(f"FAIL: build: {r.stderr[-3000:]}")
            return 1
        runs = os.environ.get("CPU_SEMANTICS_RUNS", "3000")
        r = subprocess.run([exe, runs], capture_output=True, text=True, timeout=1200)
        print(r.stdout.rstrip() or r.stderr[-1000:])
        return r.returncode
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
