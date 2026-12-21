"""Module overview and instruction histogram.

Usage: python -m recomp.stats <nso> [out.txt]
"""
import argparse
import collections
import re
import sys
from pathlib import Path


VECTOR_OPERAND = re.compile(r"\bv\d+\.(?:\d+[bhsdq]\b|[bhsd]\[)")


def instruction_counts(instructions, start, size):
    hist = collections.Counter()
    invalid = 0
    previous_end = start
    for address, length, mnem, ops in instructions:
        invalid += (max(0, address - previous_end) + 3) // 4
        previous_end = address + length
        if mnem == ".byte":
            invalid += (length + 3) // 4
            continue
        if VECTOR_OPERAND.search(ops):
            mnem += ".v"
        hist[mnem] += 1
    invalid += (max(0, start + size - previous_end) + 3) // 4
    return hist, invalid


def main():
    parser = argparse.ArgumentParser(description="Summarize an NSO module and its instruction forms.")
    parser.add_argument("module", type=Path)
    parser.add_argument("output", type=Path, nargs="?")
    args = parser.parse_args()
    try:
        if args.output and args.module.resolve() == args.output.resolve():
            parser.error("the report must be separate from the input module")
        import capstone
        from . import files, nso

        m = nso.load(args.module)
        imports = sum(s.imported and bool(s.name) for s in m.symbols)
        exports = sum(not s.imported and bool(s.name) for s in m.symbols)
        kinds = collections.Counter(r.type for r in m.relocs)
        report = [
            f"text 0x{m.text[0]:x}+0x{m.text[1]:x}  ro 0x{m.ro[0]:x}+0x{m.ro[1]:x}  "
            f"data 0x{m.data[0]:x}+0x{m.data[1]:x}  bss 0x{m.bss[0]:x}+0x{m.bss[1]:x}",
            f"symbols {len(m.symbols)}: imported {imports}, defined {exports}",
            f"relocs {dict(sorted(kinds.items()))}",
            f"init_array {len(m.init_array)}  fini_array {len(m.fini_array)}  eh_frame_hdr 0x{m.eh_frame_hdr[0]:x}",
            f"plt/got imports {len(nso.plt_imports(m))}",
        ]
        cs = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
        cs.skipdata = True
        start, size = m.text
        code = bytes(m.image[start:start + size])
        hist, invalid = instruction_counts(cs.disasm_lite(code, start), start, size)
        report.append(f"instructions {sum(hist.values())}, undecodable words {invalid}, distinct mnemonics {len(hist)}")
        report.extend(f"{n:9} {mnem}" for mnem, n in sorted(hist.items(), key=lambda pair: (-pair[1], pair[0])))
        output = "\n".join(report) + "\n"
        if args.output:
            files.write_if_changed(args.output, output, with_marker=False)
        else:
            sys.stdout.write(output)
    except (ImportError, OSError, ValueError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
