#!/usr/bin/env python3
"""Collect the game's textures (BNTX, inside SARC / Yaz0 / BFRES) for the local-only texture check.

Usage: python tools/gpu/game_textures.py <romfs> <out dir> [--limit-mb N]

Writes <out>/textures.tsv (one line per texture: its parameters, and where its data is in textures.bin when it was
written) and <out>/textures.bin (the block-linear data as the game ships it, up to --limit-mb, default 1024). The
output is game data: it must be outside the repository. runtime/gpu's toad_gpu_game_check reads it (TOAD_TEXTURES).

BNTX layout (little endian, offsets from the BNTX start): +0x20 "NX  ", u32 count, u64 -> u64[count] -> BRTI.
BRTI: +0x10 u8 flags, u8 dim, u16 tile mode (0 block linear), u16 swizzle, u16 levels, u16 samples, +0x1c u32 format
(nn::gfx channel format << 8 | type), +0x24 s32 width, height, depth, array length, +0x34 u32 layout (bits 0..2:
log2 of the block height in GOBs), +0x50 u32 image size, +0x5c u8 image dimension, +0x60 u64 -> name,
+0x70 u64 -> u64[levels] mip offsets.

Adapted from bntx.py (MIT; see THIRD-PARTY-NOTICES.md).
"""
import argparse
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import shader_archives as sa  # noqa: E402  (Yaz0, SARC, file walking)

# nn::gfx channel format: block width, block height, bytes per block.
CHANNEL = {
    0x02: (1, 1, 1), 0x03: (1, 1, 2), 0x04: (1, 1, 2), 0x05: (1, 1, 2), 0x06: (1, 1, 2), 0x07: (1, 1, 2),
    0x08: (1, 1, 2), 0x09: (1, 1, 2), 0x0A: (1, 1, 2), 0x0B: (1, 1, 4), 0x0C: (1, 1, 4), 0x0D: (1, 1, 4),
    0x0E: (1, 1, 4), 0x0F: (1, 1, 4), 0x10: (1, 1, 4), 0x11: (1, 1, 4), 0x12: (1, 1, 4), 0x13: (1, 1, 4),
    0x14: (1, 1, 4), 0x15: (1, 1, 8), 0x16: (1, 1, 8), 0x17: (1, 1, 8), 0x18: (1, 1, 12), 0x19: (1, 1, 16),
    0x1A: (4, 4, 8), 0x1B: (4, 4, 16), 0x1C: (4, 4, 16), 0x1D: (4, 4, 8), 0x1E: (4, 4, 16), 0x1F: (4, 4, 16),
    0x20: (4, 4, 16), 0x2D: (4, 4, 16), 0x2E: (5, 4, 16), 0x2F: (5, 5, 16), 0x30: (6, 5, 16), 0x31: (6, 6, 16),
    0x32: (8, 5, 16), 0x33: (8, 6, 16), 0x34: (8, 8, 16), 0x35: (10, 5, 16), 0x36: (10, 6, 16), 0x37: (10, 8, 16),
    0x38: (10, 10, 16), 0x39: (12, 10, 16), 0x3A: (12, 12, 16), 0x3B: (1, 1, 2),
}
COLUMNS = ("id", "data_offset", "data_size", "channel", "type", "block_w", "block_h", "bpb", "width", "height",
           "depth", "layers", "levels", "bh_log2", "dim", "tile", "image_size", "mips", "where")


def u32(d, o):
    return struct.unpack_from("<I", d, o)[0]


def u64(d, o):
    return struct.unpack_from("<Q", d, o)[0]


def name_at(d, o):
    n = struct.unpack_from("<H", d, o)[0]
    return bytes(d[o + 2:o + 2 + n]).decode("utf-8", "replace")


def textures(d, base):
    if bytes(d[base + 0x20:base + 0x24]) != b"NX  ":
        return
    count, infos = u32(d, base + 0x24), base + u64(d, base + 0x28)
    for k in range(count):
        info = base + u64(d, infos + 8 * k)
        if bytes(d[info:info + 4]) != b"BRTI":
            return
        tile, _, levels, _ = struct.unpack_from("<HHHH", d, info + 0x12)
        fmt = u32(d, info + 0x1C)
        width, height, depth, layers = struct.unpack_from("<iiii", d, info + 0x24)
        mips = base + u64(d, info + 0x70)
        offsets = [base + u64(d, mips + 8 * j) for j in range(levels)]
        yield dict(channel=fmt >> 8, type=fmt & 0xFF, width=width, height=height, depth=max(1, depth),
                   layers=max(1, layers), levels=levels, bh_log2=u32(d, info + 0x34) & 7, dim=d[info + 0x5C],
                   tile=tile, image_size=u32(d, info + 0x50), start=offsets[0],
                   mips=[o - offsets[0] for o in offsets], name=name_at(d, base + u64(d, info + 0x60)))


def scan(d, base, size, where):
    if bytes(d[base:base + 4]) == b"SARC":
        try:
            members = sa.sarc_files(d, base, size)
        except (struct.error, ValueError) as e:  # a damaged archive: said, and the rest still scanned
            print(f"{where}: {e}", file=sys.stderr)
            return
        for name, off, n in members:
            yield from scan(d, off, n, f"{where}/{name}")
        return
    view = bytes(d[base:base + size])
    pos = view.find(b"BNTX\0\0\0\0")
    while pos >= 0:
        try:
            for t in textures(d, base + pos):
                t["where"] = f"{where}@{pos:#x}"
                yield t
        except (struct.error, IndexError, ValueError):
            pass
        pos = view.find(b"BNTX\0\0\0\0", pos + 8)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("romfs")
    ap.add_argument("out")
    ap.add_argument("--limit-mb", type=int, default=1024)
    a = ap.parse_args()
    out = os.path.realpath(a.out)
    if sa.inside_repository(out):
        sys.exit(f"refusing to write game data inside the repository: {out}")
    os.makedirs(out, exist_ok=True)
    limit, written, n, seen = a.limit_mb << 20, 0, 0, set()
    with open(os.path.join(out, "textures.bin"), "wb") as blob, \
            open(os.path.join(out, "textures.tsv"), "w", newline="\n", encoding="utf-8") as tsv:
        tsv.write("\t".join(COLUMNS) + "\n")
        for dirpath, _, files in os.walk(a.romfs):
            for f in sorted(files):
                path = os.path.join(dirpath, f)
                rel = os.path.relpath(path, a.romfs).replace(os.sep, "/")
                try:
                    d = sa.read_file(path)
                except (struct.error, IndexError, ValueError, OSError):
                    continue
                if b"BNTX" not in d:
                    continue
                for t in scan(d, 0, len(d), rel):
                    shape = CHANNEL.get(t["channel"])
                    if not shape:
                        continue
                    data = bytes(d[t["start"]:t["start"] + t["image_size"]])
                    key = hash(data)
                    at, size = -1, 0
                    if key not in seen and written + len(data) <= limit and len(data) == t["image_size"]:
                        seen.add(key)
                        at, size = blob.tell(), len(data)
                        blob.write(data)
                        written += size
                    row = (n, at, size, t["channel"], t["type"], *shape, t["width"], t["height"], t["depth"],
                           t["layers"], t["levels"], t["bh_log2"], t["dim"], t["tile"], t["image_size"],
                           ",".join(map(str, t["mips"])), f"{t['where']}:{t['name']}")
                    tsv.write("\t".join(map(str, row)) + "\n")
                    n += 1
    print(f"{n} textures, {written >> 20} MiB of data written to {out}")


if __name__ == "__main__":
    main()
