#!/usr/bin/env python3
# Adapted from containers.py and exefs_shaders.py (MIT, see THIRD-PARTY-NOTICES.md); changes: the formats of
# Captain Toad: Treasure Tracker 1.3.0 (FSHA 7, raw NVN program files, BNSH inside effect and layout archives,
# shaders built into the executable), a magic sweep that proves every control section was claimed, and one job
# directory for the whole game.
"""Find every Maxwell shader stage in the game's files and write the translator's job directory.

Usage:
  python tools/gpu/shader_archives.py census <romfs> [--exefs <dir>]
  python tools/gpu/shader_archives.py extract <romfs> <jobs dir> [--exefs <dir>]
  python tools/gpu/shader_archives.py programs <romfs> <manifest> [--exefs <dir>]

<romfs> is an extracted RomFS (or any folder of the game's files); <exefs> holds the NSOs (main, sdk), whose
built-in shaders are found by their magics. The job directory gets code_<key>.bin (the code block as NVN reads
it: 0x30-byte header, SPH for graphics stages, Maxwell instructions, constant data), ctrl_<key>.bin (the NVN
control section of the first stage that used it) and jobs.tsv (one line per distinct code block). <key> is the
first 16 bytes of SHA-256 over the code block, in hex: what runtime/gpu computes at run time from the code
pointer NVN is given.

Containers understood (all nesting followed; .szs Yaz0 and .zs zstd decompressed):
  SARC   archive (little endian; the big-endian Wii U leftovers are skipped)
  FSHA   G3d2 shader archive: its BNSH files are found by magic inside it
  BNSH   nn::gfx shader file: variations -> program -> per-stage code descriptor (control + code)
  BAHS   agl shader archive binary (.sharcb), version 9: records -> code area
  VFXB   Vfx2 effect binary (.ptcl): its BNSH files, found by magic
  NVN raw program file (*_nvn_shader.bin): u32 control offsets x2, u32 code offsets x2
Anything else is swept: code blocks (0x12345678/9 + 0x2c zero bytes) are paired with a control section
(0x98761234) whose fields describe them exactly. Executables are only swept.

`programs` adds to a pipeline manifest (runtime/render/data/pipelines.manifest) a line for every program the
files pair stages into (a BNSH variation, a raw NVN program file) that the manifest doesn't name yet: its stages'
keys only, so the renderer builds programs no replay drew ahead too.

Game data never enters the repository: the job directory must be outside it.
"""
from __future__ import annotations

import argparse
import collections
import hashlib
import os
import re
import stat
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.realpath(os.path.join(HERE, "..", ".."))


def inside_repository(path):
    """True if `path` is in this source tree (game data must never be written there). A player kit holds these
    tools as <kit>/gpu, under no repository: nothing to guard there."""
    if not os.path.exists(os.path.join(REPO, ".git")):
        return False
    try:
        return os.path.commonpath((os.path.realpath(path), REPO)) == REPO
    except ValueError:  # another drive (Windows)
        return False

STAGES = ("vertex", "hull", "domain", "geometry", "pixel", "compute")  # nn::gfx ShaderStage order
SPH_TYPE = {1: "vertex", 2: "hull", 3: "domain", 4: "geometry", 5: "pixel"}  # SPH word 0 bits 10..13
CODE_MAGIC_GRAPHICS = 0x12345678
CODE_MAGIC_COMPUTE = 0x12345679
CONTROL_MAGIC = 0x98761234
CONTROL_MIN = 0x760  # every field the translator reads lies below this
EXIT = struct.pack("<Q", 0xE30000000007000F)


def u16(d, o):
    return struct.unpack_from("<H", d, o)[0]


def u32(d, o):
    return struct.unpack_from("<I", d, o)[0]


def s32(d, o):
    return struct.unpack_from("<i", d, o)[0]


def u64(d, o):
    return struct.unpack_from("<Q", d, o)[0]


def up(x, a=0x100):
    return (x + a - 1) & ~(a - 1)


def code_key(code: bytes) -> str:
    return hashlib.sha256(code).hexdigest()[:32]


