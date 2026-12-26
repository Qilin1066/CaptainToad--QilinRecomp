#!/usr/bin/env python3
"""Names that one side uses and the other doesn't have: nothing says so when they part, and what hangs on them is silently
left out, passed over or passed by.

    python3 tools/check/names.py [another copy of the repository]

Looked for, in the files of this repository:
  switch     a QILIN_, TOAD_ or NX_ macro that sources test and nothing defines
  setting    a QILIN_ or TOAD_ environment variable that a script, workflow, test or the app sets and no program reads
  option     an option (--name) that a script, workflow or the app gives to a program of ours that doesn't know it
  file       a file of the repository named in a script, workflow or CMake file, that isn't there
  target     a CMake target that a script or workflow builds, or a test that it asks ctest for, that doesn't exist
             (ctest -R runs what is left of the list and passes)
  workflow   a job, output or uploaded artifact that isn't there; a failing command in a pipe whose failure isn't seen
  resource   an Android resource or class named in the app's Java or XML, that isn't there; a native function that the Java
             declares and no source has; a message (SDL_SendAndroidMessage) that the Java doesn't know
  test       a test file that nothing runs, or that has no way to fail
Exit: 0 none, 1 some (each printed, with its file), 2 the check itself found nothing to look at.
"""

from __future__ import annotations

import ast
import re
import subprocess
import sys
from collections.abc import Iterator
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CODE = (".cpp", ".hpp", ".h", ".c", ".inc")
OURS = r"(?:QILIN|TOAD)_[A-Z0-9][A-Z0-9_]*"
APP = "tools/player-kit/android/app/src/main/"


def load(root: Path) -> dict[str, str]:
    listed = subprocess.run(["git", "-C", str(root), "ls-files", "-z", "--cached", "--others", "--exclude-standard"],
                            capture_output=True, check=False).stdout.decode().split("\0")
    if not any(listed):  # (an unpacked archive)
        listed = [p.relative_to(root).as_posix() for p in root.rglob("*") if p.is_file()]
    texts = {}
    for name in filter(None, listed):
        path = root / name
        if "__pycache__" in name or not path.is_file():
            continue
        try:
            texts[name] = path.read_text(encoding="utf-8")
        except UnicodeDecodeError:
            texts[name] = ""
    return texts


