#!/usr/bin/env python3
"""The Android launcher's parts that need no device, on a desktop JVM: the saves zip written, read back and refused;
the room and memory a build needs, and the compiled files kept."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--javac", default="javac")
parser.add_argument("--java", default="java")
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]
app = root / "tools/player-kit/android/app/src/main/java/io/github/qilin1066/captaintoad"
sources = [str(app / (name + ".java")) for name in ("SaveArchive", "Room", "VulkanSupport", "ObjectCache")]
with tempfile.TemporaryDirectory() as temporary:
    classes, data = Path(temporary, "classes"), Path(temporary, "data")
    classes.mkdir()  # (Java 8's compiler doesn't make it)
    subprocess.run([args.javac, "-encoding", "UTF-8", "-d", str(classes), *sources,
                    *(str(root / "tools/tests/android" / (name + ".java")) for name in ("SaveArchiveTest", "LauncherRulesTest"))], check=True)
    subprocess.run([args.java, "-cp", str(classes), "io.github.qilin1066.captaintoad.SaveArchiveTest", str(data)], check=True)
    subprocess.run([args.java, "-cp", str(classes), "io.github.qilin1066.captaintoad.LauncherRulesTest", str(Path(temporary, "rules"))], check=True)