class Stage:
    """One stage: its code block and control section, as offsets into the top-level file's bytes."""

    def __init__(self, sid, kind, code_off, ctrl_off, ctrl_size, data):
        self.id = sid
        self.kind = kind
        self.code_off = code_off
        self.ctrl_off = ctrl_off
        self.ctrl_size = ctrl_size
        self.code_size = u32(data, ctrl_off + 0x704) if ctrl_off + 0x708 <= len(data) else 0
        self.problems = check_stage(self, data)
        code = bytes(data[code_off:code_off + self.code_size])
        self.key = code_key(code)


def check_stage(st, d):
    """What does not match the layout NVN uses. Empty = the stage looks right."""
    if st.ctrl_off + CONTROL_MIN > len(d) or st.code_off + st.code_size > len(d) or not st.code_size:
        return ["out of file"]
    bad = []
    if u32(d, st.ctrl_off) != CONTROL_MAGIC:
        bad.append("control magic")
    start, length = u32(d, st.ctrl_off + 0x708), u32(d, st.ctrl_off + 0x6F8)
    const_size, const_off = u32(d, st.ctrl_off + 0x6FC), u32(d, st.ctrl_off + 0x700)
    # Graphics code starts with the 0x30-byte NVN header (then the SPH). Compute code has the header and starts at
    # 0x100 in newer SDKs; this game's compiler puts compute instructions at 0 with no header.
    magic = u32(d, st.code_off)
    if start and magic != (CODE_MAGIC_COMPUTE if st.kind == "compute" else CODE_MAGIC_GRAPHICS):
        bad.append(f"code magic {magic:#x}")
    if start not in ((0, 0x100) if st.kind == "compute" else (0x30,)) or start + length > st.code_size:
        bad.append("program start / length")
    elif const_size and (const_off != up(start + length) or st.code_size != up(const_off + const_size)):
        bad.append("constant data / size")
    if st.kind != "compute" and SPH_TYPE.get((u32(d, st.code_off + 0x30) >> 10) & 0xF) != st.kind:
        bad.append("SPH type")
    return bad


class Container:
    def __init__(self, kind, path, off, size):
        self.kind, self.path, self.off, self.size = kind, path, off, size
        self.stages: list[Stage] = []
        self.children: list[Container] = []


# ---- BNSH: nn::gfx ResShaderFile ----------------------------------------------------------------------------

def parse_bnsh(d, base, path, size=None):
    if size is None:
        size = len(d) - base
    if size < 0x20 or bytes(d[base:base + 8]) != b"BNSH\0\0\0\0":
        raise ValueError(f"no BNSH at {base:#x}")
    c = Container("BNSH", path, base, u32(d, base + 0x1C))
    if not 0x20 <= c.size <= size:
        raise ValueError("BNSH size outside its enclosing member")

    def offset(rel, length):
        if rel < 0x20 or rel > c.size or length > c.size - rel:
            raise ValueError("BNSH data outside the shader file")
        return base + rel

    g = offset(u16(d, base + 0x16), 0x28)  # "grsc": ResShaderContainerData
    if bytes(d[g:g + 4]) != b"grsc":
        raise ValueError(f"no grsc block at {g:#x}")
    nvar, var_array = u32(d, g + 0x1C), u64(d, g + 0x20)
    if not nvar:
        return c
    variations = offset(var_array, nvar * 0x40)
    for k in range(nvar):
        binary = u64(d, variations + k * 0x40 + 0x10)  # ResShaderVariationData: source, IL, binary, ...
        if not binary:
            continue
        p = offset(binary, 8 + len(STAGES) * 8)  # ResShaderProgramData: per-stage code descriptor pointers at +8
        for s, kind in enumerate(STAGES):
            sc = u64(d, p + 8 + s * 8)
            if not sc:
                continue
            sc = offset(sc, 0x20)  # ResShaderCodeData
            ctrl_size = u32(d, sc + 0x1C)
            control = offset(u64(d, sc + 8), max(ctrl_size, CONTROL_MIN))
            code_size = u32(d, control + 0x704)
            code = offset(u64(d, sc + 0x10), code_size)
            c.stages.append(Stage(f"{path}/v{k:05d}/{kind}", kind, code, control, ctrl_size, d))
    return c


def bnsh_inside(d, base, size, path, kind):
    """Every BNSH file inside an outer container that holds them as members (FSHA, VFXB)."""
    c = Container(kind, path, base, size)
    for m in re.finditer(re.escape(b"BNSH\0\0\0\0"), bytes(d[base:base + size])):
        c.children.append(parse_bnsh(d, base + m.start(), f"{path}/BNSH@{m.start():#x}", size - m.start()))
    return c


