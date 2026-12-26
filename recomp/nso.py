"""Switch NSO loader: segments, MOD0, .dynamic, symbols and relocations.

Addresses are module-relative (the module is linked at 0 and relocated by rtld).
"""
import hashlib
import struct
from dataclasses import dataclass, field

import lz4.block

# The runtime reserves this range for its modules (nx/runtime.h).
MODULE_SPACE = 0x20000000
HEADER_SIZE = 0x100

DT_NULL, DT_NEEDED, DT_PLTRELSZ, DT_PLTGOT, DT_HASH, DT_STRTAB, DT_SYMTAB = 0, 1, 2, 3, 4, 5, 6
DT_RELA, DT_RELASZ, DT_RELAENT, DT_STRSZ, DT_SYMENT = 7, 8, 9, 10, 11
DT_INIT, DT_FINI, DT_REL, DT_JMPREL = 12, 13, 17, 23
DT_INIT_ARRAY, DT_FINI_ARRAY, DT_INIT_ARRAYSZ, DT_FINI_ARRAYSZ = 25, 26, 27, 28
DT_GNU_HASH = 0x6FFFFEF5

R_AARCH64_ABS64 = 257
R_AARCH64_GLOB_DAT = 1025
R_AARCH64_JUMP_SLOT = 1026
R_AARCH64_RELATIVE = 1027

STT_FUNC = 2
SHN_UNDEF = 0


@dataclass
class Symbol:
    name: str
    value: int
    size: int
    type: int
    bind: int
    shndx: int

    @property
    def imported(self):
        return self.shndx == SHN_UNDEF


@dataclass
class Reloc:
    offset: int
    type: int
    sym: int
    addend: int


@dataclass
class Module:
    name: str
    image: bytearray
    text: tuple  # (start, size)
    ro: tuple
    data: tuple
    bss: tuple
    symbols: list = field(default_factory=list)
    relocs: list = field(default_factory=list)
    dynamic: dict = field(default_factory=dict)
    init_array: list = field(default_factory=list)
    fini_array: list = field(default_factory=list)
    eh_frame_hdr: tuple = (0, 0)
    frame_step_offset: int = 0  # optional runtime-owned page reserved by game-specific patches

    def u32(self, addr):
        return struct.unpack_from("<I", self.image, addr)[0]

    def u64(self, addr):
        return struct.unpack_from("<Q", self.image, addr)[0]

    def in_text(self, addr):
        return self.text[0] <= addr < self.text[0] + self.text[1]

    def in_image(self, addr):
        return 0 <= addr < len(self.image)

    def cstr(self, addr, limit=None):
        end = self.image.find(b"\0", addr, len(self.image) if limit is None else limit)
        if end < 0:
            raise ValueError("dynamic symbol name has no terminating NUL")
        return self.image[addr:end].decode("utf-8", "replace")


def load(path, name=None):
    try:
        with open(path, "rb") as f:
            return _load_image(f, name or str(path))
    except (ValueError, struct.error) as error:
        raise ValueError(f"{path}: {error}") from error
    except MemoryError as error:
        raise ValueError(f"{path}: insufficient memory for the module image") from error


