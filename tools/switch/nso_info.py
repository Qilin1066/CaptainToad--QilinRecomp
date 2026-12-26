#!/usr/bin/env python3
"""Inspect Switch NSO modules: segments, MOD0, dynamic section, symbols, relocations,
SDK version strings, and the AArch64 instruction mix (with capstone).

Written from public format documentation (switchbrew: NSO, MOD0; the ELF/AArch64 ABI).

  nso_info.py info  MODULE [MODULE ...]          # segments, symbols, relocations, SDK strings
  nso_info.py image MODULE OUT.bin               # flat decompressed image (text|ro|data, bss not stored)
  nso_info.py mix   MODULE [--top N] [--json F]  # instruction mix of .text
  nso_info.py syms  MODULE [--imports|--exports] # dynamic symbols
"""
from __future__ import annotations

import argparse
import collections
import hashlib
import json
import re
import struct
import sys
from dataclasses import dataclass, field


def lz4_block_decompress(src: bytes, out_size: int) -> bytes:
    try:
        import lz4.block  # type: ignore
        return lz4.block.decompress(src, uncompressed_size=out_size)
    except ImportError:
        return lz4_block_decompress_py(src)


def lz4_block_decompress_py(src: bytes) -> bytes:
    """LZ4 block format, without the lz4 package (slow; for tests and machines without it)."""
    dst = bytearray()
    i = 0
    n = len(src)
    while i < n:
        token = src[i]; i += 1
        lit = token >> 4
        if lit == 15:
            while True:
                b = src[i]; i += 1
                lit += b
                if b != 255:
                    break
        dst += src[i:i + lit]; i += lit
        if i >= n:
            break
        off = src[i] | (src[i + 1] << 8); i += 2
        ml = token & 15
        if ml == 15:
            while True:
                b = src[i]; i += 1
                ml += b
                if b != 255:
                    break
        ml += 4
        start = len(dst) - off
        for k in range(ml):
            dst.append(dst[start + k])
    return bytes(dst)


DT = {1: "NEEDED", 2: "PLTRELSZ", 3: "PLTGOT", 4: "HASH", 5: "STRTAB", 6: "SYMTAB", 7: "RELA", 8: "RELASZ",
      9: "RELAENT", 10: "STRSZ", 11: "SYMENT", 12: "INIT", 13: "FINI", 17: "REL", 20: "PLTREL", 23: "JMPREL",
      25: "INIT_ARRAY", 26: "FINI_ARRAY", 27: "INIT_ARRAYSZ", 28: "FINI_ARRAYSZ", 0x6ffffef5: "GNU_HASH",
      0x6ffffff9: "RELACOUNT"}
RELOC = {257: "R_AARCH64_ABS64", 1025: "R_AARCH64_GLOB_DAT", 1026: "R_AARCH64_JUMP_SLOT",
         1027: "R_AARCH64_RELATIVE", 1031: "R_AARCH64_TLSDESC"}


@dataclass
class Sym:
    name: str
    value: int
    size: int
    info: int
    shndx: int

    @property
    def imported(self) -> bool:
        return self.shndx == 0

    @property
    def kind(self) -> int:
        return self.info & 15  # 1 OBJECT, 2 FUNC


@dataclass
class Nso:
    name: str
    build_id: bytes
    image: bytearray
    text: tuple[int, int]
    ro: tuple[int, int]
    data: tuple[int, int]
    bss: int
    mod0: int = 0
    dynamic: dict[int, list[int]] = field(default_factory=dict)
    syms: list[Sym] = field(default_factory=list)
    relocs: list[tuple[int, int, int, int]] = field(default_factory=list)  # (offset, type, sym, addend)

    def u32(self, o: int) -> int:
        return struct.unpack_from("<I", self.image, o)[0]

    def u64(self, o: int) -> int:
        return struct.unpack_from("<Q", self.image, o)[0]