# ---- BAHS: agl ShaderArchive binary, version 9 ----------------------------------------------------------------

BAHS_STAGES = {0: "vertex", 1: "pixel", 2: "geometry", 3: "compute"}


def parse_bahs(d, base, path, size=None):
    """Header: "BAHS", u32 version, u32 size, u32, u32, u32 records offset, u32 code area size, u32 code area
    offset. Records area: zeros, then u32 area size, u32 count and `count` records of u32 size, u32 stage, u32 0,
    u32 size - 0x10, u32 code offset (in the code area), u32 0, u32 control size, s32 control offset from the
    record + 0x10 (negative: shared with an earlier record). The program table that follows names them."""
    if size is None:
        size = len(d) - base
    if size < 0x20 or bytes(d[base:base + 4]) != b"BAHS":
        raise ValueError(f"no BAHS at {base:#x}")
    c = Container("BAHS", path, base, u32(d, base + 8))
    rec_area, code_area = u32(d, base + 0x14), u32(d, base + 0x1C)
    if not 0x20 <= rec_area < code_area <= c.size <= size:
        raise ValueError("invalid BAHS records or code area")
    code_start, limit = base + code_area, base + c.size
    o = base + rec_area
    while o + 8 <= code_start and not u32(d, o):
        o += 4
    if o + 8 > code_start:
        raise ValueError("missing BAHS record table")
    area_size, count = u32(d, o), u32(d, o + 4)
    if not 8 <= area_size <= code_start - o or count > (area_size - 8) // 0x20:
        raise ValueError("invalid BAHS record count or size")
    r = o + 8
    records_end = o + area_size
    for k in range(count):
        if r + 0x20 > records_end:
            raise ValueError("short BAHS record")
        rsize, stage, code, ctrl_size, ctrl_rel = u32(d, r), u32(d, r + 4), u32(d, r + 0x10), u32(d, r + 0x18), s32(d, r + 0x1C)
        if not 0x20 <= rsize <= records_end - r:
            raise ValueError("BAHS record outside its table")
        control = r + 0x10 + ctrl_rel
        if control < o + 8 or control + max(ctrl_size, CONTROL_MIN) > records_end:
            raise ValueError("BAHS control data outside its table")
        code_size = u32(d, control + 0x704)
        if code > limit - code_start or code_size > limit - code_start - code:
            raise ValueError("BAHS shader code outside its archive")
        kind = BAHS_STAGES.get(stage, f"stage{stage}")
        c.stages.append(Stage(f"{path}/r{k:04d}/{kind}", kind, code_start + code, control, ctrl_size, d))
        r += rsize
    if r != o + area_size:
        raise ValueError(f"BAHS records end at {r:#x}, expected {o + area_size:#x}")
    return c


# ---- NVN raw program file -------------------------------------------------------------------------------------

def parse_nvn_raw(d, base, size, path):
    """u32 control offset of stage 0 and 1, u32 code offset of stage 0 and 1 (vertex, pixel)."""
    c = Container("NVNRAW", path, base, size)
    ctrl0, ctrl1, code0, code1 = struct.unpack_from("<4I", d, base)
    for n, (ctrl, code) in enumerate(((ctrl0, code0), (ctrl1, code1))):
        kind = SPH_TYPE.get((u32(d, base + code + 0x30) >> 10) & 0xF, "pixel")
        c.stages.append(Stage(f"{path}/{n}/{kind}", kind, base + code, base + ctrl, CONTROL_MIN, d))
    return c


def is_nvn_raw(d, base, size):
    if size < 0x40 or base < 0 or base + size > len(d):
        return False
    ctrl0, ctrl1, code0, code1 = struct.unpack_from("<4I", d, base)
    return (ctrl0 == 0x10 and max(ctrl0, ctrl1) + CONTROL_MIN <= size and max(code0, code1) + 0x34 <= size
            and u32(d, base + ctrl0) == CONTROL_MAGIC
            and u32(d, base + ctrl1) == CONTROL_MAGIC and u32(d, base + code0) == CODE_MAGIC_GRAPHICS
            and u32(d, base + code1) == CODE_MAGIC_GRAPHICS)


# ---- The sweep: code blocks paired with control sections by their fields ---------------------------------------