def _load_image(f, name):
    header = f.read(HEADER_SIZE)
    if len(header) != HEADER_SIZE or header[:4] != b"NSO0":
        raise ValueError("missing or truncated NSO header")
    flags = struct.unpack_from("<I", header, 0x0C)[0]
    file_size = f.seek(0, 2)
    segments = []
    for i, label in enumerate(("text", "read-only data", "data")):
        file_offset, memory, size = struct.unpack_from("<III", header, 0x10 + i * 0x10)
        compressed = bool(flags & (1 << i))
        stored = struct.unpack_from("<I", header, 0x60 + i * 4)[0] if compressed else size
        if stored and (file_offset < HEADER_SIZE or file_offset + stored > file_size):
            raise ValueError(f"{label} segment is outside the file")
        if memory + size > MODULE_SPACE:
            raise ValueError(f"{label} segment exceeds the runtime's module space")
        segments.append((label, file_offset, memory, size, stored, compressed))

    regions = sorted((memory, memory + size) for _, _, memory, size, _, _ in segments if size)
    if any(end > start for (_, end), (start, _) in zip(regions, regions[1:])):
        raise ValueError("NSO segments overlap in memory")
    module_regions = [(memory, size) for _, _, memory, size, _, _ in segments]
    text, ro, data = module_regions
    data_end = sum(data)
    if regions and max(end for _, end in regions) > data_end:
        raise ValueError("a segment extends beyond the runtime's initialized data range")
    image = bytearray(data_end)
    view = memoryview(image)
    for number, (label, file_offset, memory, size, stored, compressed) in enumerate(segments):
        if not size and not stored:
            continue
        f.seek(file_offset)
        target = view[memory:memory + size]
        if compressed:
            blob = f.read(stored)
            if not stored or len(blob) != stored:
                raise ValueError(f"{label} segment is truncated")
            try:
                unpacked = lz4.block.decompress(blob, uncompressed_size=size)
            except (ValueError, lz4.block.LZ4BlockError) as error:
                raise ValueError(f"{label} segment has invalid LZ4 data") from error
            if len(unpacked) != size:
                raise ValueError(f"{label} segment has the wrong decompressed size")
            target[:] = unpacked
        elif f.readinto(target) != size:
            raise ValueError(f"{label} segment is truncated")
        # The file's own checksum, where it says to look at it: a damaged copy was lifted and compiled for half an hour
        # into a game that crashes.
        if flags & (8 << number) and hashlib.sha256(target).digest() != header[0xA0 + 0x20 * number:0xC0 + 0x20 * number]:
            raise ValueError(f"the {label} segment isn't as the file's own checksum says: the copy is damaged. "
                             "Extract or dump the game again")

    bss_size = struct.unpack_from("<I", header, 0x3C)[0]
    if data_end + bss_size > MODULE_SPACE:
        raise ValueError("BSS exceeds the runtime's module space")
    module = Module(name, image, text, ro, data, (data_end, bss_size))
    _parse_mod0(module)
    return module


