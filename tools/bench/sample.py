#!/usr/bin/env python3
"""Runs the timing modes of tools/bench/bench_main.cpp to the end, a function whose inputs broke the harness itself
(random pointers can reach the host's own memory) only ending its own process.

    python tools/bench/sample.py <bench executable> <out dir> [ms]           the random sample: spread of speedups
    python tools/bench/sample.py <bench executable> <out dir> [ms] --time    the functions with a recipe, one by one
    python tools/bench/sample.py compare <baseline.json> <candidate.json>   compare saved --json reports
"""
import argparse
import json
import math
import subprocess
import sys
from pathlib import Path


def positive_number(text):
    try:
        value = float(text)
    except ValueError:
        raise argparse.ArgumentTypeError("enter a finite number greater than zero") from None
    if not math.isfinite(value) or value <= 0:
        raise argparse.ArgumentTypeError("enter a finite number greater than zero")
    return value


def positive_timings(plain, optimized):
    if not all(math.isfinite(value) and value > 0 for value in (plain, optimized)):
        return False
    ratio = plain / optimized
    return math.isfinite(ratio) and ratio > 0


def run_bench(exe, out, mode, ms, timeout, *args):
    return subprocess.run([exe, out, mode, str(ms), *args], capture_output=True, text=True,
                          encoding="utf-8", errors="replace", timeout=timeout)


def measurement(index, name, plain, optimized):
    return {"index": index, "name": name, "plain_ns": plain, "optimized_ns": optimized, "speedup": plain / optimized}


def benchmark_report(mode, ms, rows, skipped, invalid):
    report = {"format": 1, "mode": mode, "target_ms": ms, "measurements": rows,
              "skipped": skipped, "invalid": invalid, "summary": None}
    if rows:
        ratios = sorted(row["speedup"] for row in rows)
        plain = math.fsum(row["plain_ns"] for row in rows)
        optimized = math.fsum(row["optimized_ns"] for row in rows)
        if not positive_timings(plain, optimized):
            raise ValueError("invalid aggregate benchmark timings")
        report["summary"] = {
            "count": len(rows), "plain_ns": plain, "optimized_ns": optimized, "speedup": plain / optimized,
            "geometric_mean": math.exp(math.fsum(math.log(ratio) for ratio in ratios) / len(ratios)),
            "minimum": ratios[0], "maximum": ratios[-1],
            **{name: ratios[int(percentile * (len(ratios) - 1))]
               for name, percentile in (("p10", .1), ("median", .5), ("p90", .9))},
        }
    return report


def run_time(exe, out, ms, timeout=None, json_output=False):
    """`bench time` one function a process; prints its table."""
    k, rows, skipped, invalid = 0, [], [], []
    while True:
        p = run_bench(exe, out, "time", ms, timeout, str(k), "1")
        lines = [ln for ln in p.stdout.splitlines() if ln and not ln.startswith(("function", "total", "sdk:", "main:"))]
        body = [ln for ln in lines if ln != "more"]
        if body:
            if not json_output:
                print(body[0], flush=True)
            w = body[0].split()
            try:
                if len(w) < 4 or not w[-1].endswith("x"):
                    raise ValueError("missing timing")
                plain, optimized = float(w[-3]), float(w[-2])
                if not positive_timings(plain, optimized):
                    raise ValueError("invalid timing")
            except ValueError:
                invalid.append({"index": k, "line": body[0]})
            else:
                if not p.returncode:
                    rows.append(measurement(k, " ".join(w[:-3]), plain, optimized))
        if p.returncode:
            skipped.append({"index": k, "exit_code": p.returncode})
            print(f"(function {k}: the harness stopped, {p.returncode})", file=sys.stderr, flush=True)
            if p.stderr.strip():
                print(p.stderr.rstrip(), file=sys.stderr)
        if "more" not in lines:
            break
        k += 1
    report = benchmark_report("time", ms, rows, skipped, invalid)
    passed = bool(rows) and p.returncode == 0
    if json_output:
        print(json.dumps({"passed": passed, **report}, indent=2, allow_nan=False))
        return int(not passed)
    if rows:
        tp, to = report["summary"]["plain_ns"], report["summary"]["optimized_ns"]
        print(f"total of {len(rows)}: {tp:.1f} ns -> {to:.1f} ns, {tp / to:.2f}x")
    elif not p.returncode:
        print("no positive timings", file=sys.stderr)
    return int(not passed)


