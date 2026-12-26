#!/usr/bin/env python3
"""Checks without game files: the Switch container readers (tools/switch/nsp.py, nso_info.py) on containers made here,
and the lifter (recomp/emit.py) on one encoding of every instruction form the game's main and sdk use.

Exit 0 when every check passes. The lifter part needs capstone."""
import hashlib
import io
import os
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'switch'))
sys.path.insert(0, ROOT)

failures = []


def check(cond, what):
    if not cond:
        failures.append(what)
        print(f'FAIL: {what}')


def make_pfs0(files):
    names = b''
    entries = b''
    data = b''
    for name, blob in files:
        entries += struct.pack('<QQII', len(data), len(blob), len(names), 0)
        names += name.encode() + b'\0'
        data += blob
    names += b'\0' * (-len(names) % 4)
    return b'PFS0' + struct.pack('<III', len(files), len(names), 0) + entries + names + data


def test_pfs0():
    import nsp
    img = make_pfs0([('main', b'A' * 10), ('main.npdm', b'npdm'), ('sdk', b'')])
    es = nsp.parse_pfs0(lambda o, n: img[o:o + n])
    check([e.name for e in es] == ['main', 'main.npdm', 'sdk'], 'PFS0 names')
    check(img[es[1].offset:es[1].offset + es[1].size] == b'npdm', 'PFS0 data offset')


def test_card_image():
    """A cartridge image's secure partition, with and without the card's key area in front."""
    import nsp

    def hfs0(files):
        names = entries = data = b''
        for name, blob in files:
            entries += struct.pack('<QQI', len(data), len(blob), len(names)) + b'\0' * 0x2C
            names += name.encode() + b'\0'
            data += blob
        return b'HFS0' + struct.pack('<III', len(files), len(names), 0) + entries + names + data
    card = bytearray(0xF000)
    card[0x100:0x104] = b'HEAD'
    struct.pack_into('<Q', card, 0x130, 0xF000)
    card += hfs0([('normal', hfs0([])), ('secure', hfs0([('a.nca', b'one'), ('b.cnmt.nca', b'two2')]))])
    for img in (bytes(card), b'\0' * 0x1000 + bytes(card)):
        es = nsp.container_entries(lambda o, n, img=img: img[o:o + n])
        check([(e.name, img[e.offset:e.offset + e.size]) for e in es] == [('a.nca', b'one'), ('b.cnmt.nca', b'two2')],
              'nsp.py: the files of a cartridge image')


def make_romfs():
    # Root with file "a.txt" and directory "d" holding "b.bin".
    dirs = bytearray()
    root = len(dirs)
    dirs += struct.pack('<6I', 0, 0xFFFFFFFF, 0x18, 0, 0xFFFFFFFF, 0)
    d = len(dirs)
    dirs += struct.pack('<6I', root, 0xFFFFFFFF, 0xFFFFFFFF, 0x28, 0xFFFFFFFF, 1) + b'd\0\0\0'
    files = bytearray()
    files += struct.pack('<IIQQII', root, 0xFFFFFFFF, 0, 5, 0xFFFFFFFF, 5) + b'a.txt\0\0\0'
    files += struct.pack('<IIQQII', d, 0xFFFFFFFF, 8, 3, 0xFFFFFFFF, 5) + b'b.bin\0\0\0'
    data = b'hello\0\0\0xyz'
    hdr_size = 0x50
    dm, fm = hdr_size, hdr_size + len(dirs)
    data_off = (fm + len(files) + 15) & ~15
    hdr = struct.pack('<10Q', hdr_size, 0, 0, dm, len(dirs), 0, 0, fm, len(files), data_off)
    img = bytearray(hdr) + dirs + files
    img += b'\0' * (data_off - len(img)) + data
    return bytes(img)


