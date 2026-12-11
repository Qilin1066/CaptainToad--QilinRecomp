#!/usr/bin/env python3
"""Runs `bench <out dir> sample` (tools/bench/bench_main.cpp) to the end, starting it again past a function whose
random inputs broke the harness, and sums up: the spread of the optimised variant's speedups over typical game code.

    python tools/bench/sample.py <bench executable> <out dir> [ms]
"""
import math
import subprocess
import sys


def main():
    exe, out = sys.argv[1], sys.argv[2]
    ms = sys.argv[3] if len(sys.argv) > 3 else "20"
    first, rows, skipped = 0, [], []
    while True:
        p = subprocess.run([exe, out, "sample", ms, str(first)], capture_output=True, text=True)
        last = None
        done = False
        for line in p.stdout.splitlines():
            w = line.split()
            if not w:
                continue
            if w[0] == "S":
                last = int(w[1])
            elif w[0] == "T":
                rows.append((float(w[2]), float(w[3]), " ".join(w[4:])))
                last = None
            elif w[0] == "E":
                done = True
        if done:
            break
        if last is None:
            sys.exit(f"bench stopped without a function to skip:\n{p.stderr[-2000:]}")
        skipped.append(last)
        first = last + 1
    ratios = sorted(tp / to for tp, to, _ in rows)
    if not ratios:
        sys.exit("nothing timed")
    gm = math.exp(sum(math.log(r) for r in ratios) / len(ratios))
    q = lambda f: ratios[int(f * (len(ratios) - 1))]  # noqa: E731
    tp, to = sum(r[0] for r in rows), sum(r[1] for r in rows)
    print(f"sample: {len(ratios)} functions timed ({len(skipped)} skipped: they broke the harness); speedup geometric "
          f"mean {gm:.2f}x (p10 {q(0.1):.2f}, median {q(0.5):.2f}, p90 {q(0.9):.2f}, min {ratios[0]:.2f}, "
          f"max {ratios[-1]:.2f}); summed time {tp:.0f} ns -> {to:.0f} ns ({tp / to:.2f}x)")
    slow = sorted(rows, key=lambda r: r[0] / r[1])[:5]
    for p_, o_, name in slow:
        print(f"  slowest: {p_ / o_:.2f}x {p_:.0f} -> {o_:.0f} ns {name}")


if __name__ == "__main__":
    main()
