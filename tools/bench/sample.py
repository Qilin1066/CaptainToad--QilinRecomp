#!/usr/bin/env python3
"""Runs the timing modes of tools/bench/bench_main.cpp to the end, a function whose inputs broke the harness itself
(random pointers can reach the host's own memory) only ending its own process.

    python tools/bench/sample.py <bench executable> <out dir> [ms]           the random sample: spread of speedups
    python tools/bench/sample.py <bench executable> <out dir> [ms] --time    the functions with a recipe, one by one
"""
import math
import subprocess
import sys


def run_time(exe, out, ms):
    """`bench time` one function a process; prints its table."""
    k, rows = 0, []
    while True:
        p = subprocess.run([exe, out, "time", ms, str(k), "1"], capture_output=True, text=True)
        lines = [ln for ln in p.stdout.splitlines() if ln and not ln.startswith(("function", "total", "sdk:", "main:"))]
        body = [ln for ln in lines if ln != "more"]
        if body:
            print(body[0], flush=True)
            w = body[0].split()
            if w[-1].endswith("x"):
                rows.append((float(w[-3]), float(w[-2])))
        elif p.returncode:
            print(f"(function {k}: the harness stopped, {p.returncode})", flush=True)
        if "more" not in lines:
            break
        k += 1
    if rows:
        tp, to = sum(r[0] for r in rows), sum(r[1] for r in rows)
        print(f"total of {len(rows)}: {tp:.1f} ns -> {to:.1f} ns, {tp / to:.2f}x")


def run_sample(exe, out, ms):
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


def main():
    args = [a for a in sys.argv[1:] if a != "--time"]
    exe, out = args[0], args[1]
    ms = args[2] if len(args) > 2 else "20"
    (run_time if "--time" in sys.argv else run_sample)(exe, out, ms)


if __name__ == "__main__":
    main()