def control_sections(d, base, size):
    out = []
    for m in re.finditer(re.escape(struct.pack("<I", CONTROL_MAGIC)), bytes(d[base:base + size])):
        o = base + m.start()
        if m.start() % 4 == 0 and o + CONTROL_MIN <= len(d) and 0 < u32(d, o + 0x704) < 1 << 24:
            out.append(o)
    return out


def code_blocks(d, base, size):
    pat = b"(?:\x78|\x79)\x56\x34\x12" + b"\0" * 0x2C
    return [base + m.start() for m in re.finditer(pat, bytes(d[base:base + size])) if m.start() % 4 == 0]


def fits(d, p, c, end):
    s, start, plen, csize, coff = (u32(d, c + o) for o in (0x704, 0x708, 0x6F8, 0x6FC, 0x700))
    compute = u32(d, p) == CODE_MAGIC_COMPUTE
    if p + s > end or start != (0x100 if compute else 0x30) or start + plen > s:
        return False
    if EXIT not in d[p + start:p + start + plen] or d[p + start + plen - 8:p + start + plen] == bytes(8):
        return False
    if csize:
        if coff != up(start + plen) or s != up(coff + csize) or d[p + coff + csize:p + s].strip(b"\0"):
            return False
    elif s != up(start + plen):
        return False
    if d[p + start + plen:p + up(start + plen)].strip(b"\0"):
        return False
    return compute or (u32(d, p + start) >> 10) & 0xF in (1, 5)


def sweep(d, base, size, path, claimed_code, claimed_ctrl):
    """Stages that no structure claimed. Each unclaimed code block gets the control section that describes it;
    several may fit (a shorter size fits when constant data ends in zeros): the longest wins, and the fields the
    translator reads must agree, else the block is reported."""
    c = Container("SWEEP", path, base, size)
    ctrls = control_sections(d, base, size)
    codes = code_blocks(d, base, size)
    unclaimed = [p for p in codes if p not in claimed_code]
    c.ambiguous = []
    for i, p in enumerate(codes):
        if p in claimed_code:
            continue
        room = (codes[i + 1] if i + 1 < len(codes) else base + size)
        cands = [x for x in ctrls if fits(d, p, x, room)]
        if not cands:
            continue
        longest = max(u32(d, x + 0x704) for x in cands)
        cands = [x for x in cands if u32(d, x + 0x704) == longest]
        keys = {(bytes(d[x + 0x6F8:x + 0x70C]), bytes(d[x + 0x748:x + 0x758])) for x in cands}
        if len(keys) > 1:
            c.ambiguous.append(p)
            continue
        x = cands[0]
        kind = "compute" if u32(d, p) == CODE_MAGIC_COMPUTE else SPH_TYPE[(u32(d, p + 0x30) >> 10) & 0xF]
        c.stages.append(Stage(f"{path}/@{p - base:#x}/{kind}", kind, p, x, CONTROL_MIN, d))
    c.unclaimed_codes = len(unclaimed)
    c.unclaimed_ctrls = len([x for x in ctrls if x not in claimed_ctrl])
    return c


# ---- Files -----------------------------------------------------------------------------------------------------

def sarc_files(d, base, size):
    """Read SARC file entries using the archive's byte order and member boundary."""
    if size < 0x28:
        raise ValueError("short SARC header")
    order = {b"\xff\xfe": "<", b"\xfe\xff": ">"}.get(bytes(d[base + 6:base + 8]))
    if order is None:
        raise ValueError("invalid SARC byte order")
    header_size = struct.unpack_from(order + "H", d, base + 4)[0]
    archive_size, data_offset = struct.unpack_from(order + "II", d, base + 8)
    sfat = base + header_size
    data, limit = base + data_offset, base + archive_size
    if header_size < 0x14 or archive_size > size or data > limit or sfat + 12 > data or d[sfat:sfat + 4] != b"SFAT":
        raise ValueError("invalid SARC header or SFAT block")
    fat_size, count = struct.unpack_from(order + "HH", d, sfat + 4)
    nodes = sfat + fat_size
    sfnt = nodes + count * 16
    if fat_size < 12 or sfnt + 8 > data or d[sfnt:sfnt + 4] != b"SFNT":
        raise ValueError("SARC node table outside the name table")
    name_size = struct.unpack_from(order + "H", d, sfnt + 4)[0]
    names = sfnt + name_size
    if name_size < 8 or names > data:
        raise ValueError("invalid SARC name table")
    out = []
    for k in range(count):
        _, attr, start, end = struct.unpack_from(order + "IIII", d, nodes + k * 16)
        if start > end or end > limit - data:
            raise ValueError("SARC member outside the data section")
        name = f"{k:04d}.bin"
        if attr >> 24:
            name_at = names + (attr & 0xFFFFFF) * 4
            if name_at >= data:
                raise ValueError("SARC member name outside the name table")
            end_name = d.find(b"\0", name_at, data)
            if end_name < 0:
                raise ValueError("unterminated SARC member name")
            name = bytes(d[name_at:end_name]).decode("utf-8", "replace")
        out.append((name, data + start, end - start))
    return out