class Check:
    """Each kind's faults, as lines to print; `looked`: how many names of each were met."""

    def __init__(self, texts: dict[str, str]) -> None:
        self.texts = texts
        self.looked: dict[str, int] = {}

    def of(self, *ends: str) -> dict[str, str]:
        return {n: t for n, t in self.texts.items() if n.endswith(ends) and n != "tools/check/names.py" and not n.endswith("names_test.py")}

    def count(self, kind: str) -> None:
        self.looked[kind] = self.looked.get(kind, 0) + 1

    # What scripts say, without their comments: (file, line).
    def lines(self) -> Iterator[tuple[str, str]]:
        for name, text in self.of(".sh", ".yml", ".cmake", "CMakeLists.txt", ".ps1").items():
            for line in re.sub(r"\\\n\s*", " ", text).split("\n"):
                line = re.sub(r"(^|\s)#.*", "", line)
                if line.strip():
                    yield name, line

    def switches(self) -> Iterator[str]:
        defined = set()
        build = " ".join(self.of("CMakeLists.txt", ".cmake", ".sh", ".gradle").values())
        words = set(re.findall(r"\w+", re.sub(r"(?<!\w)-D(?=\w)", " ", build)))
        tested: dict[str, str] = {}
        for name, text in self.of(*CODE).items():
            defined.update(re.findall(r"^[ \t]*#[ \t]*define[ \t]+(\w+)", text, re.M))
            for line in re.findall(r"^[ \t]*#[ \t]*(?:el)?if(?:n?def)?\b((?:.*\\\n)*.*)$", text, re.M):
                for macro in re.findall(r"\b(?:QILIN|TOAD|NX)_\w+", line.split("//")[0]):
                    tested.setdefault(macro, name)
        for macro, name in tested.items():
            self.count("switch")
            # (NX_SOFT_CRYPTO: for trying the other path by hand. A library's own switch is its name in capitals.)
            if macro not in defined | words | {"NX_SOFT_CRYPTO"} and macro.lower() not in words:
                yield f"switch: {name} tests {macro}, which nothing sets"

    def settings(self) -> Iterator[str]:
        read = set()
        for text in self.of(*CODE, ".java").values():
            read.update(re.findall(rf'(?<!setenv\()L?"({OURS})"', text))
        for text in self.of(".py").values():
            read.update(re.findall(rf"""(?:environ(?:\.get\(|\.pop\(|\[)|getenv\()["']({OURS})""", text))
        for text in self.of(".sh", ".yml", ".ps1", ".gradle").values():
            read.update(re.findall(rf"\$\{{?(?:env:)?({OURS})", text))
            read.update(re.findall(rf"""(?:getenv\(|environmentVariable\()["']({OURS})""", text))
        for text in self.of(".xcconfig").values():
            read.update(re.findall(rf"\$\(({OURS})\)", text))
        for text in self.of("CMakeLists.txt", ".cmake").values():
            read.update(re.findall(rf"ENV\{{({OURS})", text))
        # (Given to a program with "$@" or read by its name: a line that isn't an assignment.)
        given: dict[str, str] = {}
        for name, line in self.lines():
            if name.endswith((".cmake", "CMakeLists.txt")):
                found = re.findall(rf'["; ]({OURS})=', line) if "ENVIRONMENT" in line else []
            else:
                found = re.findall(rf"(?:^|\s)(?:export\s+)?({OURS})=", line) if "-D" not in line and not re.match(rf"\s*{OURS}=\S*\s*$", line) else []
                if name.endswith(".yml"):
                    found += re.findall(rf"^\s+({OURS}):", line)
            for variable in found:
                given.setdefault(variable, name)
        for name, text in self.of(".py", ".java").items():
            for variable in re.findall(rf"""(?:env\w*\[|setenv\(|environment\(\)\.put\()["']({OURS})""", text, re.I):
                if not name.endswith(".java") or "etenv" in text:
                    given.setdefault(variable, name)
        for variable, name in given.items():
            self.count("setting")
            if variable not in read:
                yield f"setting: {name} sets {variable}, which nothing reads"

    def options(self) -> Iterator[str]:
        programs = {n.rsplit("/", 1)[-1]: n for n in self.of(".py", ".sh", ".ps1") if n.startswith(("tools/", "recomp/"))}
        given: set[tuple[str, str, str]] = set()
        for name, line in self.lines():
            for m in re.finditer(r"([\w-]+\.(?:py|sh))[\"']?((?:\s+(?![|;&])\S+)*)", line):
                if m[1] in programs:
                    for option in re.findall(r"(?:^|\s)(--[a-z][\w-]*)", re.split(r"\s(?:[|;]|&&)|\s--\s|\w+\.(?:py|sh)\b", m[2])[0]):
                        given.add((name, programs[m[1]], option))
        for name, program, option in sorted(given):
            self.count("option")
            # (try-again.sh runs what follows it.)
            if not re.search(re.escape(option) + r"(?![\w-])", self.texts[program]) and option != "--help" and not program.endswith("try-again.sh"):
                yield f"option: {name} gives {program} {option}, which it doesn't know"
        known = " ".join(t for n, t in self.of(".cpp", ".py").items() if n.startswith(("tools/player-kit/qilin/", "recomp/", "tools/gpu/", "tools/switch/", "runtime/")))
        for name, text in self.of(".java").items():
            if not name.startswith(APP):
                continue
            for call in re.findall(r'List\.of\(tool,([^;]*?)\)[,;]|getArguments\(\)\s*\{([^}]*)\}', text):
                for option in re.findall(r'"(--[a-z][\w-]*)"', "".join(call)):
                    self.count("option")
                    if f'"{option}"' not in known:
                        yield f"option: {name} gives a program of ours {option}, which none knows"

    def files(self) -> Iterator[str]:
        folders = {n.split("/", 1)[0] for n in self.texts if "/" in n}
        there = set(self.texts)
        seen = set()
        for name, line in self.lines():
            for path in re.findall(r"(?<![\w./$}\-])((?:[\w.-]+/)+[\w.-]+\.(?:py|sh|ps1|cpp|hpp|h|cmake|json|md|in|plist|xml|java|icns|png|rc|supp|manifest|txt))(?![\w*$/{])", line):
                if path.split("/", 1)[0] not in folders or (name, path) in seen:
                    continue
                seen.add((name, path))
                self.count("file")
                base = name.rsplit("/", 1)[0] + "/" if "/" in name else ""
                if path not in there and base + path not in there:
                    yield f"file: {name} names {path}, which isn't there"

    def targets(self) -> Iterator[str]:
        cmake = "\n".join(re.sub(r"(^|\s)#.*", "", t) for t in self.of("CMakeLists.txt", ".cmake").values())
        def pattern(name: str) -> re.Pattern[str]:
            return re.compile("".join(r"[\w-]+" if part.startswith("${") else re.escape(part) for part in re.split(r"(\$\{\w+\})", name)) + r"\Z")
        targets = [pattern(n) for n in set(re.findall(r"add_(?:executable|library|custom_target)\(\s*([\w${}-]+)", cmake)) if not re.fullmatch(r"\$\{\w+\}", n)]
        tests = set(re.findall(r"add_test\(\s*NAME\s+([\w${}-]+)", cmake)) | set(re.findall(r"add_test\(\s*(?!NAME\b)([\w-]+)", cmake))
        for name, line in self.lines():
            if name.endswith((".cmake", "CMakeLists.txt")):
                continue
            if "cmake" in line and (m := re.search(r"--target\s+(.*?)(?:\s--|\s[|;&]|$)", line)):
                # (A name made from others by the shell can't be followed.)
                for target in [] if "$(" in m[1] or "`" in m[1] else m[1].split():
                    word = re.sub(r"\$\{\{.*?\}\}|\$\{?\w+\}?", "X", target.strip("\"'"))
                    if not re.search(r"[A-Za-z]{2}", word):
                        continue
                    self.count("target")
                    if not any(t.match(word) or t.match(word.replace("X", "x")) for t in targets):
                        yield f"target: {name} builds {target}, which no CMake file has"
            if "ctest" in line and (m := re.search(r"\s(-R|-E|--tests-regex)\s+(['\"]?)(.+?)\2(?:\s|$)", line)):
                bare = m[3].removeprefix("^").removesuffix("$")
                inner = re.fullmatch(r"\(([^()]*)\)", bare)
                bare = inner[1] if inner else bare
                for one in [bare] if "(" in bare else bare.split("|"):
                    self.count("target")
                    form = re.compile(("^" if m[3].startswith("^") else "") + one + ("$" if m[3].endswith("$") else ""))
                    if not any(form.search(t) or pattern(t).match(one) for t in tests):
                        yield f"target: {name} asks ctest for {one}, and no test is called that"

    def workflows(self) -> Iterator[str]:
        for name, text in self.of(".yml").items():
            if not name.startswith(".github/workflows/"):
                continue
            jobs_at = text.find("\njobs:")
            jobs = dict(re.findall(r"^  ([\w-]+):[ \t]*\n((?:(?:    .*|[ \t]*|  #.*)\n)*)", text[jobs_at + 7:] + "\n", re.M))
            pipes_seen = bool(re.search(r"^defaults:\s*\n\s+run:\s*\n\s+shell: bash\b", text, re.M))
            uploads = [m[1].strip().strip("\"'") for m in re.finditer(r"upload-artifact@\S+\s*\n(?:.*\n)??\s+with:\s*\n(?:\s+(?!name:).*\n)*?\s+name: (.+)", text)]
            for job, body in jobs.items():
                self.count("workflow")
                for one in re.findall(r"^    needs: \[?([^\]\n#]+)", body, re.M):
                    for needed in re.split(r"[,\s]+", one.strip()):
                        if needed and needed not in jobs:
                            yield f"workflow: {name}: {job} needs {needed}, which isn't a job"
                for needed, output in re.findall(r"needs\.([\w-]+)\.outputs\.([\w-]+)", body):
                    if not re.search(rf"^    outputs:\s*\n(?:      .*\n)*?      {re.escape(output)}:", jobs.get(needed, ""), re.M):
                        yield f"workflow: {name}: {job} reads {needed}'s output {output}, which it doesn't have"
                for step in re.findall(r"steps\.([\w-]+)\.", body):
                    if not re.search(rf"^\s+(?:- )?id: {re.escape(step)}\s*$", body, re.M):
                        yield f"workflow: {name}: {job} reads step {step}, which it doesn't have"
                for wanted in re.findall(r"download-artifact@\S+\s*\n\s+with:\s*\n(?:\s+(?!name:|pattern:)\S.*\n)*?\s+(?:name|pattern): (.+)", body):
                    form = re.escape(re.sub(r"\$\{\{.*?\}\}", "*", wanted.strip().strip("\"'"))).replace(r"\*", ".*")
                    if not any(re.fullmatch(form, re.sub(r"\$\{\{.*?\}\}", "X", up)) for up in uploads):
                        yield f"workflow: {name}: {job} downloads {wanted}, which no step uploads"
                for step in re.split(r"^      - ", body, flags=re.M)[1:]:
                    run = re.search(r"^(?:        )?run: ?(.*(?:\n(?:          .*|\s*))*)", step, re.M)
                    if not run or pipes_seen or re.search(r"^\s*shell: bash\s*$", step, re.M) or "pipefail" in run[1] or re.search(r"shell: (?!bash)", step):
                        continue
                    for line in re.sub(r"\\\n\s*", " ", run[1]).split("\n"):
                        bare = re.sub(r"'[^']*'|\"[^\"]*\"|\$\(.*?\)|\|\|", "", re.sub(r"(^|\s)#.*", "", line))
                        if "|" in bare.lstrip("|") and not re.match(r"\s*(echo|printf|if|while|until|\|)", bare):
                            yield f"workflow: {name}: {job}: a failure before the pipe isn't seen (shell: bash, or set -o pipefail): {line.strip()[:90]}"

    def resources(self) -> Iterator[str]:
        there: dict[str, set[str]] = {}
        classes = {n.rsplit("/", 1)[-1][:-5] for n in self.of(".java")}
        for name, text in self.texts.items():
            if not (m := re.match(APP + r"res/([a-z]+)[\w-]*/([^/.]+)\.(\w+)", name)):
                continue
            if m[1] == "values":
                for kind, called in re.findall(r"<(string|color|style|dimen|bool|integer|plurals|array|string-array|integer-array)\s+name=\"([\w.]+)\"", text):
                    there.setdefault(kind.rsplit("-", 1)[-1], set()).add(called.replace(".", "_"))
            else:
                there.setdefault(m[1], set()).add(m[2])
        for text in self.of(".gradle").values():
            for kind, called in re.findall(r"resValue\s*\(?\s*['\"](\w+)['\"],\s*['\"](\w+)", text):
                there.setdefault(kind, set()).add(called)
        for name, text in self.of(".java", ".xml").items():
            if not name.startswith(APP):
                continue
            java = name.endswith(".java")
            for kind, called in re.findall(r"(?<![\w.])R\.([a-z]+)\.(\w+)" if java else r"\"@([a-z]+)/([\w.]+)\"", text):
                self.count("resource")
                if called.replace(".", "_") not in there.get(kind, set()):
                    yield f"resource: {name} names {kind}/{called}, which isn't there"
            if name.endswith("AndroidManifest.xml"):
                for called in re.findall(r"<(?:activity|service|receiver|provider)[^>]*?android:name=\"\.(\w+)\"", text):
                    self.count("resource")
                    if called not in classes:
                        yield f"resource: {name} names the class {called}, which isn't there"

        java = {n: t for n, t in self.of(".java").items() if n.startswith(APP)}
        native = " ".join(self.of(*CODE).values())
        for name, text in java.items():
            for called in re.findall(r"\bnative\s+[\w\[\]]+\s+(\w+)\(", text):
                self.count("resource")
                if not re.search(rf'Java_\w+_{called}\b|"{called}"', native):
                    yield f"resource: {name} declares the native {called}, which no source has"
        for name, text in self.of(*CODE).items():
            for number in re.findall(r"SDL_SendAndroidMessage\((0x[0-9a-fA-F]+)", text):
                self.count("resource")
                if number.lower() not in " ".join(java.values()).lower():
                    yield f"resource: {name} sends the app the message {number}, which its Java doesn't know"

    def tests(self) -> Iterator[str]:
        runners = "\n".join(self.of("CMakeLists.txt", ".cmake", ".yml", ".sh", ".py").values())
        for name, text in self.texts.items():
            called = name.rsplit("/", 1)[-1]
            if not re.search(r"(_test|_tests|Test)\.(cpp|py|java|cmake)$", called) or called == "names_test.py":
                continue
            self.count("test")
            stem = called.rsplit(".", 1)[0]
            # (A list of them in a CMake file: foreach(t bc astc) ... tests/${t}_test.cpp.)
            above = [t for n, t in self.of("CMakeLists.txt", ".cmake").items()
                     if (not n.endswith("CMakeLists.txt") or name.startswith(n[:-14])) and re.search(r"\$\{\w+\}_tests?\.(?:cpp|py)", t)]
            # (A list of the Java ones in a script: for test in ATest BTest; do run $test; done.)
            if called.endswith(".java"):
                above += self.of(".sh").values()
            if any(re.search(rf"(?<!\w){re.escape(stem if called.endswith('.java') else re.sub('_tests?$', '', stem))}(?!\w)", t) for t in above):
                pass
            elif not re.search(rf"(?<!\w){re.escape(called)}|\"{re.escape(stem)}\"", runners):
                yield f"test: {name} is run by nothing"
            if called.endswith(".cpp") and not re.search(r"return [^;]*(result|fail|bad|wrong|error|[?]|!|1)|exit\((?!0\))|abort\(|EXIT_FAILURE|assert\(", text, re.I):
                yield f"test: {name} can't fail"
            if called.endswith(".py"):
                functions = {one.name: ast.unparse(one) for one in ast.walk(ast.parse(text)) if isinstance(one, ast.FunctionDef)}
                can_fail = r"assert|\braise\b|self\.\w*(check|expect|fail|run|must)|check\(|check=True|main\("
                for one, said in functions.items():
                    if one.startswith("test_") and not re.search(can_fail, said):
                        # (Its checks may be in a function of the same file that it calls.)
                        if not any(re.search(can_fail, functions.get(c, "")) for c in re.findall(r"(\w+)\(", said) if c != one):
                            yield f"test: {name}: {one} can't fail"

    def all(self) -> list[str]:
        faults = []
        for look in (self.switches, self.settings, self.options, self.files, self.targets, self.workflows, self.resources, self.tests):
            faults += look()
        return list(dict.fromkeys(faults))


def main() -> int:
    check = Check(load(Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT))
    faults = check.all()
    for fault in faults:
        print(fault)
    print("looked at: " + ", ".join(f"{kind} {n}" for kind, n in check.looked.items()) + f"; {len(faults)} faults")
    if len(check.looked) != 8:
        print("a kind of name wasn't found at all: this check no longer knows the files", file=sys.stderr)
        return 2
    return 1 if faults else 0


if __name__ == "__main__":
    sys.exit(main())