def load_nso(path: str) -> Nso:
    raw = open(path, "rb").read()
    if raw[:4] != b"NSO0":
        raise ValueError(f"{path}: not an NSO")
    flags = struct.unpack_from("<I", raw, 0xC)[0]
    segs = []
    for i, ho in enumerate((0x10, 0x20, 0x30)):
        foff, moff, size = struct.unpack_from("<III", raw, ho)
        fsize = struct.unpack_from("<I", raw, 0x60 + 4 * i)[0]
        blob = raw[foff:foff + fsize]
        if flags & (1 << i):
            blob = lz4_block_decompress(blob, size)
        if flags & (8 << i) and hashlib.sha256(blob).digest() != raw[0xA0 + 0x20 * i:0xC0 + 0x20 * i]:
            raise ValueError(f"{path}: its {('code', 'read-only data', 'data')[i]} isn't as the file's own checksum says: "
                             "the copy is damaged; extract or dump it again")
        segs.append((moff, size, blob))
    bss = struct.unpack_from("<I", raw, 0x3C)[0]
    end = max(m + s for m, s, _ in segs)
    img = bytearray(end)
    for m, s, b in segs:
        img[m:m + len(b)] = b
    n = Nso(path.replace("\\", "/").rsplit("/", 1)[-1], raw[0x40:0x60], img,
            (segs[0][0], segs[0][1]), (segs[1][0], segs[1][1]), (segs[2][0], segs[2][1]), bss)
    n.mod0 = n.u32(4)
    if img[n.mod0:n.mod0 + 4] != b"MOD0":
        return n
    dyn = n.mod0 + struct.unpack_from("<i", img, n.mod0 + 4)[0]
    o = dyn
    while o + 16 <= len(img):
        tag, val = struct.unpack_from("<qQ", img, o)
        o += 16
        if tag == 0:
            break
        n.dynamic.setdefault(tag, []).append(val)
    strtab = n.dynamic.get(5, [0])[0]
    symtab = n.dynamic.get(6, [0])[0]
    if symtab and strtab:
        # The symbol table ends where the string table starts in these modules (gnu-hash/hash between).
        count = (strtab - symtab) // 24 if strtab > symtab else 0
        if 4 in n.dynamic:
            count = n.u32(n.dynamic[4][0] + 4)  # nchain
        for i in range(count):
            nm, info, _oth, shndx, val, size = struct.unpack_from("<IBBHQQ", img, symtab + i * 24)
            e = img.index(b"\0", strtab + nm)
            n.syms.append(Sym(img[strtab + nm:e].decode("utf-8", "replace"), val, size, info, shndx))
    for tag_off, tag_size in ((7, 8), (23, 2)):
        if tag_off in n.dynamic:
            start = n.dynamic[tag_off][0]
            size = n.dynamic[tag_size][0]
            for r in range(start, start + size, 24):
                off, info, add = struct.unpack_from("<QQq", img, r)
                n.relocs.append((off, info & 0xFFFFFFFF, info >> 32, add))
    return n


def sdk_strings(n: Nso) -> list[str]:
    ro = bytes(n.image[n.ro[0]:n.ro[0] + n.ro[1]])
    found = set()
    for m in re.finditer(rb"(SDK MW\+[ -~]{4,120}|NintendoSdk[ -~]{0,80}|nnSdk-[ -~]{0,60}|"
                         rb"NintendoWare[ -~]{0,60}|NVN[ -~]{0,40}version[ -~]{0,40})", ro):
        found.add(m.group(0).decode("ascii", "replace"))
    return sorted(found)


def module_path(n: Nso) -> str:
    ro = bytes(n.image[n.ro[0]:n.ro[0] + 0x400])
    ln = struct.unpack_from("<I", ro, 4)[0] if len(ro) > 8 else 0
    if 0 < ln < 0x300:
        return ro[8:8 + ln].split(b"\0")[0].decode("utf-8", "replace")
    return ""


def cmd_info(args) -> None:
    for p in args.modules:
        n = load_nso(p)
        print(f"== {n.name}  build id {n.build_id[:20].hex()}  module path {module_path(n)!r}")
        print(f"   text {n.text[0]:#x}+{n.text[1]:#x}  ro {n.ro[0]:#x}+{n.ro[1]:#x}  "
              f"data {n.data[0]:#x}+{n.data[1]:#x}  bss {n.bss:#x}")
        print(f"   dynamic: " + ", ".join(f"{DT.get(k, hex(k))}={v[0]:#x}" + (f"x{len(v)}" if len(v) > 1 else "")
                                         for k, v in sorted(n.dynamic.items())))
        imp = [s for s in n.syms if s.imported and s.name]
        exp = [s for s in n.syms if not s.imported and s.name]
        print(f"   symbols: {len(n.syms)} ({len(imp)} imported, {len(exp)} defined; "
              f"{sum(1 for s in exp if s.kind == 2)} functions)")
        rc = collections.Counter(RELOC.get(t, str(t)) for _, t, _, _ in n.relocs)
        print(f"   relocations: {dict(rc)}")
        for s in sdk_strings(n)[:20]:
            print(f"   str: {s}")
        if args.prefixes:
            pc = collections.Counter()
            for s in (imp if args.prefixes == "imports" else exp):
                m = re.match(r"_ZN?K?(\d+)(\w+)", s.name)
                if s.name.startswith("_ZN"):
                    rest = s.name[3:].lstrip("K")
                    parts = []
                    while rest and rest[0].isdigit() and len(parts) < 2:
                        k = re.match(r"(\d+)", rest)
                        ln = int(k.group(1))
                        parts.append(rest[len(k.group(1)):len(k.group(1)) + ln])
                        rest = rest[len(k.group(1)) + ln:]
                    pc["::".join(parts)] += 1
                elif m:
                    pc["(global C++)"] += 1
                else:
                    pc[s.name.split("_")[0] if "_" in s.name else "(C) " + s.name[:3]] += 1
            for k, v in pc.most_common(80):
                print(f"   {v:6d}  {k}")