def run_sample(exe, out, ms, timeout=None, json_output=False):
    first, rows, skipped, invalid = 0, [], [], []
    while True:
        p = run_bench(exe, out, "sample", ms, timeout, str(first))
        last = None
        next_index = first
        done = False
        for line in p.stdout.splitlines():
            w = line.split()
            if not w:
                continue
            if w[0] == "S":
                if done or last is not None or len(w) != 2 or int(w[1]) < next_index:
                    raise ValueError(f"unexpected benchmark start marker: {line}")
                last = int(w[1])
                next_index = last + 1
            elif w[0] == "T":
                if done or len(w) < 5 or last is None or int(w[1]) != last:
                    raise ValueError(f"unexpected benchmark timing: {line}")
                tp, to = float(w[2]), float(w[3])
                if positive_timings(tp, to):
                    rows.append(measurement(last, " ".join(w[4:]), tp, to))
                else:
                    invalid.append({"index": last, "line": line})
                last = None
            elif w[0] == "E":
                if done or last is not None or len(w) != 1:
                    raise ValueError(f"unexpected benchmark end marker: {line}")
                done = True
        if done and p.returncode == 0:
            break
        if last is None or p.returncode == 0 or done:
            raise ValueError(f"bench stopped without a recoverable function (exit {p.returncode})\n{p.stderr[-2000:]}")
        skipped.append({"index": last, "exit_code": p.returncode})
        first = last + 1
    report = benchmark_report("sample", ms, rows, skipped, invalid)
    summary = report["summary"]
    if json_output:
        print(json.dumps({"passed": bool(rows), **report}, indent=2, allow_nan=False))
        return int(not rows)
    if not summary:
        raise ValueError("no positive timings")
    print(f"sample: {len(rows)} functions timed ({len(skipped)} skipped: they broke the harness); speedup geometric "
          f"mean {summary['geometric_mean']:.2f}x (p10 {summary['p10']:.2f}, median {summary['median']:.2f}, "
          f"p90 {summary['p90']:.2f}, min {summary['minimum']:.2f}, max {summary['maximum']:.2f}); "
          f"summed time {summary['plain_ns']:.0f} ns -> {summary['optimized_ns']:.0f} ns ({summary['speedup']:.2f}x)")
    for row in sorted(rows, key=lambda r: r["speedup"])[:5]:
        print(f"  slowest: {row['speedup']:.2f}x {row['plain_ns']:.0f} -> {row['optimized_ns']:.0f} ns {row['name']}")
    return 0


def read_benchmark_report(path):
    if not path.is_file():
        raise ValueError(f"expected a benchmark report at {path}")
    report = json.loads(path.read_text(encoding="utf-8-sig"))
    if (not isinstance(report, dict) or type(report.get("format")) is not int or report["format"] != 1
            or report.get("passed") is not True or report.get("mode") not in ("sample", "time")
            or not isinstance(report.get("measurements"), list) or not report["measurements"]):
        raise ValueError(f"{path}: expected a successful version 1 benchmark report")
    target_ms = report.get("target_ms")
    if type(target_ms) not in (int, float) or not math.isfinite(target_ms) or target_ms <= 0:
        raise ValueError(f"{path}: invalid benchmark duration")
    rows = {}
    for item in report["measurements"]:
        if not isinstance(item, dict):
            raise ValueError(f"{path}: invalid benchmark measurement")
        index, name = item.get("index"), item.get("name")
        plain, optimized = item.get("plain_ns"), item.get("optimized_ns")
        if (type(index) is not int or index < 0 or index in rows or not isinstance(name, str) or not name
                or any(type(value) not in (int, float) for value in (plain, optimized))
                or not positive_timings(plain, optimized)):
            raise ValueError(f"{path}: invalid or duplicate benchmark measurement at index {index!r}")
        rows[index] = measurement(index, name, plain, optimized)
    return report["mode"], target_ms, rows


def increase_percent(before, after):
    percent = (after - before) / before * 100
    if not math.isfinite(percent):
        raise ValueError("benchmark percentage is not representable")
    return percent


def over_budget(value, limit):
    return limit is not None and value > limit and not math.isclose(value, limit, rel_tol=1e-12, abs_tol=0)


