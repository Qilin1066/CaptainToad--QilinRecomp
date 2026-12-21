"""Function bounds from .eh_frame_hdr / .eh_frame (every C++ function with unwind info has an FDE)."""
import struct
from dataclasses import dataclass

DW_EH_PE_omit = 0xFF
DW_EH_PE_absptr, DW_EH_PE_uleb128, DW_EH_PE_udata2, DW_EH_PE_udata4, DW_EH_PE_udata8 = 0x00, 0x01, 0x02, 0x03, 0x04
DW_EH_PE_sleb128, DW_EH_PE_sdata2, DW_EH_PE_sdata4, DW_EH_PE_sdata8 = 0x09, 0x0A, 0x0B, 0x0C
DW_EH_PE_pcrel, DW_EH_PE_datarel = 0x10, 0x30


@dataclass
class Fde:
    start: int
    size: int
    lsda: int  # 0 when absent
    personality: int  # from the CIE, 0 when absent


def _leb(b, p, end, signed=False):
    value = 0
    for shift in range(0, 70, 7):
        if p < 0 or p >= end:
            raise ValueError("truncated unwind integer")
        x = b[p]
        p += 1
        value |= (x & 0x7F) << shift
        if not x & 0x80:
            if signed and x & 0x40:
                value -= 1 << (shift + 7)
            fits = -(1 << 63) <= value < (1 << 63) if signed else value < (1 << 64)
            if fits:
                return value, p
            break
    raise ValueError("unwind integer exceeds 64 bits")


_POINTER_FORMATS = {
    DW_EH_PE_absptr: "<Q", DW_EH_PE_udata2: "<H", DW_EH_PE_udata4: "<I", DW_EH_PE_udata8: "<Q",
    DW_EH_PE_sdata2: "<h", DW_EH_PE_sdata4: "<i", DW_EH_PE_sdata8: "<q",
}


def _read(b, p, enc, end, datarel=0):
    """Read an encoded pointer at p; returns (value, new p)."""
    if enc == DW_EH_PE_omit:
        return 0, p
    fmt = enc & 0x0F
    at = p
    if fmt in _POINTER_FORMATS:
        layout = _POINTER_FORMATS[fmt]
        size = struct.calcsize(layout)
        if p < 0 or p + size > end:
            raise ValueError("truncated unwind pointer")
        v, p = struct.unpack_from(layout, b, p)[0], p + size
    elif fmt in (DW_EH_PE_uleb128, DW_EH_PE_sleb128):
        v, p = _leb(b, p, end, signed=fmt == DW_EH_PE_sleb128)
    else:
        raise ValueError(f"pointer encoding {enc:#x}")
    app = enc & 0x70
    if app == DW_EH_PE_pcrel:
        v += at
    elif app == DW_EH_PE_datarel:
        v += datarel
    elif app:
        raise ValueError(f"pointer application {enc:#x}")
    return v & 0xFFFFFFFFFFFFFFFF, p


def _record_end(b, p):
    if p < 0 or p + 8 > len(b):
        raise ValueError("unwind record is outside the module image")
    length = struct.unpack_from("<I", b, p)[0]
    if length < 4 or p + 4 + length > len(b):
        raise ValueError("invalid unwind record length")
    return p + 4 + length


def _cie(b, p):
    """Parse the CIE at p; returns (fde pointer encoding, lsda encoding, personality)."""
    limit = _record_end(b, p)
    if struct.unpack_from("<I", b, p + 4)[0] != 0 or p + 8 >= limit:
        raise ValueError("invalid unwind CIE")
    q = p + 8  # length + CIE id
    version = b[q]
    q += 1
    end = b.find(b"\0", q, limit)
    if end < 0:
        raise ValueError("unterminated unwind augmentation")
    aug = b[q:end].decode()
    q = end + 1
    if version == 4:
        if q + 2 > limit or b[q:q + 2] != b"\x08\x00":
            raise ValueError("unsupported unwind address or segment size")
        q += 2
    _, q = _leb(b, q, limit)  # code alignment
    _, q = _leb(b, q, limit, signed=True)  # data alignment
    if version == 1:
        if q >= limit:
            raise ValueError("missing unwind return register")
        q += 1
    else:
        _, q = _leb(b, q, limit)
    fde_enc, lsda_enc, pers = DW_EH_PE_absptr, DW_EH_PE_omit, 0
    if aug.startswith("z"):
        size, q = _leb(b, q, limit)
        if q + size > limit:
            raise ValueError("unwind augmentation exceeds its record")
        limit = q + size
        for c in aug[1:]:
            if c in "RLP" and q >= limit:
                raise ValueError("truncated unwind augmentation")
            if c == "R":
                fde_enc = b[q]
                q += 1
            elif c == "L":
                lsda_enc = b[q]
                q += 1
            elif c == "P":
                penc = b[q]
                pers, q = _read(b, q + 1, penc, limit)
            elif c in "SB":
                pass
            else:
                break
    return fde_enc, lsda_enc, pers


def parse(m):
    """All FDEs of the module, sorted by start address."""
    b = m.image
    hdr, size = m.eh_frame_hdr
    if not size:
        return []
    end = hdr + size
    if hdr < 0 or size < 4 or end > len(b):
        raise ValueError("truncated unwind header")
    version, frame_enc, count_enc, table_enc = b[hdr:hdr + 4]
    if version != 1:
        raise ValueError(f"eh_frame_hdr version {version}")
    p = hdr + 4
    _, p = _read(b, p, frame_enc, end)
    count, p = _read(b, p, count_enc, end)
    if count > (end - p) // 2 or (count and table_enc == DW_EH_PE_omit):
        raise ValueError("unwind table count exceeds its header")
    cies = {}
    seen = set()
    fdes = []
    for _ in range(count):
        _, p = _read(b, p, table_enc, end, hdr)
        fde, p = _read(b, p, table_enc, end, hdr)
        if fde in seen:
            continue
        seen.add(fde)
        fde_end = _record_end(b, fde)
        cie_ptr = fde + 4 - struct.unpack_from("<I", b, fde + 4)[0]
        if cie_ptr not in cies:
            cies[cie_ptr] = _cie(b, cie_ptr)
        fde_enc, lsda_enc, pers = cies[cie_ptr]
        q = fde + 8
        start, q = _read(b, q, fde_enc, fde_end)
        size, q = _read(b, q, fde_enc & 0x0F, fde_end)
        lsda = 0
        if lsda_enc != DW_EH_PE_omit:
            extra, q = _leb(b, q, fde_end)
            if q + extra > fde_end:
                raise ValueError("unwind augmentation exceeds its record")
            lsda, q = _read(b, q, lsda_enc, q + extra)
        fdes.append(Fde(start, size, lsda, pers))
    fdes.sort(key=lambda f: f.start)
    return fdes