def test_content_records():
    """What a content meta says of the NSP's files, and a file held against it."""
    import nsp
    nca = bytes(range(256)) * 3
    record = hashlib.sha256(nca).digest() + bytes(16) + len(nca).to_bytes(6, 'little') + bytes([1, 0])
    unsaid = bytes(32) + bytes(16) + (512).to_bytes(6, 'little') + bytes([3, 0])
    cnmt = bytearray(0x20) + bytes(0x10) + record + unsaid
    struct.pack_into('<QIBBHH', cnmt, 0, 0x01009BF0072D4000, 196608, 0x81, 0, 0x10, 2)
    check(nsp.content_records(bytes(cnmt)) == [(hashlib.sha256(nca).digest(), len(nca))], 'cnmt: the contents with a hash')
    try:
        nsp.content_records(bytes(cnmt[:-1]))
        check(False, 'cnmt: cut short')
    except ValueError:
        pass

    def held(data):
        """An NSP of the meta (plain, its PFS0 without a hash table) and one NCA of `data`."""
        pfs = make_pfs0([('x.cnmt', bytes(cnmt))])
        header = bytearray(0x200)
        struct.pack_into('<QQ', header, 0x40, 0, len(pfs))
        f = io.BytesIO(pfs + data)
        meta = nsp.Nca(f, 0, len(pfs), b'', 1, 0, 0, b'', None)
        meta.sections.append(nsp.Section(0, 0, len(pfs), 1, 2, 1, bytes(header)))
        file = nsp.Nca(f, len(pfs), len(data), b'', 0, 0, 0, b'', None)
        whole = nsp.Nsp.__new__(nsp.Nsp)
        whole.ncas = [('m.cnmt.nca', meta), ('p.nca', file)]
        return whole.intact(file)
    check(held(nca) is True, 'intact: as dumped')
    check(held(nca[:-1] + b'!') is False, 'intact: one byte changed')
    check(held(nca + b'!') is None, 'intact: a size the record names nothing of')


def test_romfs():
    import nsp
    img = make_romfs()
    got = {p: img[o:o + n] for p, o, n in nsp.RomFs(lambda o, n: img[o:o + n]).walk()}
    check(got == {'/a.txt': b'hello', '/d/b.bin': b'xyz'}, f'RomFS walk: {got}')


def test_romfs_hostile_names():
    """A RomFS whose names climb out of the output folder (.., a drive, a Windows device) or whose directory table
    loops is refused, not written outside the folder or walked forever."""
    import nsp
    img = bytearray(make_romfs())
    at = img.index(b'a.txt')
    for bad in (b'..', b'c:', b'CON', b'a/b', b'nul.x'):
        hostile = bytearray(img)
        hostile[at:at + 5] = bad.ljust(5, b'\0')
        struct.pack_into('<I', hostile, at - 4, len(bad))  # the entry's name length
        try:
            list(nsp.RomFs(lambda o, n, h=bytes(hostile): h[o:o + n]).walk())
            check(False, f'RomFS name {bad!r}: refused')
        except ValueError:
            pass
    looped = bytearray(img)
    dm = struct.unpack_from('<Q', looped, 0x18)[0]
    struct.pack_into('<I', looped, dm + 0x18 + 8, 0x18)  # directory "d"'s first child: itself
    try:
        list(nsp.RomFs(lambda o, n: bytes(looped)[o:o + n]).walk())
        check(False, 'RomFS directory loop: refused')
    except ValueError:
        pass
    for name in ('aux', 'x.', 'com1.txt', 'a\x01'):
        try:
            nsp.safe_name(name)
            check(False, f'nsp.safe_name({name!r}): refused')
        except ValueError:
            pass
    check(nsp.safe_name('b.bin') == 'b.bin', 'nsp.safe_name keeps a plain name')


def test_lz4():
    import nso_info as nso
    # Literals "abcd", a match of 8 at offset 4, then the closing literals: "abcdabcdabcd!!!!!".
    block = bytes([0x44]) + b'abcd' + struct.pack('<H', 4) + bytes([0x50]) + b'!!!!!'
    check(nso.lz4_block_decompress_py(block) == b'abcdabcdabcd!!!!!', 'LZ4 decode (Python)')
    check(nso.lz4_block_decompress(block, 17) == b'abcdabcdabcd!!!!!', 'LZ4 decode')