def open_blob(d, base, size, path):
    """A Container tree for what is at `base`, or None when it holds no shaders."""
    if base < 0 or size < 0 or base + size > len(d):
        raise ValueError("shader archive member outside the file")
    magic = bytes(d[base:base + min(size, 8)])
    c = None
    if magic[:4] == b"SARC":
        c = Container("SARC", path, base, size)
        for name, off, n in sarc_files(d, base, size):
            sub = open_blob(d, off, n, f"{path}/{name}")
            if sub:
                c.children.append(sub)
    elif magic == b"FSHA    ":
        c = bnsh_inside(d, base, size, path, "FSHA")
    elif magic == b"VFXB    ":
        c = bnsh_inside(d, base, size, path, "VFXB")
    elif magic == b"BNSH\0\0\0\0":
        c = parse_bnsh(d, base, path, size)
    elif magic[:4] == b"BAHS":
        c = parse_bahs(d, base, path, size)
    elif is_nvn_raw(d, base, size):
        c = parse_nvn_raw(d, base, size, path)
    elif size and d.find(struct.pack("<I", CONTROL_MAGIC), base, base + size) >= 0:
        c = Container("BLOB", path, base, size)  # unknown member with control sections: swept below
    if c is None or not (c.stages or c.children or c.kind == "BLOB"):
        return None
    return c


def _literal_runs(flags):
    """A flag byte as steps: a number of literal bytes, or 0 for a back reference."""
    steps = []
    for bit in range(7, -1, -1):
        if not flags >> bit & 1:
            steps.append(0)
        elif steps and steps[-1]:
            steps[-1] += 1
        else:
            steps.append(1)
    return tuple(steps)


YAZ0_STEPS = tuple(_literal_runs(flags) for flags in range(256))


