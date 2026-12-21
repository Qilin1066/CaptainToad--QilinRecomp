#!/usr/bin/env python3
"""Publish the paired Android APKs after the build verifies them."""

import argparse
from pathlib import Path
import re
import shutil
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from tools.staged_output import RollbackFailure, output_stage, publish_staged


def publish_apks(out, prefix, release, selftest):
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_.+-]*", prefix):
        raise ValueError(f"invalid APK filename prefix: {prefix!r}")
    for source in (release, selftest):
        if not source.is_file() or not source.stat().st_size:
            raise ValueError(f"missing built APK: {source}")
    out = out.resolve()
    with output_stage(out, ".android-apks-") as stage:
        targets = {}
        for suffix, source in (("-android.apk", release), ("-android-selftest.apk", selftest)):
            target = stage / (prefix + suffix)
            shutil.copy2(source, target)
            targets[target.name] = target
        publish_staged(out, stage, targets)
    return [out / name for name in targets]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("prefix")
    parser.add_argument("release", type=Path)
    parser.add_argument("selftest", type=Path)
    args = parser.parse_args()
    try:
        for apk in publish_apks(args.output, args.prefix, args.release, args.selftest):
            print(apk)
    except (OSError, ValueError, RollbackFailure) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