def cmd_image(args) -> None:
    n = load_nso(args.module)
    open(args.out, "wb").write(n.image)


def cmd_syms(args) -> None:
    n = load_nso(args.module)
    for s in n.syms:
        if not s.name or (args.imports and not s.imported) or (args.exports and s.imported):
            continue
        print(f"{s.value:#010x} {s.size:6d} {'FUNC' if s.kind == 2 else 'OBJ ' if s.kind == 1 else s.kind} "
              f"{'IMP' if s.imported else 'DEF'} {s.name}")


NEON_RE = re.compile(r"\bv\d+\.|\b[qQ]\d+\b")


def classify(ins) -> str:
    m = ins.mnemonic
    ops = ins.op_str
    if m in ("ldxr", "ldaxr", "stxr", "stlxr", "ldxp", "ldaxp", "stxp", "stlxp", "ldxrb", "ldxrh", "stxrb",
             "stxrh", "ldaxrb", "ldaxrh", "stlxrb", "stlxrh", "clrex"):
        return "exclusive"
    if m.startswith(("ldadd", "ldclr", "ldeor", "ldset", "swp", "cas", "ldsmax", "ldumax", "ldsmin", "ldumin")):
        return "lse-atomic"
    if m in ("ldar", "stlr", "ldarb", "stlrb", "ldarh", "stlrh"):
        return "acquire-release"
    if m in ("dmb", "dsb", "isb"):
        return "barrier"
    if m in ("mrs", "msr", "sys", "svc", "brk", "hint", "nop", "yield", "wfe", "sev", "wfi", "hlt", "udf"):
        return "system"
    if NEON_RE.search(ops):
        return "neon"
    if re.search(r"\b[sdhb]\d+\b", ops) and not m.startswith(("ld", "st")):
        return "fp"
    if re.search(r"\b[sdhqb]\d+\b", ops):
        return "fp-loadstore"
    if m.startswith(("ld", "st")) or m in ("prfm",):
        return "loadstore"
    if m in ("b", "bl", "br", "blr", "ret", "cbz", "cbnz", "tbz", "tbnz") or m.startswith("b."):
        return "branch"
    return "integer"


def cmd_mix(args) -> None:
    import capstone  # type: ignore
    md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
    md.skipdata = True
    total = collections.Counter()
    classes = collections.Counter()
    sysregs = collections.Counter()
    svcs = collections.Counter()
    unknown = 0
    for p in args.modules:
        n = load_nso(p)
        code = bytes(n.image[n.text[0]:n.text[0] + n.text[1]])
        for ins in md.disasm(code, n.text[0]):
            if ins.id == 0:
                unknown += 1
                continue
            m = ins.mnemonic
            total[m] += 1
            c = classify(ins)
            classes[c] += 1
            if m in ("mrs", "msr"):
                sysregs[f"{m} {ins.op_str.split(',')[-1 if m == 'mrs' else 0].strip()}"] += 1
            if m == "svc":
                svcs[ins.op_str] += 1
    n_all = sum(total.values())
    print(f"instructions: {n_all:,}  distinct mnemonics: {len(total)}  undecodable words: {unknown:,}")
    print("classes:")
    for k, v in classes.most_common():
        print(f"  {k:16s} {v:10,} {100.0 * v / n_all:6.2f}%")
    print("system registers:", dict(sysregs))
    print("svc:", dict(sorted(svcs.items(), key=lambda kv: int(kv[0].strip('#'), 0))))
    print(f"top {args.top} mnemonics:")
    for k, v in total.most_common(args.top):
        print(f"  {k:12s} {v:10,}")
    if args.json:
        json.dump({"total": total, "classes": classes, "sysregs": sysregs, "svc": svcs, "undecodable": unknown},
                  open(args.json, "w"), indent=1, sort_keys=True)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("info"); p.add_argument("modules", nargs="+"); p.add_argument("--prefixes",
                                                                                   choices=["imports", "exports"])
    p = sub.add_parser("image"); p.add_argument("module"); p.add_argument("out")
    p = sub.add_parser("syms"); p.add_argument("module"); p.add_argument("--imports", action="store_true")
    p.add_argument("--exports", action="store_true")
    p = sub.add_parser("mix"); p.add_argument("modules", nargs="+"); p.add_argument("--top", type=int, default=60)
    p.add_argument("--json")
    args = ap.parse_args()
    {"info": cmd_info, "image": cmd_image, "syms": cmd_syms, "mix": cmd_mix}[args.cmd](args)
    return 0


if __name__ == "__main__":
    sys.exit(main())
