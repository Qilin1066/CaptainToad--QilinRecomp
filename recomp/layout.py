"""Guest address layout of the loaded modules, computed from their sizes.

Guest addresses equal host addresses, and the lifter writes absolute addresses into the generated C, so the
generator and the runtime must agree on every module base. This is the single place that decides them: the generator
calls layout() and writes the result into generated/<version>/layout.h and layout.json, which the runtime and the
build read.

Modules are placed in Horizon's load order (rtld is dropped; the host links the modules):
main, subsdk0..9, sdk. Each base is aligned to 2 MiB. Everything must stay below 2^39, the limit of the addresses
IPC buffers can encode.
"""
import json
from pathlib import Path

from nso import Nso

FIRST_BASE = 0x7000000000
ALIGN = 0x200000
ADDRESS_LIMIT = 1 << 39
ORDER = ['main'] + [f'subsdk{i}' for i in range(10)] + ['sdk']

# A game that parses its RomFS image at a fixed address baked into its code needs the image mapped there before it
# boots, with the modules that follow above the image's end. Captain Toad: Treasure Tracker reads its RomFS through
# nn::fs::MountRom, so no version has a fixed address (0: nothing reserved).
ROMFS_BASES = {
    'v196608': 0,            # 1.3.0 update (NX64 main)
}
ROMFS_BASE = 0


def base_of(version='v196608'):
    """The fixed RomFS address of a game version tag, 0 when the game has none."""
    try:
        return ROMFS_BASES[version]
    except KeyError:
        raise ValueError(f'unknown game version {version}; add it to recomp/layout.py') from None


def romfs_size(exefs):
    """Size of the extracted RomFS image, or 0 when it is not there (generator-only runs).

    The image lives at <exefs>/../romfs/romfs.bin next to the extracted ExeFS."""
    romfs = Path(exefs) / '..' / 'romfs' / 'romfs.bin'
    return romfs.stat().st_size if romfs.exists() else 0


def align_up(v, a=ALIGN):
    return (v + a - 1) & ~(a - 1)


def layout(exefs, version='v196608'):
    """[(name, base, size)] for the modules present in the ExeFS directory, in load order.

    The RomFS region (base_of(version)..+size) is reserved between main and the modules that follow it."""
    exefs = Path(exefs)
    romfs_base = base_of(version)
    out, base = [], FIRST_BASE
    for name in ORDER:
        path = exefs / name
        if not path.exists():
            continue
        size = Nso(str(path)).size
        out.append((name, base, size))
        base = align_up(base + size)
        if name == 'main' and romfs_base:
            base = max(base, align_up(romfs_base + romfs_size(exefs)))
    if base > ADDRESS_LIMIT:
        raise ValueError(f'modules end at {base:#x}, above 2^39')
    return out


def write(mods, outdir, romfs_size=0, romfs_base=ROMFS_BASE):
    """layout.json for Python tools and layout.h for the runtime."""
    outdir = Path(outdir)
    outdir.mkdir(parents=True, exist_ok=True)
    (outdir / 'layout.json').write_text(json.dumps(
        [{'name': n, 'base': f'{b:#x}', 'size': f'{s:#x}'} for n, b, s in mods], indent=1) + '\n')
    lines = ['// Module layout chosen by recomp/layout.py. Generated; do not edit.', '#pragma once', '']
    lines.append(f'#define ROMFS_BASE {romfs_base:#x}ull')
    lines.append(f'#define ROMFS_SIZE {romfs_size:#x}ull')
    lines.append('')
    for n, b, s in mods:
        lines.append(f'#define MOD_{n.upper()}_BASE {b:#x}ull')
        lines.append(f'#define MOD_{n.upper()}_SIZE {s:#x}ull')
    lines += ['', f'#define MOD_COUNT {len(mods)}',
              '#define MOD_LIST(X) ' + ' '.join(f'X({n}, {n.upper()})' for n, _, _ in mods), '']
    (outdir / 'layout.h').write_text('\n'.join(lines))


def read(outdir):
    """[(name, base, size)] from a layout.json written by write()."""
    data = json.loads((Path(outdir) / 'layout.json').read_text())
    return [(m['name'], int(m['base'], 16), int(m['size'], 16)) for m in data]
