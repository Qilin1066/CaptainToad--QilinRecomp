#!/usr/bin/env python3
"""The Android launcher's parts that need no device, on a desktop JVM: the saves zip written, read back and refused;
the room and memory a build needs, and the compiled files kept."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--javac", default="javac")
parser.add_argument("--java", default="java")
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]
app = root / "tools/player-kit/android/app/src/main/java/io/github/qilin1066/captaintoad"
sources = [str(app / (name + ".java")) for name in ("SaveArchive", "Room", "VulkanSupport", "ObjectCache", "CopyMarks", "PhoneCpu", "Say", "GameFiles", "ToolOutput", "Focus")]
# (Errors of a broken files app, which nobody can do anything about.)
ODD = {"The chosen folder contains a directory loop.", "The chosen folder contains an invalid file or directory entry."}
# Every text the launcher shows as it is has its line in Say.java.
literal = r'"(?:[^"\\]|\\.)*"'
joined = lambda text: "".join(part[1:-1] for part in re.findall(literal, text))
known = {joined(row) for row in re.findall(rf"^        \{{({literal}),", (app / "Say.java").read_text(encoding="utf-8"), re.M)}
launcher = (app / "LauncherActivity.java").read_text(encoding="utf-8")
shown = {joined(m) for m in re.findall(rf"\b(?:Say\.in|message|showStatus|begin|work|gameOff)\(({literal}(?:\s*\+\s*{literal})*)[,)]", launcher)}
if missing := sorted(shown - known):
    raise SystemExit("Say.java has no line for: " + "; ".join(missing))
# So has every error of a folder or file the player chose, and every step of the build that can fail.
if missing := [name for name in ("GameFiles", "DocumentTree", "SaveArchive", "LauncherActivity")
               for text in re.findall(rf'new IOException\((".*?")\)', (app / (name + ".java")).read_text(encoding="utf-8"))
               if (said := re.sub(rf'"\s*\+\s*[\w.]+\s*\+\s*"', "{0}", re.sub(r'"\s*\+\s*[\w.]+$', '{0}"', text))[1:-1]) not in known
               and said not in ODD]:
    raise SystemExit("Say.java has no line for an error in: " + ", ".join(missing))
if missing := {step + "{0}" * step.endswith(" ") for name in ("DeviceBuild", "DeviceRecipe")
               for step in re.findall(r'run\(context, \w+, "([^"]+)"', (app / (name + ".java")).read_text(encoding="utf-8"))} - known - {"Reading {0}"}:  # (that one's failure ends no build)
    raise SystemExit("Say.java has no line for the step: " + ", ".join(sorted(missing)))
# The lines for what `qilin identify` says are only found while they are its words.
tool = joined((root / "tools/player-kit/qilin/game.cpp").read_text(encoding="utf-8"))
if stale := [row for row in known if row.startswith("This folder's ") and not all(part in tool for part in row.split("{0}"))]:
    raise SystemExit("Say.java has lines qilin/game.cpp no longer says: " + "; ".join(stale))
# Android's per-app language setting offers the languages there are texts in.
codes = re.findall(literal, re.search(r"CODES = \{(.*?)\}", (app / "Say.java").read_text(encoding="utf-8"))[1])
offered = re.findall(r'<locale android:name="([^"]+)"', (app.parents[4] / "res/xml/languages.xml").read_text(encoding="utf-8"))
if [code.strip('"').replace("zh-Hant", "zh-t") for code in codes] != [code.replace("zh-Hans", "zh").replace("zh-Hant", "zh-t") for code in offered]:
    raise SystemExit(f"res/xml/languages.xml offers {offered}, Say.java has {codes}")
with tempfile.TemporaryDirectory() as temporary:
    classes, data = Path(temporary, "classes"), Path(temporary, "data")
    classes.mkdir()  # (Java 8's compiler doesn't make it)
    subprocess.run([args.javac, "-encoding", "UTF-8", "-d", str(classes), *sources,
                    *(str(root / "tools/tests/android" / (name + ".java")) for name in ("SaveArchiveTest", "LauncherRulesTest", "FocusTest"))], check=True)
    subprocess.run([args.java, "-cp", str(classes), "io.github.qilin1066.captaintoad.FocusTest"], check=True)
    subprocess.run([args.java, "-cp", str(classes), "io.github.qilin1066.captaintoad.SaveArchiveTest", str(data)], check=True)
    subprocess.run([args.java, "-cp", str(classes), "io.github.qilin1066.captaintoad.LauncherRulesTest", str(Path(temporary, "rules"))], check=True)