def test_xts_roundtrip():
    try:
        from Crypto.Cipher import AES
    except ImportError:
        print('skip: XTS (no pycryptodome)')
        return
    import nsp
    key = bytes(range(32))
    plain = bytes((i * 7) & 0xFF for i in range(0x400))
    # Encrypt with the same construction (tweak = big-endian sector number), then decrypt with nsp.py.
    k1, k2 = AES.new(key[:16], AES.MODE_ECB), AES.new(key[16:], AES.MODE_ECB)
    enc = bytearray()
    for s in range(2):
        t = bytearray(k2.encrypt(s.to_bytes(16, 'big')))
        for b in range(0x200 // 16):
            blk = plain[s * 0x200 + b * 16:s * 0x200 + b * 16 + 16]
            x = bytes(a ^ c for a, c in zip(blk, t))
            enc += bytes(a ^ c for a, c in zip(k1.encrypt(x), t))
            nsp._gf_mul_x(t)
    check(nsp.xts_decrypt_nintendo(key, bytes(enc), 0) == plain, 'NCA header XTS round trip')


# One encoding of every instruction form (mnemonic, scalar or vector) in Captain Toad: Treasure Tracker 1.3.0's
# main and sdk (tools/switch/nso_info.py mix), with its disassembly. Instruction words only, no game code.
FORMS = [
    (0x9a1f03e0, 'adc x0, xzr, xzr'),
    (0xba0c0084, 'adcs x4, x4, x12'),
    (0x910203fd, 'add x29, sp, #0x80'),
    (0x0ea08421, 'add v1.2s, v1.2s, v0.2s'),
    (0x5ef1b842, 'addp d2, v2.2d'),
    (0x3100054a, 'adds w10, w10, #1'),
    (0x4eb1bb9c, 'addv s28, v28.4s'),
    (0x30444f4d, 'adr x13, #0x889e9'),
    (0xf0008373, 'adrp x19, #0x106f000'),
    (0x4e285820, 'aesd v0.16b, v1.16b'),
    (0x4e284820, 'aese v0.16b, v1.16b'),
    (0x4e287821, 'aesimc v1.16b, v1.16b'),
    (0x4e286800, 'aesmc v0.16b, v0.16b'),
    (0x12000008, 'and w8, w0, #1'),
    (0x4e211c42, 'and v2.16b, v2.16b, v1.16b'),
    (0xf2400908, 'ands x8, x8, #7'),
    (0x9361fd08, 'asr x8, x8, #0x21'),
    (0x141afb70, 'b #0x6bedc0'),
    (0x540001e0, 'b.eq #0x3c'),
    (0x54fffd2a, 'b.ge #0xffffffffffffffa4'),
    (0x5400048c, 'b.gt #0x90'),
    (0x54000068, 'b.hi #0xc'),
    (0x54000122, 'b.hs #0x24'),
    (0x540004ad, 'b.le #0x94'),
    (0x54ffffa3, 'b.lo #0xfffffffffffffff4'),
    (0x540001c9, 'b.ls #0x38'),
    (0x5400060b, 'b.lt #0xc0'),
    (0x54000104, 'b.mi #0x20'),
    (0x54fffb61, 'b.ne #0xffffffffffffff6c'),
    (0x54000185, 'b.pl #0x30'),
    (0x54000067, 'b.vc #0xc'),
    (0x540000c6, 'b.vs #0x18'),
    (0xb37cee8a, 'bfi x10, x20, #4, #0x3c'),
    (0xb3407eb4, 'bfxil x20, x21, #0, #0x20'),
    (0x0a28012a, 'bic w10, w9, w8'),
    (0x4e621c00, 'bic v0.16b, v0.16b, v2.16b'),
    (0x6a28013f, 'bics wzr, w9, w8'),
    (0x6ea41ca2, 'bit v2.16b, v5.16b, v4.16b'),
    (0x941afb90, 'bl #0x6bee40'),
    (0xd63f0100, 'blr x8'),
    (0xd61f0020, 'br x1'),
    (0x6e721e33, 'bsl v19.16b, v17.16b, v18.16b'),
    (0x350006e8, 'cbnz w8, #0xdc'),
    (0xb40005e8, 'cbz x8, #0xbc'),
    (0x3a411904, 'ccmn w8, #1, #4, ne'),
    (0x7a400924, 'ccmp w9, #0, #4, eq'),
    (0x1a940694, 'cinc w20, w20, ne'),
    (0x5a8a314a, 'cinv w10, w10, hs'),
    (0xd5033f5f, 'clrex '),
    (0x5ac0114a, 'clz w10, w10'),
    (0x6e208c20, 'cmeq v0.16b, v1.16b, v0.16b'),
    (0x4e633421, 'cmgt v1.8h, v1.8h, v3.8h'),
    (0x6e603463, 'cmhi v3.8h, v3.8h, v0.8h'),
    (0x2ea43c24, 'cmhs v4.2s, v1.2s, v4.2s'),
    (0xb100051f, 'cmn x8, #1'),
    (0x7100051f, 'cmp w8, #1'),
    (0x5a8a0548, 'cneg w8, w10, ne'),
    (0x0e205800, 'cnt v0.8b, v0.8b'),
    (0x1ac94108, 'crc32b w8, w8, w9'),
    (0x1ac95108, 'crc32cb w8, w8, w9'),
    (0x1ac95508, 'crc32ch w8, w8, w9'),
    (0x1ac95908, 'crc32cw w8, w8, w9'),
    (0x9acc5d08, 'crc32cx w8, w8, x12'),
    (0x1ac94508, 'crc32h w8, w8, w9'),
    (0x1ac94908, 'crc32w w8, w8, w9'),
    (0x9acc4d08, 'crc32x w8, w8, x12'),
    (0x9a8a0109, 'csel x9, x8, x10, eq'),
    (0x1a9f07e8, 'cset w8, ne'),
    (0x5a9f93e8, 'csetm w8, hi'),
    (0x9a9f1529, 'csinc x9, x9, xzr, ne'),
    (0xda9f0116, 'csinv x22, x8, xzr, eq'),
    (0x5a882429, 'csneg w9, w1, w8, hs'),
    (0xd50b7e29, 'dc civac, x9'),
    (0xd5033abf, 'dmb ishst'),
    (0xd5033b9f, 'dsb ish'),
    (0x4e1c0411, 'dup v17.4s, v0.s[3]'),
    (0x4a3602e8, 'eon w8, w23, w22'),
    (0x52000008, 'eor w8, w0, #1'),
    (0x6e201c20, 'eor v0.16b, v1.16b, v0.16b'),
    (0x6e014000, 'ext v0.16b, v0.16b, v1.16b, #8'),
    (0x138c056c, 'extr w12, w11, w12, #1'),
    (0x7ea3d420, 'fabd s0, s1, s3'),
    (0x1e20c031, 'fabs s17, s1'),
    (0x1e2028c0, 'fadd s0, s6, s0'),
    (0x4e30d4a0, 'fadd v0.4s, v5.4s, v16.4s'),
    (0x2e25d484, 'faddp v4.2s, v4.2s, v5.2s'),
    (0x1e21a400, 'fccmp s0, s1, #0, ge'),
    (0x4ea0d881, 'fcmeq v1.4s, v4.4s, #0.0'),
    (0x6ea0c8d3, 'fcmge v19.4s, v6.4s, #0.0'),
    (0x6eb3e466, 'fcmgt v6.4s, v3.4s, v19.4s'),
    (0x1e202008, 'fcmp s0, #0.0'),
    (0x1e21cc00, 'fcsel s0, s0, s1, gt'),
    (0x1e22c000, 'fcvt d0, s0'),
    (0x9e640000, 'fcvtas x0, d0'),
    (0x0e617821, 'fcvtl v1.2d, v1.2s'),
    (0x1e300094, 'fcvtms w20, s4'),
    (0x0e616800, 'fcvtn v0.2s, v0.2d'),
    (0x1e28002b, 'fcvtps w11, s1'),
    (0x1e290008, 'fcvtpu w8, s0'),
    (0x1e3800c9, 'fcvtzs w9, s6'),
    (0x4ea1b8c6, 'fcvtzs v6.4s, v6.4s'),
    (0x1e390009, 'fcvtzu w9, s0'),
    (0x6ea1b863, 'fcvtzu v3.4s, v3.4s'),
    (0x1e201820, 'fdiv s0, s1, s0'),
    (0x6e25fc80, 'fdiv v0.4s, v4.4s, v5.4s'),
    (0x1f410800, 'fmadd d0, d0, d1, d2'),
    (0x1e224802, 'fmax s2, s0, s2'),
    (0x1e216800, 'fmaxnm s0, s0, s1'),
    (0x1e215801, 'fmin s1, s0, s1'),
    (0x1e217800, 'fminnm s0, s0, s1'),
    (0x4fa01090, 'fmla v16.4s, v4.4s, v0.s[1]'),
    (0x4eb6ce15, 'fmls v21.4s, v16.4s, v22.4s'),
    (0x1e2703e0, 'fmov s0, wzr'),
    (0x4f03f603, 'fmov v3.4s, #1.00000000'),
    (0x1e230886, 'fmul s6, s4, s3'),
    (0x4f809070, 'fmul v16.4s, v3.4s, v0.s[0]'),
    (0x1e214001, 'fneg s1, s0'),
    (0x6ea0f8c3, 'fneg v3.4s, v6.4s'),
    (0x1e248824, 'fnmul s4, s1, s4'),
    (0x4ea1d887, 'frecpe v7.4s, v4.4s'),
    (0x4e24fcf3, 'frecps v19.4s, v7.4s, v4.4s'),
    (0x1e264000, 'frinta s0, s0'),
    (0x1e67c000, 'frinti d0, d0'),
    (0x1e254092, 'frintm s18, s4'),
    (0x4e619800, 'frintm v0.2d, v0.2d'),
    (0x1e24c000, 'frintp s0, s0'),
    (0x1e674000, 'frintx d0, d0'),
    (0x1e65c000, 'frintz d0, d0'),
    (0x6ea1d843, 'frsqrte v3.4s, v2.4s'),
    (0x4ea4fc64, 'frsqrts v4.4s, v3.4s, v4.4s'),
    (0x1e21c020, 'fsqrt s0, s1'),
    (0x6ea1f800, 'fsqrt v0.4s, v0.4s'),
    (0x1e203820, 'fsub s0, s1, s0'),
    (0x4ea5d484, 'fsub v4.4s, v4.4s, v5.4s'),
    (0xd50b7529, 'ic ivau, x9'),
    (0xd5033fdf, 'isb '),
    (0x4ddf9107, 'ld1 {v7.s}[3], [x8], #4'),
    (0x4d40c944, 'ld1r {v4.4s}, [x10]'),
    (0x0dff403e, 'ld2 {v30.h, v31.h}[0], [x1], #4'),
    (0x4cdf4dc0, 'ld3 {v0.2d, v1.2d, v2.2d}, [x14], #48'),
    (0x4c400843, 'ld4 {v3.4s, v4.4s, v5.4s, v6.4s}, [x2]'),
    (0x88dffee9, 'ldar w9, [x23]'),
    (0x08dffd08, 'ldarb w8, [x8]'),
    (0x48dffd1c, 'ldarh w28, [x8]'),
    (0x885fff48, 'ldaxr w8, [x26]'),
    (0x085ffd2a, 'ldaxrb w10, [x9]'),
    (0x485ffe8a, 'ldaxrh w10, [x20]'),
    (0xa9487bfd, 'ldp x29, x30, [sp, #0x80]'),
    (0x694aa269, 'ldpsw x9, x8, [x19, #0x54]'),
    (0xb948d268, 'ldr w8, [x19, #0x8d0]'),
    (0x39443109, 'ldrb w9, [x8, #0x10c]'),
    (0x78685948, 'ldrh w8, [x10, w8, uxtw #1]'),
    (0x39c54268, 'ldrsb w8, [x19, #0x150]'),
    (0x78e25962, 'ldrsh w2, [x11, w2, uxtw #1]'),
    (0xb9801288, 'ldrsw x8, [x20, #0x10]'),
    (0xf85e8129, 'ldur x9, [x9, #-0x18]'),
    (0x385ec3a8, 'ldurb w8, [x29, #-0x14]'),
    (0x785fe14b, 'ldurh w11, [x10, #-2]'),
    (0x38d283a3, 'ldursb w3, [x29, #-0xd8]'),
    (0x78dfc1af, 'ldursh w15, [x13, #-4]'),
    (0xb89fc3a9, 'ldursw x9, [x29, #-4]'),
    (0x885f7d09, 'ldxr w9, [x8]'),
    (0x085f7c08, 'ldxrb w8, [x0]'),
    (0x485f7e8a, 'ldxrh w10, [x20]'),
    (0x1ac82128, 'lsl w8, w9, w8'),
    (0xd353fd2a, 'lsr x10, x9, #0x13'),
    (0x1b092969, 'madd w9, w11, w9, w10'),
    (0x4eb19410, 'mla v16.4s, v0.4s, v17.4s'),
    (0x1b0bfdac, 'mneg w12, w13, w11'),
    (0x2a1f03e0, 'mov w0, wzr'),
    (0x4ea01c08, 'mov v8.16b, v0.16b'),
    (0x2f00e401, 'movi d1, #0000000000000000'),
    (0x6f00e407, 'movi v7.2d, #0000000000000000'),
    (0xf2f86688, 'movk x8, #0xc334, lsl #48'),
    (0xd53bd068, 'mrs x8, tpidrro_el0'),
    (0xd51b421f, 'msr nzcv, xzr'),
    (0x1b098108, 'msub w8, w8, w9, w0'),
    (0x1b027ca2, 'mul w2, w5, w2'),
    (0x4eb09c30, 'mul v16.4s, v1.4s, v16.4s'),
    (0x2a2803e9, 'mvn w9, w8'),
    (0x6e205821, 'mvn v1.16b, v1.16b'),
    (0x6f04a402, 'mvni v2.8h, #0x80, lsl #8'),
    (0x4b0a03ea, 'neg w10, w10'),
    (0x2ea0b821, 'neg v1.2s, v1.2s'),
    (0xeb0f03ef, 'negs x15, x15'),
    (0xfa0e03ee, 'ngcs x14, x14'),
    (0xd503201f, 'nop '),
    (0x2a280328, 'orn w8, w25, w8'),
    (0x2a080128, 'orr w8, w9, w8'),
    (0x4ea41c63, 'orr v3.16b, v3.16b, v4.16b'),
    (0x0ee1e002, 'pmull v2.1q, v0.1d, v1.1d'),
    (0x4ee1e000, 'pmull2 v0.1q, v0.2d, v1.2d'),
    (0xf9800021, 'prfm pldl1strm, [x1]'),
    (0xf8801120, 'prfum pldl1keep, [x9, #1]'),
    (0x5ac00168, 'rbit w8, w11'),
    (0xd65f03c0, 'ret '),
    (0x5ac00909, 'rev w9, w8'),
    (0x5ac0056b, 'rev16 w11, w11'),
    (0x4e201800, 'rev16 v0.16b, v0.16b'),
    (0x6e200863, 'rev32 v3.16b, v3.16b'),
    (0x4e200800, 'rev64 v0.16b, v0.16b'),
    (0x13815028, 'ror w8, w1, #0x14'),
    (0xfa0c0084, 'sbcs x4, x4, x12'),
    (0x937d7ec9, 'sbfiz x9, x22, #3, #0x20'),
    (0x13000100, 'sbfx w0, w8, #0, #1'),
    (0x1e220040, 'scvtf s0, w2'),
    (0x4e21d8c6, 'scvtf v6.4s, v6.4s'),
    (0x1ac90d0a, 'sdiv w10, w8, w9'),
    (0x5e060232, 'sha1c q18, s17, v6.4s'),
    (0x5e280813, 'sha1h s19, s0'),
    (0x5e062292, 'sha1m q18, s20, v6.4s'),
    (0x5e061232, 'sha1p q18, s17, v6.4s'),
    (0x5e073023, 'sha1su0 v3.4s, v1.4s, v7.4s'),
    (0x5e281a03, 'sha1su1 v3.4s, v16.4s'),
    (0x5e0442d5, 'sha256h q21, q22, v4.4s'),
    (0x5e045276, 'sha256h2 q22, q19, v4.4s'),
    (0x5e282820, 'sha256su0 v0.4s, v1.4s'),
    (0x5e036040, 'sha256su1 v0.4s, v2.4s, v3.4s'),
    (0x4f435442, 'shl v2.2d, v2.2d, #3'),
    (0x2ea13825, 'shll v5.2d, v1.2s, #32'),
    (0x0f208491, 'shrn v17.2s, v4.2d, #0x20'),
    (0x9b284c08, 'smaddl x8, w0, w8, x19'),
    (0x4ea76442, 'smax v2.4s, v2.4s, v7.4s'),
    (0x4eb0a800, 'smaxv s0, v0.4s'),
    (0x0e78821c, 'smlal v28.4s, v16.4h, v24.4h'),
    (0x4e78821c, 'smlal2 v28.4s, v16.8h, v24.8h'),
    (0x9b497d08, 'smulh x8, x8, x9'),
    (0x9b287d48, 'smull x8, w10, w8'),
    (0x0ea1c000, 'smull v0.2d, v0.2s, v1.2s'),
    (0x4ea1c044, 'smull2 v4.2d, v2.4s, v1.4s'),
    (0x0ea00c42, 'sqadd v2.2s, v2.2s, v0.2s'),
    (0x5f119f9c, 'sqrshrn h28, s28, #0xf'),
    (0x0f329c06, 'sqrshrn v6.2s, v0.2d, #0xe'),
    (0x4f319c61, 'sqrshrn2 v1.4s, v3.2d, #0xf'),
    (0x0f229400, 'sqshrn v0.2s, v0.2d, #0x1e'),
    (0x0ea02c42, 'sqsub v2.2s, v2.2s, v0.2s'),
    (0x0f10a4c6, 'sshll v6.4s, v6.4h, #0'),
    (0x4f310600, 'sshr v0.4s, v16.4s, #0xf'),
    (0x4d009100, 'st1 {v0.s}[3], [x8]'),
    (0x0c008904, 'st2 {v4.2s, v5.2s}, [x8]'),
    (0x0dbf605c, 'st4 {v28.h, v29.h, v30.h, v31.h}[0], [x2], #8'),
    (0x889ffd1f, 'stlr wzr, [x8]'),
    (0x089ffd2a, 'stlrb w10, [x9]'),
    (0x489ffd09, 'stlrh w9, [x8]'),
    (0x8809ff48, 'stlxr w9, w8, [x26]'),
    (0x080bfd28, 'stlxrb w11, w8, [x9]'),
    (0x480afe88, 'stlxrh w10, w8, [x20]'),
    (0xa9074ff4, 'stp x20, x19, [sp, #0x70]'),
    (0xf90033e8, 'str x8, [sp, #0x60]'),
    (0x390422bf, 'strb wzr, [x21, #0x108]'),
    (0x790222bf, 'strh wzr, [x21, #0x110]'),
    (0xb81ec3bf, 'stur wzr, [x29, #-0x14]'),
    (0x381ec3bf, 'sturb wzr, [x29, #-0x14]'),
    (0x7805d29f, 'sturh wzr, [x20, #0x5d]'),
    (0x880a7d09, 'stxr w10, w9, [x8]'),
    (0x08097c01, 'stxrb w9, w1, [x0]'),
    (0x480a7e88, 'stxrh w10, w8, [x20]'),
    (0xd10243ff, 'sub sp, sp, #0x90'),
    (0x6ebc879c, 'sub v28.4s, v28.4s, v28.4s'),
    (0x6b080149, 'subs w9, w10, w8'),
    (0xd4000021, 'svc #1'),
    (0x13001d08, 'sxtb w8, w8'),
    (0x13003c28, 'sxth w8, w1'),
    (0x93407d08, 'sxtw x8, w8'),
    (0x0e000224, 'tbl v4.8b, {v17.16b}, v0.8b'),
    (0x37000180, 'tbnz w0, #0, #0x30'),
    (0x3607ff49, 'tbz w9, #0, #0xffffffffffffffe8'),
    (0x4e802840, 'trn1 v0.4s, v2.4s, v0.4s'),
    (0x4e806820, 'trn2 v0.4s, v1.4s, v0.4s'),
    (0x721d011f, 'tst w8, #8'),
    (0x2e303800, 'uaddlv h0, v0.8b'),
    (0x2ea51021, 'uaddw v1.2d, v1.2d, v5.2s'),
    (0xd37e014a, 'ubfiz x10, x10, #2, #1'),
    (0xd3447d28, 'ubfx x8, x9, #4, #0x1c'),
    (0x1e230061, 'ucvtf s1, w3'),
    (0x6e61d800, 'ucvtf v0.2d, v0.2d'),
    (0x1ad30808, 'udiv w8, w0, w19'),
    (0x9baa2008, 'umaddl x8, w0, w10, x8'),
    (0x0e023c4a, 'umov w10, v2.h[0]'),
    (0x9bb1c2f0, 'umsubl x16, w23, w17, x16'),
    (0x9bc97ea9, 'umulh x9, x21, x9'),
    (0x9ba87e80, 'umull x0, w20, w8'),
    (0x2ea14400, 'ushl v0.2s, v0.2s, v1.2s'),
    (0x2f08a422, 'ushll v2.8h, v1.8b, #0'),
    (0x6f08a421, 'ushll2 v1.8h, v1.16b, #0'),
    (0x2f3f0466, 'ushr v6.2s, v3.2s, #1'),
    (0xd503205f, 'wfe '),
    (0x0e212865, 'xtn v5.8b, v3.8h'),
    (0x4e212864, 'xtn2 v4.16b, v3.8h'),
    (0xd503203f, 'yield '),
    (0x4e933a46, 'zip1 v6.4s, v18.4s, v19.4s'),
    (0x4e807820, 'zip2 v0.4s, v1.4s, v0.4s'),
]


def test_nsp_input_errors():
    """nsp.py on what a player may give it: a key file with a BOM keeps its first key; a common ticket's title key is
    found after an RSA-4096 signature and a personalized one's isn't taken; another kind of file or a cut-short one is one line."""
    import subprocess
    import tempfile
    import nsp
    with tempfile.TemporaryDirectory() as tmp:
        keys = os.path.join(tmp, 'prod.keys')
        with open(keys, 'wb') as f:
            f.write(b'\xef\xbb\xbfheader_key = ' + b'11' * 32 + b'\r\ntitlekek_00 = ' + b'22' * 16 + b'\r\n')
        k = nsp.Keys(keys, None)
        check(k.get('header_key') == b'\x11' * 32, 'nsp.py: a prod.keys with a BOM keeps its first key')

        def ticket(sig, pad, key, rights, personalized=0):
            body = bytearray(0x180)
            body[0x40:0x50] = key
            body[0x141] = personalized
            body[0x160:0x170] = rights
            return struct.pack('<I', sig) + b'\0' * pad + bytes(body)
        common = ticket(0x10003, 0x23C, b'\xAA' * 16, b'\x01' * 16)
        personal = ticket(0x10004, 0x13C, b'\xBB' * 16, b'\x02' * 16, personalized=1)
        path = os.path.join(tmp, 'tickets.nsp')
        with open(path, 'wb') as f:
            f.write(make_pfs0([('a.tik', common), ('b.tik', personal), ('c.nca', b'')]))
        seen = {}
        real_open = nsp.open_nca
        nsp.open_nca = lambda f, base, size, keys, tik: seen.update(tik)
        try:
            nsp.Nsp(path, k).f.close()
        finally:
            nsp.open_nca = real_open
        check(seen == {b'\x01' * 16: b'\xAA' * 16},
              f'nsp.py: the common RSA-4096 ticket\'s key, not the personalized one\'s: {seen}')
        for name, blob, want in (('compressed.nsz', b'\0' * 64, 'not an NSP or XCI file'),
                                 ('cut.nsp', make_pfs0([('x.nca', b'\0' * 0x100)]), 'incomplete')):
            bad = os.path.join(tmp, name)
            with open(bad, 'wb') as f:
                f.write(blob)
            r = subprocess.run([sys.executable, os.path.join(ROOT, 'tools', 'switch', 'nsp.py'), '--keys', keys, 'list', bad],
                               capture_output=True, text=True)
            check(r.returncode == 1 and want in r.stderr and 'Traceback' not in r.stderr,
                  f'nsp.py on {name}: one line saying "{want}": {r.stderr.strip()[-300:]}')


def test_lifter():
    """Every form through the emitter (recomp/emit.py) as one function of a module made here: none unhandled."""
    try:
        import capstone  # noqa: F401
        from recomp import emit
    except ImportError as e:
        print(f'skip: lifter ({e})')
        return
    from types import SimpleNamespace
    image = b''.join(struct.pack('<I', w) for w, _ in FORMS)
    f = SimpleNamespace(start=0, end=len(image), name='forms')
    an = SimpleNamespace(module=SimpleNamespace(image=image), functions=[f], jump_tables={}, plt={})
    e = emit.Emitter(an, prefix='test')
    code = e.function(f)
    bad = sorted(e.unhandled)
    check(not bad and 'undecodable' not in code, f'lifter: {len(bad)} forms unhandled: {bad[:10]}')
    print(f'lifter: {e.handled} of {len(FORMS)} instruction forms emitted')


for t in (test_pfs0, test_card_image, test_content_records, test_romfs, test_romfs_hostile_names, test_lz4, test_xts_roundtrip, test_nsp_input_errors, test_lifter):
    t()
print('ok' if not failures else f'{len(failures)} failed')
sys.exit(1 if failures else 0)
