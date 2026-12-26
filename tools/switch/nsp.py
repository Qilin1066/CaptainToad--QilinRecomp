#!/usr/bin/env python3
"""Read the player's own Nintendo Switch dumps, NSP or cartridge image (XCI): PFS0, HFS0, NCA (header XTS, key area,
title keys, AES-CTR, BKTR patches), ExeFS and RomFS.

Written from public format documentation (switchbrew: NCA, PFS0, RomFS, Ticket pages).
Keys are never stored, printed or written: they are read from the files the player
names (prod.keys, title.keys) each time this runs, and live only in this process.

Usage:
  nsp.py --keys prod.keys [--title-keys title.keys] list    GAME.nsp
  nsp.py --keys ... exefs  GAME.nsp OUTDIR             # program NCA's ExeFS (NSOs, main.npdm)
  nsp.py --keys ... romfs  GAME.nsp OUTDIR [--base BASE.nsp] [--only PREFIX ...]
                                                       # RomFS files (an update's RomFS needs the
                                                       # base game: BKTR patch over base RomFS)
  nsp.py --keys ... romfs-list GAME.nsp [--base BASE.nsp]
"""
from __future__ import annotations

import argparse
import hashlib
import os
import struct
import sys
from bisect import bisect_right
from dataclasses import dataclass, field

try:
    from Crypto.Cipher import AES
except ImportError:  # pragma: no cover
    sys.exit("nsp.py needs pycryptodome: python -m pip install pycryptodome")

MEDIA = 0x200
CHUNK = 8 << 20

# The version this port is built from: Captain Toad: Treasure Tracker's 1.3.0 update.
GAME_TITLE = 0x01009BF0072D4000
GAME_VERSION = 196608  # 1.3.0


class UserError(Exception):
    """A problem with the player's files or keys: printed as one line, without a traceback."""


# ---------------------------------------------------------------------------------------------
# Keys
# ---------------------------------------------------------------------------------------------
class Keys:
    def __init__(self, prod_path: str, title_path: str | None):
        self._k: dict[str, bytes] = {}
        self._title: dict[bytes, bytes] = {}
        if not os.path.isfile(prod_path):
            raise UserError(f"no keys file at {prod_path}: give --keys the path of your console's prod.keys")
        if title_path and not os.path.isfile(title_path):
            raise UserError(f"no title keys file at {title_path}: give --title-keys the path of your title.keys, "
                            "or leave it out to use the NSP's ticket")
        for name, value in self._read_kv(prod_path):
            self._k[name] = value
        if title_path and os.path.exists(title_path):
            for name, value in self._read_kv(title_path):
                try:
                    self._title[bytes.fromhex(name)] = value
                except ValueError:
                    pass

    @staticmethod
    def _read_kv(path: str):
        # utf-8-sig: a file saved as Notepad's "UTF-8 with BOM" keeps its first key.
        with open(path, "r", encoding="utf-8-sig", errors="replace") as f:
            for line in f:
                line = line.split("#", 1)[0].strip()
                if "=" not in line:
                    continue
                name, value = (s.strip() for s in line.split("=", 1))
                try:
                    yield name.lower(), bytes.fromhex(value)
                except ValueError:
                    continue

    def get(self, name: str) -> bytes:
        if name not in self._k:
            raise UserError(f"your prod.keys has no {name}: dump the keys again from your console "
                            "(a newer firmware's keys read older games too)")
        return self._k[name]

    def title_key(self, rights_id: bytes) -> bytes | None:
        return self._title.get(rights_id)


# ---------------------------------------------------------------------------------------------
# Crypto helpers
# ---------------------------------------------------------------------------------------------
def _gf_mul_x(t: bytearray) -> None:
    carry = 0
    for i in range(16):
        b = t[i]
        t[i] = ((b << 1) | carry) & 0xFF
        carry = b >> 7
    if carry:
        t[0] ^= 0x87