def yaz0(data):
    """Yaz0 (.szs): u32 "Yaz0", u32 BE size, 8 reserved; groups of 8 chunks led by a flag byte (1 = literal byte,
    0 = back reference: 4-bit length + 12-bit distance, length 0 meaning an extra byte + 0x12)."""
    if len(data) < 16 or data[:4] != b"Yaz0":
        raise ValueError("short or invalid Yaz0 header")
    size = struct.unpack_from(">I", data, 4)[0]
    # A three-byte back reference produces at most 273 bytes.
    if size > (len(data) - 16) * 91:
        raise ValueError("Yaz0 output size exceeds what this stream can encode")
    # (Most of the shader step's time was here, a call for each byte: literals by the run, and the end of the output
    # looked for only once a group could reach it.)
    out = bytearray()
    src = 16
    dst = 0
    steps_of = YAZ0_STEPS
    try:
        while dst < size:
            near_end = size - dst < 8 * 273
            flags = data[src]
            src += 1
            for literals in steps_of[flags]:
                if literals:
                    if near_end and literals > size - dst:
                        literals = size - dst
                        if not literals:
                            break
                    out += data[src:src + literals]
                    src += literals
                    dst += literals
                    continue
                if near_end and dst == size:
                    break
                b1 = data[src]
                back = dst - ((b1 & 0x0F) << 8 | data[src + 1]) - 1
                if b1 >= 0x10:
                    n = (b1 >> 4) + 2
                    src += 2
                else:
                    n = data[src + 2] + 0x12
                    src += 3
                if back < 0:
                    raise ValueError("Yaz0 back reference precedes decoded data")
                if near_end and n > size - dst:
                    raise ValueError("Yaz0 back reference exceeds declared output size")
                if back + n <= dst:
                    out += out[back:back + n]
                else:
                    # Overlap repeats the bytes between the reference and the current output position.
                    period = out[back:dst]
                    out += (period * (n // len(period) + 1))[:n]
                dst += n
    except IndexError:
        raise ValueError("truncated Yaz0 stream") from None
    if len(out) != size:  # (a slice past the end is short, not an error)
        raise ValueError("truncated Yaz0 stream")
    return bytes(out)


def read_file(path):
    with open(path, "rb") as stream:
        raw = stream.read()
    if raw[:4] == b"Yaz0":
        return yaz0(raw)
    if path.endswith(".zs"):
        import zstandard  # only for games that ship .zs; this one does not
        return zstandard.ZstdDecompressor().decompress(raw, max_output_size=1 << 31)
    return raw


def walk(c):
    yield c
    for sub in c.children:
        yield from walk(sub)


def exefs_image(path):
    """An NSO's flat image (text, rodata, data at their offsets), through tools/switch/nso_info.py."""
    sys.path.insert(0, os.path.join(HERE, "..", "switch"))  # tools/switch here; <kit>/switch in a player kit
    import nso_info  # noqa: E402
    return bytes(nso_info.load_nso(path).image)


def scan_file(data, name):
    """The container tree of one file, with a sweep over what the structures did not claim."""
    try:
        root = open_blob(data, 0, len(data), name)
    except (ValueError, struct.error, IndexError, RecursionError) as e:
        print(f"{name}: {e}", file=sys.stderr)
        root = None
    claimed_code = {s.code_off for x in walk(root) for s in x.stages} if root else set()
    claimed_ctrl = {s.ctrl_off for x in walk(root) for s in x.stages} if root else set()
    if struct.pack("<I", CONTROL_MAGIC) in data:
        sw = sweep(data, 0, len(data), name, claimed_code, claimed_ctrl)
        if sw.stages or sw.unclaimed_ctrls or sw.ambiguous:
            root = root or Container("FILE", name, 0, len(data))
            root.children.append(sw)
    return root


# The RomFS folders that hold programs (the census over every file finds none elsewhere: ObjectData and StageData
# are models, textures and levels). census/extract --all scans everything, to check that this still holds.
SHADER_DIRS = ("ShaderData", "SystemData", "EffectData", "LayoutData", "common")


def raise_walk_error(error):
    raise error


def shader_paths(romfs, exefs, everything=False):
    """Yield the source tree, relative name, and path of each file the extractor reads."""
    if everything:
        roots = [romfs]
    else:
        with os.scandir(romfs) as entries:
            roots = sorted(entry.path for entry in entries if entry.name in SHADER_DIRS and entry.is_dir())
        if not roots:
            raise ValueError(f"{romfs}: none of the shader folders ({', '.join(SHADER_DIRS)}); is this the game's RomFS?")
    # Keep the same file order whether walking every directory or just the shader directories.
    for root in roots:
        for dirpath, dirs, files in os.walk(root, onerror=raise_walk_error):
            dirs.sort()
            for filename in sorted(files):
                path = os.path.join(dirpath, filename)
                yield "romfs", os.path.relpath(path, romfs).replace(os.sep, "/"), path
    if exefs:
        for filename in ("main", "sdk"):
            path = os.path.join(exefs, filename)
            try:
                mode = os.stat(path).st_mode
            except FileNotFoundError:
                continue
            if stat.S_ISREG(mode):
                yield "exefs", filename, path


def game_files(romfs, exefs, everything=False):
    for tree, name, path in shader_paths(romfs, exefs, everything):
        if tree == "exefs":
            yield f"exefs/{name}", (lambda path=path: exefs_image(path))
        else:
            yield name, (lambda path=path: read_file(path))


def shader_bytes(task):
    """One file's bytes, unpacked, or None where they hold no shaders; or what is wrong with it. (In a worker process:
    the many files without any don't come back to be looked through.)"""
    tree, path = task
    try:
        data = exefs_image(path) if tree == "exefs" else read_file(path)
    except (OSError, ValueError, struct.error, IndexError) as e:
        return None, str(e)
    return (data if struct.pack("<I", CONTROL_MAGIC) in data or data[:4] == b"Yaz0" else None), None


def loaded_files(paths):
    """(name, bytes or None, error or None) of each file, in order: unpacked by up to four processes when there is
    enough to unpack to be worth their start."""
    tasks = [(tree, path) for tree, _, path in paths]
    names = [f"exefs/{name}" if tree == "exefs" else name for tree, name, _ in paths]
    jobs = min(4, (os.cpu_count() or 1), len(tasks))
    done = 0
    if jobs > 1 and sum(os.path.getsize(path) for _, path in tasks) > 8 << 20:
        # (Not multiprocessing's Pool: that one waits for ever for a process that was ended from outside.)
        try:
            import multiprocessing
            from concurrent.futures import ProcessPoolExecutor
            from concurrent.futures.process import BrokenProcessPool
            pool = ProcessPoolExecutor(jobs, multiprocessing.get_context("spawn"))
            waiting = collections.deque(pool.submit(shader_bytes, task) for task in tasks)
        except (ImportError, OSError, NotImplementedError, RuntimeError) as e:  # (Android's Python has no semaphores for it)
            print(f"  one process: {e}")
        else:
            with pool:
                while waiting:
                    try:
                        result = waiting.popleft().result()
                    except BrokenProcessPool:
                        print("  a process was ended from outside (memory ran short?): one reads the files left")
                        break
                    yield (names[done], *result)
                    done += 1
    for name, task in zip(names[done:], tasks[done:]):
        yield (name, *shader_bytes(task))


def collect(romfs, exefs, everything=False):
    """{key: (stage, code bytes, ctrl bytes, first id, uses)} and per-group statistics."""
    blocks = {}
    groups = collections.OrderedDict()
    issues = []
    programs = {}  # the stages' keys in nn::gfx order (vertex, hull, domain, geometry, pixel): first id
    for name, data, e in loaded_files(list(shader_paths(romfs, exefs, everything))):
        if e is not None:
            # One damaged or unreadable archive: said (with its name) and passed over, not a traceback for the step.
            print(f"{name}: can't read it ({e}): its shaders are left out; extract the game again if it is damaged",
                  file=sys.stderr)
            issues.append(f"{name}: unreadable ({e})")
            continue
        if data is None:
            continue
        root = scan_file(data, name)
        if not root:
            continue
        group = name.split("/")[0] if "/" in name else name
        g = groups.setdefault(group, collections.Counter())
        g["files"] += 1
        for x in walk(root):
            if x.kind in ("BNSH", "NVNRAW"):
                by_program = collections.OrderedDict()
                for st in x.stages:
                    by_program.setdefault(st.id.rsplit("/", 1)[0], []).append(st)
                for pid, stages in by_program.items():
                    if any(st.problems for st in stages):
                        continue
                    keys = [None] * 5
                    for st in stages:
                        if st.kind in STAGES[:5]:
                            keys[STAGES.index(st.kind)] = st.key
                    if keys[0] and keys[4]:
                        programs.setdefault(tuple(keys), pid)
            if x.kind == "SWEEP":
                g["swept stages"] += len(x.stages)
                if x.unclaimed_ctrls - len(x.stages) > 0:
                    issues.append(f"{x.path}: {x.unclaimed_ctrls} control sections unclaimed, {len(x.stages)} paired")
                for p in x.ambiguous:
                    issues.append(f"{x.path}: code block at {p:#x} fits control sections that disagree")
            for s in x.stages:
                g["stages"] += 1
                g["stages " + s.kind] += 1
                if s.problems:
                    issues.append(f"{s.id}: {', '.join(s.problems)}")
                    g["layout failures"] += 1
                    continue
                code = bytes(data[s.code_off:s.code_off + s.code_size])
                ctrl = bytes(data[s.ctrl_off:s.ctrl_off + max(s.ctrl_size, CONTROL_MIN)])
                have = blocks.get(s.key)
                if have is None:
                    blocks[s.key] = [s.kind, code, ctrl, s.id, 1, group]
                    g["distinct blocks"] += 1
                else:
                    have[4] += 1
                    # The translator reads +0x6f8..+0x70c (program) and +0x748..+0x758 (work group, shared memory)
                    if have[2][0x6F8:0x70C] != ctrl[0x6F8:0x70C] or have[2][0x748:0x758] != ctrl[0x748:0x758]:
                        issues.append(f"{s.id}: same code as {have[3]}, control fields differ")
    return blocks, groups, issues, programs


def add_programs(manifest, programs):
    """Append the programs the manifest doesn't name (after its draws: indices of named programs are kept)."""
    with open(manifest, encoding="utf-8", newline="") as f:
        text = f.read()
    if not text.startswith("toad-pipelines 1"):
        sys.exit(f"{manifest}: not a pipeline manifest")
    have = {tuple(None if k == "-" else k for k in line.split()[1:6]) for line in text.splitlines() if line.startswith("p ")}
    new = [p for p in programs if p not in have]
    if not text.endswith("\n"):
        text += "\n"
    text += "".join("p " + " ".join(k or "-" for k in p) + "\n" for p in new)
    with open(manifest, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    print(f"{manifest}: {len(programs)} programs in the files, {len(new)} added ({len(have)} named before)")


def report(blocks, groups, issues):
    print(f"{'group':28} {'files':>6} {'stages':>8} {'vertex':>7} {'pixel':>7} {'compute':>8} {'distinct':>9} {'swept':>6}")
    for name, g in groups.items():
        print(f"{name:28} {g['files']:6} {g['stages']:8} {g['stages vertex']:7} {g['stages pixel']:7} "
              f"{g['stages compute']:8} {g['distinct blocks']:9} {g['swept stages']:6}")
    kinds = collections.Counter(b[0] for b in blocks.values())
    print(f"\n{sum(g['stages'] for g in groups.values())} stages, {len(blocks)} distinct code blocks "
          f"({', '.join(f'{n} {k}' for k, n in kinds.most_common())}), "
          f"{sum(len(b[1]) for b in blocks.values())} bytes of code")
    print(f"{len(issues)} issues")
    for line in issues[:40]:
        print("  " + line)


def main():
    for stream in (sys.stdout, sys.stderr):  # (a pipe on Windows takes the PC's code page: a folder named in other
        if hasattr(stream, "reconfigure"):   # letters ended the program. Its reader, the launcher, takes UTF-8.)
            stream.reconfigure(encoding="utf-8", errors="backslashreplace")
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("command", choices=("census", "extract", "programs"))
    ap.add_argument("romfs")
    ap.add_argument("out", nargs="?")
    ap.add_argument("--exefs")
    ap.add_argument("--all", action="store_true", help="every RomFS file, not just the shader folders")
    a = ap.parse_args()
    # What the command needs, checked before the minutes of reading the game's files.
    if a.command in ("programs", "extract") and not a.out:
        sys.exit("programs needs a manifest" if a.command == "programs" else "extract needs a job directory")
    if a.command == "extract" and inside_repository(os.path.realpath(a.out)):
        sys.exit(f"refusing to write game data inside the repository: {os.path.realpath(a.out)}")
    if not os.path.isdir(a.romfs):
        sys.exit(f"no RomFS folder at {a.romfs}")
    try:
        blocks, groups, issues, programs = collect(a.romfs, a.exefs, a.all)
    except (OSError, ValueError) as error:
        sys.exit(str(error))
    report(blocks, groups, issues)
    if a.command == "programs":
        if not a.out:
            sys.exit("programs needs a manifest")
        add_programs(a.out, programs)
        return
    if a.command == "extract":
        if not a.out:
            sys.exit("extract needs a job directory")
        out = os.path.realpath(a.out)
        if inside_repository(out):
            sys.exit(f"refusing to write game data inside the repository: {out}")
        os.makedirs(out, exist_ok=True)
        # UTF-8 whatever the locale (the kit runs this with -I, where PYTHONUTF8 is ignored): RomFS and archive member
        # names outside cp1252 stopped the whole step with a UnicodeEncodeError on Windows.
        with open(os.path.join(out, "jobs.tsv"), "w", newline="\n", encoding="utf-8") as m:
            m.write("key\tstage\tgroup\tuses\tfirst_id\n")
            for key in sorted(blocks):
                kind, code, ctrl, sid, uses, group = blocks[key]
                for name, blob in ((f"code_{key}.bin", code), (f"ctrl_{key}.bin", ctrl)):
                    path = os.path.join(out, name)
                    if not os.path.exists(path):
                        with open(path, "wb") as f:
                            f.write(blob)
                m.write(f"{key}\t{kind}\t{group}\t{uses}\t{sid}\n")
        print(f"wrote {len(blocks)} jobs to {out}")


if __name__ == "__main__":
    main()
