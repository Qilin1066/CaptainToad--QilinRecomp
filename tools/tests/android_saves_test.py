#!/usr/bin/env python3
"""The Android launcher's saves zip, written, read back and refused, on a desktop JVM."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--javac", default="javac")
parser.add_argument("--java", default="java")
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]
source = root / "tools/player-kit/android/app/src/main/java/io/github/qilin1066/captaintoad/SaveArchive.java"
with tempfile.TemporaryDirectory() as temporary:
    classes, data = Path(temporary, "classes"), Path(temporary, "data")
    classes.mkdir()  # (Java 8's compiler doesn't make it)
    subprocess.run([args.javac, "-encoding", "UTF-8", "-d", str(classes), str(source),
                    str(root / "tools/tests/android/SaveArchiveTest.java")], check=True)
    subprocess.run([args.java, "-cp", str(classes), "io.github.qilin1066.captaintoad.SaveArchiveTest", str(data)], check=True)