def compare_benchmark_reports(args):
    left_mode, left_ms, before = read_benchmark_report(args.baseline)
    right_mode, right_ms, after = read_benchmark_report(args.candidate)
    if left_mode != right_mode or left_ms != right_ms:
        raise ValueError("benchmark mode and target duration must match")
    missing_left, missing_right, changed = [], [], []
    rows = []
    for index in sorted(before.keys() | after.keys()):
        left, right = before.get(index), after.get(index)
        if left is None:
            missing_left.append(index)
        elif right is None:
            missing_right.append(index)
        elif left["name"] != right["name"]:
            changed.append({"index": index, "baseline": left["name"], "candidate": right["name"]})
        else:
            rows.append({"index": index, "name": left["name"], "baseline_ns": left["optimized_ns"],
                         "candidate_ns": right["optimized_ns"],
                         "regression_percent": increase_percent(left["optimized_ns"], right["optimized_ns"])})
    baseline_total = math.fsum(row["baseline_ns"] for row in rows)
    candidate_total = math.fsum(row["candidate_ns"] for row in rows)
    total = increase_percent(baseline_total, candidate_total) if rows else None
    problems = []
    if not rows:
        problems.append("the reports have no matching measurements")
    if (missing_left or missing_right or changed) and not args.allow_missing:
        problems.append("the reports cover different measurements")
    if total is not None and over_budget(total, args.max_total_regression):
        problems.append(f"total optimized time increased by {total:.3f}%, beyond {args.max_total_regression:g}%")
    if args.max_function_regression is not None:
        for row in rows:
            if over_budget(row["regression_percent"], args.max_function_regression):
                problems.append(f"{row['name']} increased by {row['regression_percent']:.3f}%, "
                                f"beyond {args.max_function_regression:g}%")
    report = {"passed": not problems, "baseline": str(args.baseline), "candidate": str(args.candidate),
              "total_regression_percent": total, "measurements": rows, "missing_from_baseline": missing_left,
              "missing_from_candidate": missing_right, "changed_names": changed, "problems": problems}
    if args.json:
        print(json.dumps(report, indent=2, allow_nan=False))
    else:
        if total is not None:
            print(f"{len(rows)} matched measurements: optimized total {baseline_total:.1f} ns -> {candidate_total:.1f} ns "
                  f"({total:+.3f}%)")
        if missing_left or missing_right or changed:
            print(f"{len(missing_left)} new, {len(missing_right)} missing, and {len(changed)} renamed measurements")
        for problem in problems:
            print(problem, file=sys.stderr)
    return int(bool(problems))


def command_failure(message, json_output):
    if json_output:
        print(json.dumps({"passed": False, "error": message}))
    else:
        print(message, file=sys.stderr)
    return 1


def compare_main(argv):
    parser = argparse.ArgumentParser(prog="sample.py compare", description="Compare saved --json benchmark reports")
    parser.add_argument("baseline", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--max-total-regression", type=float, metavar="PERCENT")
    parser.add_argument("--max-function-regression", type=float, metavar="PERCENT")
    parser.add_argument("--allow-missing", action="store_true", help="compare measurements shared by both reports")
    parser.add_argument("--json", action="store_true", help="write the comparison as JSON")
    args = parser.parse_args(argv)
    for limit in (args.max_total_regression, args.max_function_regression):
        if limit is not None and (not math.isfinite(limit) or limit < 0):
            return command_failure("regression budgets must be finite and nonnegative", args.json)
    try:
        return compare_benchmark_reports(args)
    except (OSError, ValueError, OverflowError) as exc:
        return command_failure(f"benchmark comparison: {exc}", args.json)


def main(argv=None):
    argv = sys.argv[1:] if argv is None else list(argv)
    if argv and argv[0] == "compare":
        return compare_main(argv[1:])
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("executable", type=Path)
    parser.add_argument("output", type=Path, help="the benchmark input and output directory")
    parser.add_argument("ms", nargs="?", type=positive_number, default=20.0)
    parser.add_argument("--time", action="store_true", help="time functions with named recipes")
    parser.add_argument("--timeout", type=positive_number, help="maximum seconds for an individual process")
    parser.add_argument("--json", action="store_true", help="write measurements and a summary as JSON")
    args = parser.parse_args(argv)
    if not args.executable.is_file():
        parser.error(f"no benchmark executable at {args.executable}")
    if not args.output.is_dir():
        parser.error(f"no benchmark directory at {args.output}")
    run = run_time if args.time else run_sample
    try:
        return run(args.executable.resolve(), args.output.resolve(), args.ms, args.timeout, args.json)
    except subprocess.TimeoutExpired:
        return command_failure(f"benchmark exceeded the {args.timeout:g} second process timeout", args.json)
    except (OSError, ValueError, OverflowError) as exc:
        return command_failure(f"benchmark: {exc}", args.json)


if __name__ == "__main__":
    sys.exit(main())