def xts_decrypt_nintendo(key32: bytes, data: bytes, first_sector: int, sector_size: int = 0x200) -> bytes:
    """AES-128-XTS as the NCA header uses it: the tweak is the sector number, big-endian."""
    k1 = AES.new(key32[:16], AES.MODE_ECB)
    k2 = AES.new(key32[16:32], AES.MODE_ECB)
    out = bytearray()
    for s in range(len(data) // sector_size):
        t = bytearray(k2.encrypt((first_sector + s).to_bytes(16, "big")))
        sector = data[s * sector_size:(s + 1) * sector_size]
        tweaks = bytearray()
        for _ in range(sector_size // 16):
            tweaks += t
            _gf_mul_x(t)
        x = bytes(a ^ b for a, b in zip(sector, tweaks))
        y = k1.decrypt(x)
        out += bytes(a ^ b for a, b in zip(y, tweaks))
    return bytes(out)


def ctr_crypt(key: bytes, upper8: bytes, abs_offset: int, data: bytes) -> bytes:
    """AES-CTR with the counter = upper 8 bytes || (absolute NCA offset >> 4)."""
    assert abs_offset % 16 == 0
    iv = upper8 + (abs_offset >> 4).to_bytes(8, "big")
    return AES.new(key, AES.MODE_CTR, nonce=b"", initial_value=iv).decrypt(data)


# ---------------------------------------------------------------------------------------------
# PFS0
# ---------------------------------------------------------------------------------------------
@dataclass
class PfsEntry:
    name: str
    offset: int  # absolute within the PFS0's container
    size: int


def parse_pfs0(read, base: int = 0, magic: bytes = b"PFS0", entry_size: int = 0x18) -> list[PfsEntry]:
    hdr = read(base, 0x10)
    if hdr[:4] != magic:
        raise ValueError(f"not a {magic.decode()}")
    count, strsize = struct.unpack_from("<II", hdr, 4)
    table = read(base + 0x10, count * entry_size + strsize)
    strings = table[count * entry_size:]
    data_start = base + 0x10 + count * entry_size + strsize
    out = []
    for i in range(count):
        off, size, name_off = struct.unpack_from("<QQI", table, i * entry_size)
        end = strings.index(b"\0", name_off)
        out.append(PfsEntry(strings[name_off:end].decode("utf-8"), data_start + off, size))
    return out


def container_entries(read) -> list[PfsEntry]:
    """An NSP's files, or those of a game card image's (XCI's) secure partition, where its NCAs are: partitions are
    HFS0, a PFS0 with 0x40-byte entries. The image may begin with the card's 0x1000-byte key area."""
    for start in (0, 0x1000):
        head = read(start + 0x100, 0x40)
        if len(head) == 0x40 and head[:4] == b"HEAD":
            root = start + struct.unpack_from("<Q", head, 0x30)[0]
            for p in parse_pfs0(read, root, b"HFS0", 0x40):
                if p.name == "secure":
                    return parse_pfs0(read, p.offset, b"HFS0", 0x40)
            raise ValueError("a cartridge image without its secure partition")
    return parse_pfs0(read)


_WINDOWS_DEVICES = {"con", "prn", "aux", "nul", *(f"com{i}" for i in range(10)), *(f"lpt{i}" for i in range(10))}


def safe_name(name: str) -> str:
    """A PFS0 or RomFS entry name as one path component, or ValueError: a damaged or crafted container must not
    write outside the output folder (.., a separator, a drive, an absolute path, an NTFS stream, a device)."""
    if (not name or name in (".", "..") or any(ch in name for ch in '/\\:\0<>"|?*') or
            any(ord(ch) < 32 for ch in name) or name[-1] in ". " or name.split(".")[0].lower() in _WINDOWS_DEVICES):
        raise ValueError(f"an entry name that isn't a plain file name ({name!r})")
    return name


def safe_join(out: str, rel: str) -> str:
    """out/rel with every component of rel checked (safe_name), and the result still inside out."""
    parts = [safe_name(p) for p in rel.split("/") if p != ""]
    if not parts:
        raise ValueError("an empty entry path")
    dest = os.path.join(out, *parts)
    root = os.path.abspath(out)
    if os.path.commonpath([root, os.path.abspath(dest)]) != root:
        raise ValueError(f"an entry path outside the output folder ({rel!r})")
    return dest


# ---------------------------------------------------------------------------------------------
# NCA
# ---------------------------------------------------------------------------------------------
CONTENT_TYPES = {0: "Program", 1: "Meta", 2: "Control", 3: "Manual", 4: "Data", 5: "PublicData"}


@dataclass
class Section:
    index: int
    start: int  # absolute offset in the NCA
    end: int
    fs_type: int  # 0 RomFS, 1 PFS0
    hash_type: int
    enc_type: int  # 1 none, 2 XTS, 3 CTR, 4 BKTR
    header: bytes
    upper_iv: bytes = b""

    @property
    def size(self) -> int:
        return self.end - self.start


@dataclass
class Nca:
    f: object
    base: int  # offset of the NCA inside the NSP file
    size: int
    header: bytes
    content_type: int
    title_id: int
    keygen: int
    rights_id: bytes
    key_fn: object  # derives the content key on first use (listing needs only the header key)
    sections: list[Section] = field(default_factory=list)
    _key: bytes | None = None

    @property
    def key(self) -> bytes:
        if self._key is None:
            self._key = self.key_fn()
        return self._key

    def raw(self, off: int, size: int) -> bytes:
        # Inside this NCA only (not on into the next one in the NSP), and every byte asked for: a cut-short NSP
        # must not be written out as truncated files.
        if off < 0 or size < 0 or off + size > self.size:
            raise UserError(f"a read past the end of an NCA ({off:#x}+{size:#x} of {self.size:#x}): the NSP is "
                            "incomplete or damaged; copy or dump it again")
        self.f.seek(self.base + off)
        data = self.f.read(size)
        if len(data) != size:
            raise UserError("an NCA in the NSP ends early: the NSP is incomplete (a copy or download cut short); "
                            "copy or dump it again")
        return data

    def read_plain(self, sec: Section, off: int, size: int) -> bytes:
        """Decrypt `size` bytes at section-relative `off` (normal CTR / none)."""
        if sec.enc_type == 1:
            return self.raw(sec.start + off, size)
        a = (sec.start + off) & ~15
        pre = sec.start + off - a
        n = (pre + size + 15) & ~15
        data = self.raw(a, n)
        return ctr_crypt(self.key, sec.upper_iv, a, data)[pre:pre + size]


def open_nca(f, base: int, size: int, keys: Keys, tik_key: dict[bytes, bytes]) -> Nca:
    f.seek(base)
    enc = f.read(0xC00)
    if len(enc) < 0xC00 or size < 0xC00:
        raise UserError("an NCA in the NSP ends early: the NSP is incomplete (a copy or download cut short); "
                        "copy or dump it again")
    hdr = xts_decrypt_nintendo(keys.get("header_key"), enc, 0)
    if hdr[0x200:0x204] not in (b"NCA3",):
        raise UserError("an NCA header doesn't decrypt: the header_key in your prod.keys isn't right "
                        "(keys from another console or a damaged keys file), or the NSP is damaged")
    content_type = hdr[0x205]
    keygen = max(hdr[0x206], hdr[0x220])
    mk = keygen - 1 if keygen > 0 else 0
    title_id = struct.unpack_from("<Q", hdr, 0x210)[0]
    rights_id = hdr[0x230:0x240]

    def content_key() -> bytes:
        if any(rights_id):
            enc_tk = keys.title_key(rights_id) or tik_key.get(rights_id)
            if enc_tk is None:
                raise UserError(f"no title key for rights ID {rights_id.hex()}: this NSP has no ticket, so give "
                                "--title-keys with your title.keys")
            return AES.new(keys.get(f"titlekek_{mk:02x}"), AES.MODE_ECB).decrypt(enc_tk)
        kaek_index = hdr[0x207]
        if kaek_index > 2:
            raise UserError("an NCA header names an unknown key area key: the NSP is damaged")
        kaek_name = ["key_area_key_application", "key_area_key_ocean", "key_area_key_system"][kaek_index]
        kaek = keys.get(f"{kaek_name}_{mk:02x}")
        area = AES.new(kaek, AES.MODE_ECB).decrypt(hdr[0x300:0x340])
        return area[0x20:0x30]  # AES-CTR key

    nca = Nca(f, base, size, hdr, content_type, title_id, keygen, rights_id, content_key)
    for i in range(4):
        st, en = struct.unpack_from("<II", hdr, 0x240 + i * 0x10)
        if st == 0 and en == 0:
            continue
        if st > en or en * MEDIA > size:
            raise UserError(f"an NCA section runs past the NCA's end ({en * MEDIA:#x} of {size:#x}): the NSP is "
                            "incomplete or damaged")
        fsh = hdr[0x400 + i * 0x200:0x600 + i * 0x200]
        sec = Section(i, st * MEDIA, en * MEDIA, fsh[2], fsh[3], fsh[4], fsh)
        sec.upper_iv = fsh[0x140:0x148][::-1]
        nca.sections.append(sec)
    return nca


def pfs0_region(sec: Section) -> tuple[int, int]:
    # Hierarchical SHA-256: hash table then the PFS0 (layer regions at hash data + 0x28).
    off, size = struct.unpack_from("<QQ", sec.header, 0x8 + 0x38)
    return off, size


def romfs_region(sec: Section) -> tuple[int, int]:
    ivfc = 0x8
    if sec.header[ivfc:ivfc + 4] != b"IVFC":
        raise ValueError("RomFS section without IVFC")
    level = ivfc + 0x10 + 5 * 0x18
    off, size = struct.unpack_from("<QQ", sec.header, level)
    return off, size


# ---------------------------------------------------------------------------------------------
# BKTR: an update's RomFS is a patch over the base game's RomFS section.
# ---------------------------------------------------------------------------------------------
class BktrStorage:
    BUCKET = 0x4000

    def __init__(self, patch: Nca, psec: Section, base: Nca | None, bsec: Section | None):
        self.patch, self.psec, self.base, self.bsec = patch, psec, base, bsec
        h = psec.header
        r_off, r_size = struct.unpack_from("<QQ", h, 0x100)
        s_off, s_size = struct.unpack_from("<QQ", h, 0x120)
        if h[0x110:0x114] != b"BKTR" or h[0x130:0x134] != b"BKTR":
            raise ValueError("update RomFS without BKTR headers")
        self.reloc = self._read_tree(patch.read_plain(psec, r_off, r_size), 0x14,
                                     lambda b, o: struct.unpack_from("<QQI", b, o))
        sub = self._read_tree(patch.read_plain(psec, s_off, s_size), 0x10,
                              lambda b, o: struct.unpack_from("<QII", b, o))
        self.sub_starts = [e[0] for e in sub]
        self.sub_ctr = [e[2] for e in sub]
        self.sub_end = r_off  # the tables follow the patch data
        self.reloc_starts = [e[0] for e in self.reloc]
        for name, starts in (("relocation", self.reloc_starts), ("subsection", self.sub_starts)):
            if not starts or starts[0] != 0 or any(b < a for a, b in zip(starts, starts[1:])):
                raise ValueError(f"the update's {name} table is empty, unsorted or doesn't start at 0")

    def _read_tree(self, blob: bytes, entry_size: int, unpack):
        n_buckets = struct.unpack_from("<I", blob, 4)[0]
        if self.BUCKET * (n_buckets + 1) > len(blob):
            raise ValueError(f"a BKTR table names {n_buckets} buckets but holds {len(blob) // self.BUCKET - 1}")
        entries = []
        for b in range(n_buckets):
            bo = self.BUCKET * (b + 1)
            count = struct.unpack_from("<I", blob, bo + 4)[0]
            for i in range(count):
                entries.append(unpack(blob, bo + 0x10 + i * entry_size))
        return entries

    def _patch_read(self, poff: int, size: int) -> bytes:
        out = bytearray()
        while size > 0:
            i = bisect_right(self.sub_starts, poff) - 1
            nxt = self.sub_starts[i + 1] if i + 1 < len(self.sub_starts) else self.sub_end
            if i < 0 or nxt <= poff:
                raise ValueError("an update read outside its patch data")
            n = min(size, nxt - poff)
            a = (self.psec.start + poff) & ~15
            pre = self.psec.start + poff - a
            raw = self.patch.raw(a, (pre + n + 15) & ~15)
            upper = self.psec.upper_iv[:4] + self.sub_ctr[i].to_bytes(4, "big")
            out += ctr_crypt(self.patch.key, upper, a, raw)[pre:pre + n]
            poff += n
            size -= n
        return bytes(out)

    def read(self, off: int, size: int) -> bytes:
        out = bytearray()
        while size > 0:
            i = bisect_right(self.reloc_starts, off) - 1
            if i < 0:
                raise ValueError("an update read before its first relocation")
            v, p, is_patch = self.reloc[i]
            nxt = self.reloc_starts[i + 1] if i + 1 < len(self.reloc_starts) else off + size
            n = min(size, nxt - off)
            src = p + (off - v)
            if is_patch:
                out += self._patch_read(src, n)
            else:
                if self.base is None:
                    raise UserError("this RomFS is an update's patch over the game's: give --base with the game's NSP")
                out += self.base.read_plain(self.bsec, src, n)
            off += n
            size -= n
        return bytes(out)


# ---------------------------------------------------------------------------------------------
# RomFS
# ---------------------------------------------------------------------------------------------
class RomFs:
    def __init__(self, read):
        self.read = read
        h = read(0, 0x50)
        (hsize, dh_off, dh_size, dm_off, dm_size, fh_off, fh_size, fm_off, fm_size,
         self.data_off) = struct.unpack_from("<10Q", h, 0)
        if hsize != 0x50:
            raise ValueError("not a RomFS")
        self.dirs = read(dm_off, dm_size)
        self.files = read(fm_off, fm_size)

    def walk(self):
        """Yields (path, data offset within the RomFS, size). A damaged table (an entry seen twice, a name past the
        table's end) is a ValueError, not an endless walk."""
        stack = [(0, "")]
        seen_dirs, seen_files = {0}, set()
        while stack:
            d, path = stack.pop()
            _parent, _sib, child, file_, _h, nlen = struct.unpack_from("<6I", self.dirs, d)
            f = file_
            while f != 0xFFFFFFFF:
                if f in seen_files:
                    raise ValueError("a RomFS file list that loops")
                seen_files.add(f)
                _p, sib, doff, dsize, _hh, fnlen = struct.unpack_from("<IIQQII", self.files, f)
                if f + 0x20 + fnlen > len(self.files):
                    raise ValueError("a RomFS file name past the table's end")
                name = self.files[f + 0x20:f + 0x20 + fnlen].decode("utf-8")
                yield f"{path}/{safe_name(name)}", self.data_off + doff, dsize
                f = sib
            c = child
            while c != 0xFFFFFFFF:
                if c in seen_dirs:
                    raise ValueError("a RomFS folder list that loops")
                seen_dirs.add(c)
                _p, sib, _c, _f, _h, cnlen = struct.unpack_from("<6I", self.dirs, c)
                if c + 0x18 + cnlen > len(self.dirs):
                    raise ValueError("a RomFS folder name past the table's end")
                name = self.dirs[c + 0x18:c + 0x18 + cnlen].decode("utf-8")
                stack.append((c, f"{path}/{safe_name(name)}"))
                c = sib


# ---------------------------------------------------------------------------------------------
# NSP
# ---------------------------------------------------------------------------------------------
def content_records(cnmt: bytes) -> list[tuple[bytes, int]]:
    """The (SHA-256, size) of each content a content meta names."""
    extended, count = struct.unpack_from("<HH", cnmt, 0xE)
    out = []
    for i in range(count):
        at = 0x20 + extended + i * 0x38
        if at + 0x38 > len(cnmt):
            raise ValueError("a content meta that ends early")
        size = int.from_bytes(cnmt[at + 0x30:at + 0x36], "little")
        if any(cnmt[at:at + 0x20]):
            out.append((cnmt[at:at + 0x20], size))
    return out


class Nsp:
    def __init__(self, path: str, keys: Keys):
        self.path = path
        self.f = open(path, "rb")

        def read(o, n):
            self.f.seek(o)
            return self.f.read(n)

        self.entries = container_entries(read)
        tik_keys: dict[bytes, bytes] = {}
        for e in self.entries:
            if e.name.endswith(".tik"):
                t = read(e.offset, e.size)
                # The body follows the signature, whose size its type gives (RSA-4096, RSA-2048, ECDSA), as
                # switch_fs.cpp's parse_ticket. Only a common ticket's title key is the key itself: a personalized
                # one's is encrypted for one console and would decrypt nothing.
                sig = struct.unpack_from("<I", t, 0)[0] if len(t) >= 4 else 0
                body = {0x10000: 0x240, 0x10003: 0x240, 0x10001: 0x140, 0x10004: 0x140,
                        0x10002: 0x80, 0x10005: 0x80}.get(sig)
                if body is None or len(t) < body + 0x170 or t[body + 0x141] != 0:
                    continue
                tik_keys[t[body + 0x160:body + 0x170]] = t[body + 0x40:body + 0x50]
        self.ncas: list[tuple[str, Nca]] = []
        for e in self.entries:
            if e.name.endswith(".nca"):
                self.ncas.append((e.name, open_nca(self.f, e.offset, e.size, keys, tik_keys)))

    def program(self) -> Nca:
        for _, n in self.ncas:
            if n.content_type == 0:
                return n
        raise UserError(f"{self.path} holds no program: an add-on content NSP? Give the game's or the update's NSP")

    def meta(self) -> tuple[int, int, int] | None:
        """The content meta's (type, title ID, version): type 0x80 a game, 0x81 an update, 0x82 add-on content."""
        for _, n in self.ncas:
            if n.content_type != 1:
                continue
            sec = next((s for s in n.sections if s.fs_type == 1), None)
            if sec is None:
                continue
            po, _ = pfs0_region(sec)
            rd = lambda o, k, n=n, sec=sec: n.read_plain(sec, o, k)  # noqa: E731
            for e in parse_pfs0(rd, po):
                if e.name.endswith(".cnmt"):
                    title, version, kind = struct.unpack_from("<QIB", rd(e.offset, 13))
                    return kind, title, version
        return None

    def intact(self, nca: Nca) -> bool | None:
        """Whether the NCA is, byte for byte, what the NSP's content meta says of one of its contents (reads all of
        it). None where the meta says nothing of a file of that size."""
        sums = set()
        for _, n in self.ncas:
            sec = next((s for s in n.sections if s.fs_type == 1), None) if n.content_type == 1 else None
            if sec is None:
                continue
            po, _ = pfs0_region(sec)
            rd = lambda o, k, n=n, sec=sec: n.read_plain(sec, o, k)  # noqa: E731
            for e in parse_pfs0(rd, po):
                if e.name.endswith(".cnmt"):
                    sums |= {h for h, size in content_records(rd(e.offset, e.size)) if size == nca.size}
        if not sums:
            return None
        total = hashlib.sha256()
        for at in range(0, nca.size, CHUNK):
            total.update(nca.raw(at, min(CHUNK, nca.size - at)))
        return total.digest() in sums

    def data_ncas(self) -> list[Nca]:
        return [n for _, n in self.ncas if n.content_type in (4, 5)]


META_KINDS = {0x80: "game", 0x81: "update", 0x82: "add-on content"}


def describe(nsp: Nsp) -> str:
    m = nsp.meta()
    if m is None:
        return "no content meta"
    kind, title, version = m
    return f"{META_KINDS.get(kind, hex(kind))} {title:016X} version {version}"


def check_game_version(nsp: Nsp) -> None:
    """A warning when the NSP isn't the 1.3.0 update this port is built from (other titles: nothing said)."""
    m = nsp.meta()
    if m is None or (m[1] & ~0xFFF) != GAME_TITLE or m[0] == 0x82:
        return
    kind, _title, version = m
    if kind != 0x81 or version != GAME_VERSION:
        print(f"warning: {os.path.basename(nsp.path)} is the {describe(nsp)}, not the 1.3.0 update "
              f"(version {GAME_VERSION}) this port is built from: its exefs is the base game's 32-bit code, "
              "and its RomFS isn't the one the game runs with", file=sys.stderr)


def check_intact(nsp: Nsp, nca: Nca) -> None:
    """A warning, no more: tools that repack a dump change its headers."""
    if nsp.intact(nca) is False:
        print(f"warning: {os.path.basename(nsp.path)} isn't as its own record says: it was changed after it was dumped, "
              "or it is damaged. If the game stops or a course doesn't load, dump it again", file=sys.stderr)


def romfs_reader(nca: Nca, base_nsp: Nsp | None):
    sec = next((s for s in nca.sections if s.fs_type == 0), None)
    if sec is None:
        raise ValueError("NCA has no RomFS section")
    off, _size = romfs_region(sec)
    if sec.enc_type == 4:
        bnca = bsec = None
        if base_nsp is not None:
            bnca = base_nsp.program()
            bsec = next(s for s in bnca.sections if s.fs_type == 0)
        st = BktrStorage(nca, sec, bnca, bsec)
        return lambda o, n: st.read(off + o, n)
    return lambda o, n: nca.read_plain(sec, off + o, n)


def cmd_list(nsp: Nsp, _args) -> None:
    for name, n in nsp.ncas:
        print(f"{name}  {CONTENT_TYPES.get(n.content_type, n.content_type):10s} title {n.title_id:016X} "
              f"keygen {n.keygen} size {n.size:,} rights {'yes' if any(n.rights_id) else 'no'}")
        for s in n.sections:
            kind = {0: "RomFS", 1: "PFS0"}.get(s.fs_type, str(s.fs_type))
            enc = {1: "none", 2: "XTS", 3: "CTR", 4: "BKTR"}.get(s.enc_type, str(s.enc_type))
            print(f"    section {s.index}: {kind:5s} {enc:4s} {s.size:,} bytes")
            if s.fs_type == 1:
                po, _ = pfs0_region(s)
                try:
                    for e in parse_pfs0(lambda o, k, s=s: n.read_plain(s, o, k), po):
                        print(f"        {e.name:20s} {e.size:,}")
                except ValueError as ex:
                    print(f"        ({ex})")


def _write_stream(out_path: str, read, off: int, size: int) -> None:
    os.makedirs(os.path.dirname(out_path) or ".", exist_ok=True)
    part = out_path + ".part"  # (renamed when whole: a full disk or Ctrl+C leaves no cut-short file under the name)
    try:
        with open(part, "wb") as o:
            done = 0
            while done < size:
                n = min(CHUNK, size - done)
                chunk = read(off + done, n)
                if len(chunk) != n:
                    raise UserError(f"{out_path}: the NSP ends inside this file: it is incomplete; copy or dump it again")
                o.write(chunk)
                done += n
        os.replace(part, out_path)
    except BaseException:
        if os.path.exists(part):
            os.remove(part)
        raise


def _not_decrypting(ex: ValueError) -> UserError:
    return UserError(f"a section doesn't decrypt ({ex}): the key_area_key or titlekek in your prod.keys, or the "
                     "title key, isn't right (keys from another console?), or the NSP is damaged")


def cmd_exefs(nsp: Nsp, args) -> None:
    check_game_version(nsp)
    nca = nsp.program()
    sec = next(s for s in nca.sections if s.fs_type == 1 and s.index == 0)
    po, _ = pfs0_region(sec)
    rd = lambda o, k: nca.read_plain(sec, o, k)  # noqa: E731
    try:
        entries = parse_pfs0(rd, po)
    except ValueError as ex:
        raise _not_decrypting(ex) from None
    for e in entries:
        _write_stream(safe_join(args.out, e.name), rd, e.offset, e.size)
        print(f"{e.name}: {e.size:,}")
    check_intact(nsp, nca)


def _romfs_sources(nsp: Nsp, args):
    base = Nsp(args.base, nsp.keys_ref) if args.base else None
    if base is not None:
        bm, pm = base.meta(), nsp.meta()
        if bm and bm[0] != 0x80:
            raise UserError(f"--base {args.base} is the {describe(base)}: give the game's own NSP (version 0)")
        if bm and pm and pm[0] == 0x81 and (bm[1] & ~0xFFF) != (pm[1] & ~0xFFF):
            raise UserError(f"--base {args.base} is another game ({bm[1]:016X}) than the update ({pm[1]:016X})")
    progs = [n for _, n in nsp.ncas if n.content_type == 0 and any(s.fs_type == 0 for s in n.sections)]
    datas = [n for n in nsp.data_ncas() if any(s.fs_type == 0 for s in n.sections)]
    return [romfs_reader(n, base) for n in (progs or datas)]


def cmd_romfs_list(nsp: Nsp, args) -> None:
    total = 0
    for rd in _romfs_sources(nsp, args):
        for path, _off, size in RomFs(rd).walk():
            print(f"{size:12,}  {path}")
            total += size
    print(f"total {total:,} bytes")


def cmd_romfs(nsp: Nsp, args) -> None:
    check_game_version(nsp)
    for rd in _romfs_sources(nsp, args):
        try:
            fs = RomFs(rd)
        except ValueError as ex:
            raise _not_decrypting(ex) from None
        for path, off, size in fs.walk():
            if args.only and not any(path.lstrip("/").startswith(p.lstrip("/")) for p in args.only):
                continue
            _write_stream(safe_join(args.out, path), rd, off, size)
    for _, n in nsp.ncas:
        if n.content_type in (0, 4, 5) and any(s.fs_type == 0 for s in n.sections):
            check_intact(nsp, n)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--keys", required=True, help="the player's prod.keys")
    ap.add_argument("--title-keys", help="the player's title.keys (else the NSP's ticket)")
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("list"); p.add_argument("nsp")
    p = sub.add_parser("exefs"); p.add_argument("nsp"); p.add_argument("out")
    p = sub.add_parser("romfs"); p.add_argument("nsp"); p.add_argument("out")
    p.add_argument("--base"); p.add_argument("--only", nargs="*")
    p = sub.add_parser("romfs-list"); p.add_argument("nsp"); p.add_argument("--base")
    args = ap.parse_args()
    try:
        keys = Keys(args.keys, args.title_keys)
        for path in (args.nsp, getattr(args, "base", None)):
            if path and not os.path.isfile(path):
                raise UserError(f"no NSP at {path}")
        nsp = Nsp(args.nsp, keys)
        nsp.keys_ref = keys  # type: ignore[attr-defined]
        {"list": cmd_list, "exefs": cmd_exefs, "romfs": cmd_romfs, "romfs-list": cmd_romfs_list}[args.cmd](nsp, args)
    except UserError as ex:
        print(f"nsp.py: {ex}", file=sys.stderr)
        return 1
    except (ValueError, struct.error, IndexError, StopIteration) as ex:
        # A file that isn't an NSP or XCI (an NSZ), or one cut short: one line, not a traceback.
        what = "not an NSP or XCI file (a compressed NSZ or XCZ isn't read)" if str(ex) == "not a PFS0" \
            else f"the file is damaged or incomplete ({ex or type(ex).__name__})"
        print(f"nsp.py: {args.nsp}: {what}", file=sys.stderr)
        return 1
    except OSError as ex:
        print(f"nsp.py: {ex.filename or args.nsp}: {ex.strerror or ex}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