def _parse_mod0(m):
    def check_span(start, size, label):
        if start < 0 or size < 0 or start + size > len(m.image):
            raise ValueError(f"{label} is outside the module image")

    check_span(4, 4, "MOD0 pointer")
    mod0 = m.u32(4)
    check_span(mod0, 24, "MOD0 header")
    if m.image[mod0:mod0 + 4] != b"MOD0":
        raise ValueError("MOD0 not found")
    dyn_off, bss_start, bss_end, eh_start, eh_end = (
        struct.unpack_from("<i", m.image, mod0 + 4 + i * 4)[0] + mod0 for i in range(5)
    )
    if not 0 <= bss_start <= bss_end <= MODULE_SPACE:
        raise ValueError("invalid MOD0 BSS range")
    if eh_start != eh_end:
        check_span(eh_start, eh_end - eh_start, "unwind header")
        m.eh_frame_hdr = (eh_start, eh_end - eh_start)
    m.bss = (bss_start, bss_end - bss_start)

    dyn = {}
    check_span(dyn_off, 16, "dynamic table")
    for addr in range(dyn_off, len(m.image) - 15, 16):
        tag, val = struct.unpack_from("<qQ", m.image, addr)
        if tag == DT_NULL:
            break
        dyn.setdefault(tag, val)
    else:
        raise ValueError("dynamic table has no end marker")
    m.dynamic = dyn

    if DT_STRTAB not in dyn or DT_SYMTAB not in dyn:
        raise ValueError("missing dynamic string or symbol table")
    strtab, symtab = dyn[DT_STRTAB], dyn[DT_SYMTAB]
    strsize = dyn.get(DT_STRSZ, len(m.image) - strtab)
    check_span(strtab, strsize, "dynamic string table")
    syment = dyn.get(DT_SYMENT, 24)
    if syment < 24:
        raise ValueError("dynamic symbol entry is smaller than its header")
    if DT_HASH in dyn:
        check_span(dyn[DT_HASH], 8, "dynamic hash table header")
        nsyms = m.u32(dyn[DT_HASH] + 4)
    else:
        # Without a symbol-count table, the symbol array precedes the strings.
        nsyms = (strtab - symtab) // syment
    check_span(symtab, syment * nsyms, "dynamic symbol table")
    for i in range(nsyms):
        st_name, st_info, _, st_shndx, st_value, st_size = struct.unpack_from(
            "<IBBHQQ", m.image, symtab + i * syment)
        if st_name >= strsize:
            raise ValueError("symbol name is outside the dynamic string table")
        m.symbols.append(Symbol(m.cstr(strtab + st_name, strtab + strsize), st_value, st_size,
                                st_info & 0xF, st_info >> 4, st_shndx))

    seen = set()

    def relocs(start, size):
        if size % 24:
            raise ValueError("relocation table has a partial entry")
        check_span(start, size, "relocation table")
        for a in range(start, start + size, 24):
            if a in seen:
                continue
            seen.add(a)
            off, info, addend = struct.unpack_from("<QQq", m.image, a)
            sym = info >> 32
            if sym and sym >= len(m.symbols):
                raise ValueError("relocation refers to a missing symbol")
            m.relocs.append(Reloc(off, info & 0xFFFFFFFF, sym, addend))

    if DT_RELAENT in dyn and dyn[DT_RELAENT] != 24:
        raise ValueError("unsupported relocation entry size")
    for start_tag, size_tag in ((DT_RELA, DT_RELASZ), (DT_JMPREL, DT_PLTRELSZ)):
        if start_tag in dyn:
            if size_tag not in dyn:
                raise ValueError("relocation table is missing its size")
            relocs(dyn[start_tag], dyn[size_tag])

    # init/fini arrays hold RELATIVE-relocated pointers: read the addends.
    rel_at = {r.offset: r for r in m.relocs}

    def ptr_array(start, size):
        if size % 8:
            raise ValueError("initializer or finalizer array has a partial pointer")
        check_span(start, size, "initializer or finalizer array")
        out = []
        for a in range(start, start + size, 8):
            r = rel_at.get(a)
            out.append(r.addend if r and r.type == R_AARCH64_RELATIVE else m.u64(a))
        return out

    if DT_INIT_ARRAY in dyn:
        if DT_INIT_ARRAYSZ not in dyn:
            raise ValueError("initializer array is missing its size")
        m.init_array = ptr_array(dyn[DT_INIT_ARRAY], dyn[DT_INIT_ARRAYSZ])
    if DT_FINI_ARRAY in dyn:
        if DT_FINI_ARRAYSZ not in dyn:
            raise ValueError("finalizer array is missing its size")
        m.fini_array = ptr_array(dyn[DT_FINI_ARRAY], dyn[DT_FINI_ARRAYSZ])


def apply_relative(m):
    """Write RELATIVE addends into the image (module base 0) so data pointers are readable statically."""
    for r in m.relocs:
        if r.type == R_AARCH64_RELATIVE and 0 <= r.offset <= len(m.image) - 8:
            struct.pack_into("<Q", m.image, r.offset, r.addend & 0xFFFFFFFFFFFFFFFF)


def plt_imports(m):
    """GOT slot address -> imported symbol name (JUMP_SLOT and GLOB_DAT)."""
    out = {}
    for r in m.relocs:
        if r.type in (R_AARCH64_JUMP_SLOT, R_AARCH64_GLOB_DAT, R_AARCH64_ABS64) and r.sym:
            s = m.symbols[r.sym]
            if s.imported:
                out[r.offset] = s.name
    return out
