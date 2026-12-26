#!/usr/bin/env python3
"""The packaging scripts that otherwise run for the first time on GitHub, some of them only for a release: the release's
text and uploads (a stand-in for gh), the version a tag must have, the retry of downloads, the trimmed compilers; and
that the workflows name scripts and pinned versions that exist and agree."""

import hashlib
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from package_path_test import ENV, KIT, SHELL

ROOT = KIT.parents[1]
WORKFLOWS = sorted((ROOT / ".github/workflows").glob("*.yml"))
GH = """#!/bin/sh
printf '%s\\n' "$*" >> "$GH_LOG"
case "$1 $2" in
"release view") [ -e "$GH_LOG.exists" ] ;;
"release create")
    if [ -e "$GH_LOG.race" ]; then rm "$GH_LOG.race"; : > "$GH_LOG.exists"; exit 1; fi
    while [ $# -gt 0 ]; do [ "$1" = --notes-file ] && cp "$2" "$GH_LOG.notes"; shift; done ;;
esac
"""


def script(name, *args, cwd, **env):
    return subprocess.run([SHELL, (KIT / name).as_posix(), *args], cwd=cwd, env={**ENV, **env}, encoding="utf-8",
                          errors="replace", capture_output=True, timeout=60)


def touch(root, *names):
    for name in names:
        (root / name).parent.mkdir(parents=True, exist_ok=True)
        (root / name).write_text("x", encoding="utf-8")


def names(root):
    return {p.relative_to(root).as_posix() for p in root.rglob("*") if p.is_file()}


class ScriptsTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory(prefix="player kit [")
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.version = re.search(r"^project\(.*VERSION ([0-9.]+)", (ROOT / "CMakeLists.txt").read_text(encoding="utf-8"), re.M)

    def attach(self, *files, tag="v1.2.3", version="1.2.3"):
        tools = self.root / "tools"
        tools.mkdir(exist_ok=True)
        (tools / "gh").write_text(GH, encoding="utf-8", newline="\n")
        (tools / "gh").chmod(0o755)
        self.log = self.root / "gh.log"
        self.log.unlink(missing_ok=True)
        done = script("attach-release.sh", "captaintoad", version, *files, cwd=self.root, GITHUB_REF_NAME=tag, ATTACH_PAUSE="0",
                      GITHUB_REPOSITORY="owner/name", GH_LOG=self.log.as_posix(), PATH=str(tools) + os.pathsep + ENV["PATH"])
        return done, self.log.read_text(encoding="utf-8").splitlines() if self.log.exists() else []

    def test_release(self):
        package = script("game-info.sh", "env", "captaintoad", cwd=self.root).stdout
        package = re.search(r"^PACKAGE=(.*)$", package, re.M)[1]
        dmg, apk = f"{package}-1.2.3-macos.dmg", f"{package}-1.2.3-android.apk"
        touch(self.root, dmg)
        done, said = self.attach(dmg)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertTrue(said[-1].startswith(f"release create v1.2.3 {dmg} "), said)
        notes = Path(f"{self.log}.notes").read_text(encoding="utf-8")
        # Whichever system's download comes first, the text has every system's steps, with this version's names.
        for name in ("windows-x64.zip", "linux-x86_64.tar.gz", "macos.dmg", "android.apk"):
            self.assertIn(f"{package}-1.2.3-{name}", notes)
        self.assertIn("Open Anyway", notes)
        self.assertIn("/blob/v1.2.3/CHANGELOG.md", notes)
        self.assertIsNone(re.search(r"@[A-Z]+@", notes))
        # Another workflow makes it first, between the look and the making.
        Path(f"{self.log}.race").touch()
        done, said = self.attach(dmg)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual([line.split()[1] for line in said], ["view", "create", "view", "upload"])
        # Nothing is attached under another version's tag, nor a file that is missing, empty or another version's.
        (self.root / apk).touch()
        touch(self.root, f"{package}-1.2.2-macos.dmg")
        for files, tag in ((dmg,), "v1.2.4"), ((dmg, "none.zip"), "v1.2.3"), ((apk,), "v1.2.3"), ((f"{package}-1.2.2-macos.dmg",), "v1.2.3"):
            done, said = self.attach(*files, tag=tag)
            self.assertEqual((done.returncode, said), (1, []), files)

    def test_version_of_a_tag(self):
        def ask(ref):
            return script("game-info.sh", "version", "captaintoad", cwd=self.root, GITHUB_REF="refs/tags/" + ref, GITHUB_REF_NAME=ref)
        refused = ask("v0.0.0")
        self.assertEqual(refused.returncode, 1)
        ours = re.search(r"CMakeLists.txt says ([0-9.]+)", refused.stderr)[1]
        self.assertEqual(ask("v" + ours).stdout.strip(), ours)
        games = script("game-info.sh", "games", cwd=self.root, GITHUB_REF="refs/tags/v" + ours, GITHUB_REF_NAME="v" + ours)
        self.assertEqual(games.stdout.strip(), '["captaintoad"]')
        other = script("game-info.sh", "games", cwd=self.root, GITHUB_REF="refs/tags/other-v1.0.0", GITHUB_REF_NAME="other-v1.0.0")
        self.assertEqual(other.stdout.strip(), "[]")

    def test_downloads_are_tried_again(self):
        def runs(error, succeeds_at=9):
            touch(self.root, "count")
            (self.root / "count").write_text("", encoding="utf-8")
            (self.root / "step").write_text(f'printf x >> count\n[ "$(wc -c < count)" -lt {succeeds_at} ] || exit 0\necho "{error}" >&2\nexit 7\n',
                                            encoding="utf-8", newline="\n")
            bash = Path(SHELL).with_name("bash" + Path(SHELL).suffix)
            done = subprocess.run([str(bash if bash.is_file() else SHELL), (KIT / "try-again.sh").as_posix(), "sh", "step"], cwd=self.root,
                                  env={**ENV, "TRY_AGAIN_PAUSE": "0"}, capture_output=True, timeout=60)
            return done.returncode, len((self.root / "count").read_text(encoding="utf-8"))
        self.assertEqual(runs("fatal: unable to access: Connection reset by peer", 3), (0, 3))
        self.assertEqual(runs("Response status code does not indicate success: 503 (Service Unavailable)."), (7, 3))
        self.assertEqual(runs("error: no such file"), (7, 1))

    def test_trimmed_zig(self):
        for arch, kept, foreign in ("x86_64", "immintrin.h", "arm_neon.h"), ("aarch64", "arm_neon.h", "immintrin.h"):
            family = "x86" if arch == "x86_64" else arch
            zig = self.root / arch
            wanted = {"zig", "LICENSE", "lib/std/std.zig", "lib/libcxx/include/vector", "lib/include/stdint.h", "lib/include/" + kept,
                      "lib/libc/glibc/abilists", "lib/libc/include/any-linux-any/linux/types.h", "lib/libc/include/generic-glibc/stdio.h",
                      f"lib/libc/include/{family}-linux-gnu/bits/a.h", f"lib/libc/include/{arch}-linux-any/asm/a.h"}
            touch(zig, *wanted, "doc/langref.html", "lib/libc/musl/COPYRIGHT", "lib/libc/mingw/a.c", "lib/libtsan/a.cpp",
                  "lib/libc/include/x86_64-windows-any/windows.h", "lib/libc/include/generic-musl/stdio.h", "lib/libc/include/mips-linux-gnu/a.h",
                  "lib/include/" + foreign, "lib/include/altivec.h", "lib/include/ppc_wrappers/a.h")
            done = script("trim-zig.sh", zig.as_posix(), arch, cwd=self.root)
            self.assertEqual(done.returncode, 0, done.stderr)
            self.assertEqual(names(zig), wanted)
        self.assertEqual(script("trim-zig.sh", self.root.as_posix(), "x86_64", cwd=self.root).returncode, 1)
        self.assertEqual(script("trim-zig.sh", self.root.as_posix(), "riscv64", cwd=self.root).returncode, 2)

    def test_trimmed_llvm_mingw(self):
        source, kit = self.root / "llvm mingw", self.root / "kit"
        touch(source, *("bin/" + n for n in ("clang.exe", "clang++.exe", "clang-21.exe", "x86_64-w64-mingw32-clang.exe",
              "x86_64-w64-mingw32-clang++.exe", "ld.lld.exe", "libLLVM-21.dll", "libclang-cpp.dll", "libc++.dll", "libunwind.dll",
              "mingw32-common.cfg", "x86_64-w64-windows-gnu.cfg", "lldb.exe", "aarch64-w64-mingw32-clang.exe")),
              "include/windows.h", "include/objidl.idl", "include/c++/v1/vector", "include/c++/v1/__cxx03/vector",
              "x86_64-w64-mingw32/lib/libkernel32.a", "aarch64-w64-mingw32/lib/libkernel32.a", "LICENSE.TXT",
              "x86_64-w64-mingw32/share/mingw32/COPYING.txt")
        for version in ("9", "20", "20.1"):
            touch(source, f"lib/clang/{version}/lib/windows/libclang_rt.builtins-x86_64.a", f"lib/clang/{version}/include/immintrin.h",
                  f"lib/clang/{version}/include/arm_neon.h")
        touch(source, "lib/clang/21/include/immintrin.h")  # (no library for x86_64 Windows)
        done = script("trim-toolchain.sh", source.as_posix(), kit.as_posix(), cwd=self.root)
        self.assertEqual(done.returncode, 0, done.stderr)
        kept = names(kit)
        self.assertEqual({n for n in kept if n.startswith("lib/clang")},
                         {"lib/clang/20.1/include/immintrin.h", "lib/clang/20.1/lib/windows/libclang_rt.builtins-x86_64.a"})
        self.assertTrue({"bin/clang-21.exe", "include/windows.h", "include/c++/v1/vector", "licenses/COPYING.txt"} <= kept)
        self.assertFalse(kept & {"bin/lldb.exe", "include/objidl.idl", "include/c++/v1/__cxx03/vector"})
        self.assertFalse(any("aarch64" in name for name in kept))


class FilesListTest(unittest.TestCase):
    """kit/files.txt: what an update by the launcher itself doesn't bring isn't in it, or the next failure blames an antivirus."""

    def test_what_is_left_out(self):
        listed = ["If nothing opens.sh", "LICENSES/a/recomplauncher.json", "Play A.exe", "README.txt", "kit/If nothing opens.sh", "kit/recomplauncher.json"]
        for script, line_end, out in (("package.sh", "\r\n", {"recomplauncher.json"}),
                                      ("package-linux.sh", "\n", {"recomplauncher.json", "If nothing opens.sh"})):
            [line] = [s for s in (KIT / script).read_text(encoding="utf-8").splitlines() if s.startswith("sed ") and s.endswith('kit/files.txt"')]
            with tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                (root / "kit").mkdir()
                (root / "files.sorted").write_text("".join(f"./{f}\n" for f in [*listed, "recomplauncher.json"]), encoding="utf-8", newline="\n")
                subprocess.run([SHELL, "-c", f'stage=$1; pkg=$1; {line}', "sh", root.as_posix()], env=ENV, check=True, timeout=60)
                made = (root / "kit/files.txt").read_bytes().decode()
            self.assertEqual("".join(f + line_end for f in listed if f not in out), made, script)


class NothingOpensTest(unittest.TestCase):
    """The Linux download's "If nothing opens.sh": what it says on systems that can't start the launcher."""

    def setUp(self):
        folder = tempfile.TemporaryDirectory(prefix="nothing [d'été] ")
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        (self.root / "tools").mkdir()
        made = subprocess.run([SHELL, "-c", 'here=$1; game=captaintoad; . "$here/games.sh"; printf "%s\\n" "$TITLE"; fill "$here/nothing-opens.sh.in"',
                               "sh", KIT.as_posix()], env=ENV, encoding="utf-8", capture_output=True, check=True, timeout=60)
        title, text = made.stdout.split("\n", 1)
        self.play = self.root / f"Play {title}"
        self.check = self.root / "If nothing opens.sh"
        self.check.write_text(text, encoding="utf-8", newline="\n")

    def ask(self, *, libc="glibc 2.35", processor="x86_64", program=None, header=62):
        tools = {"uname": f"echo {processor}", "getconf": f"echo '{libc}'" if libc else "exit 1"}
        # (The launcher's header is all that is read of it: `od` answers for it, and a script stands in to be started.)
        tools["od"] = f"echo '  {header}'"
        for name, does in tools.items():
            (self.root / "tools" / name).write_text(f"#!/bin/sh\n{does}\n", encoding="utf-8", newline="\n")
            (self.root / "tools" / name).chmod(0o755)
        self.play.write_text(f"#!/bin/sh\n{program or 'exit 0'}\n", encoding="utf-8", newline="\n")
        self.play.chmod(0o755)
        env = {k: v for k, v in ENV.items() if k not in ("DISPLAY", "WAYLAND_DISPLAY")}
        env["PATH"] = str(self.root / "tools") + os.pathsep + ENV["PATH"]
        done = subprocess.run([SHELL, "-c", 'PATH="$(cd "$1" && pwd):$PATH"; export PATH; exec sh "$2"', "sh", (self.root / "tools").as_posix(),
                               self.check.as_posix()], cwd=self.root, env=env, encoding="utf-8", errors="replace", capture_output=True, timeout=60)
        return done.returncode, done.stderr

    def test_a_system_that_can(self):
        for libc in ("glibc 2.35", "glibc 2.42", "glibc 3.0", "glibc 2.35.9000"):
            self.assertEqual((0, ""), self.ask(libc=libc), libc)
        self.assertEqual((0, ""), self.ask(processor="arm64", header=183))

    def test_a_system_that_cannot(self):
        for libc in ("glibc 2.31", "glibc 2.9", "glibc 1.99"):
            code, said = self.ask(libc=libc)
            self.assertEqual(1, code)
            self.assertIn(f"has {libc}, and the game needs 2.35", said)
        self.assertIn("has no glibc", self.ask(libc="")[1])
        self.assertIn("linux-arm64", self.ask(processor="aarch64")[1])
        self.assertIn("linux-x86_64", self.ask(header=183)[1])
        self.assertIn("64-bit Linux only", self.ask(processor="i686")[1])
        self.assertIn("is damaged", self.ask(header="")[1])

    def test_its_own_words_are_shown(self):
        code, said = self.ask(program="echo 'no space to say it' >&2; exit 3")
        self.assertEqual(1, code)
        self.assertIn("stopped with code 3", said)
        self.assertIn("no space to say it", said)
        self.assertIn("NixOS", self.ask(program="exit 127")[1])
        self.play.unlink()
        self.assertIn("isn't in this folder", subprocess.run([SHELL, self.check.as_posix()], env=ENV, encoding="utf-8", errors="replace",
                                                               capture_output=True, timeout=60).stderr)

    def test_the_downloads_are_named_so(self):
        text = self.check.read_text(encoding="utf-8")
        workflow = (ROOT / ".github/workflows/player-kit-linux.yml").read_text(encoding="utf-8")
        for name in ("linux-x86_64", "linux-arm64"):
            self.assertIn(name, text)
            self.assertIn(name, workflow)
        self.assertIn("needs=" + re.search(r'GLIBC_FLOOR: "([0-9.]+)"', workflow)[1] + "\n", text)


class TroubleshootingTest(unittest.TestCase):
    """docs/troubleshooting.md names what the player sees: each message in quotes and each button is one there is."""

    # The systems' own words, not ours.
    THEIRS = {"Permission denied", "Windows protected your PC", "Play Captain Toad", "Always keep on this device", "Open Anyway", "More info",
              "Run anyway", "Gamepad", "Linux:", "Mac:", "Windows:", "Slow or uneven:", "The wrong graphics card draws", "The picture is wrong:"}

    def test_messages_are_as_the_programs_say_them(self):
        sources = []
        for folder in ("host/src", "runtime/src", "runtime/settings/src", "tools/player-kit/launcher", "tools/player-kit/qilin",
                       "tools/player-kit/android"):
            for path in sorted((ROOT / folder).rglob("*")):
                if path.suffix in (".cpp", ".hpp", ".java") and "test" not in path.name:
                    text = path.read_text(encoding="utf-8").replace('\\"', "'")
                    sources.append(re.sub(r'"\s*\+?\s*"', "", text))  # a text written over several lines
        said = "\n".join(sources)
        guide = (ROOT / "docs" / "troubleshooting.md").read_text(encoding="utf-8")
        named = re.findall(r'"([^"\n]+)"', guide) + re.findall(r"\*\*([^*\n]+)\*\*", guide)
        self.assertGreater(len(named), 60)
        self.assertEqual([], [text for text in named if text not in self.THEIRS and text not in said])


class WorkflowsTest(unittest.TestCase):
    def test_every_script_named_is_there(self):
        # (A step that only runs for a release, or on a Mac, fails there first.)
        named = {}
        for file in [*WORKFLOWS, *KIT.glob("*.sh")]:
            for path in re.findall(r"(?<![\w./-])(?:tools|cmake|runtime|\.github)/[\w./-]+\.(?:sh|py|ps1|json|cpp|c)\b", file.read_text(encoding="utf-8")):
                named.setdefault(path, file.name)
            if file.suffix == ".sh":
                for path in re.findall(r'"\$here/([\w./-]+\.\w+)"', file.read_text(encoding="utf-8")):
                    named.setdefault("tools/player-kit/" + path, file.name)
        self.assertGreater(len(named), 30)
        self.assertEqual({path: where for path, where in named.items() if not (ROOT / path).exists()}, {})

    def test_pins_agree(self):
        pins = {}
        for file in WORKFLOWS:
            for name, value in re.findall(r"^  (\w+(?:VERSION|SHA256|RELEASE|PYTHON)): \"?([\w.-]+)\"?", file.read_text(encoding="utf-8"), re.M):
                pins.setdefault(name, {})[value] = file.name
        self.assertGreater(len(pins), 10)
        self.assertEqual({name: values for name, values in pins.items() if len(values) > 1 and name != "PBS_X86_64_SHA256"}, {})  # (Linux's and macOS's)
        zig = next(iter(pins["ZIG_VERSION"]))
        ci = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        self.assertEqual(set(re.findall(r"ziglang==([\w.]+)", ci)), {zig})
        self.assertIn(f"Zig {zig} Linux executable", (KIT / "package-android.py").read_text(encoding="utf-8"))
        python = (KIT / "kit-python.sh").read_text(encoding="utf-8")
        self.assertIn("release " + next(iter(pins["PBS_RELEASE"])), python)
        for name, value in ((n, v) for n, values in pins.items() if n.endswith("SHA256") for v in values):
            self.assertEqual(len(value), hashlib.sha256().digest_size * 2, name)

    def test_icons_are_made(self):
        """The iPad's icon script takes its colours and shape from the launcher's: a name gone there stops a release."""
        with tempfile.TemporaryDirectory(prefix="icons with spaces ") as tmp:
            for name, arguments, size, colour in (("ios/make_ios_icon.py", [], 1024, 2), ("launcher/make_icon.py", ["--png"], None, 6)):
                made = Path(tmp) / "icon.png"
                done = subprocess.run([sys.executable, "-B", KIT / name, *arguments, made], capture_output=True, encoding="utf-8", timeout=120)
                self.assertEqual(done.returncode, 0, done.stderr)
                head = made.read_bytes()[:26]
                self.assertEqual(head[:8], b"\x89PNG\r\n\x1a\n")
                width, height = int.from_bytes(head[16:20], "big"), int.from_bytes(head[20:24], "big")
                self.assertTrue(width == height >= 128 and size in (None, width), f"{name}: {width} x {height}")
                self.assertEqual(head[25], colour, f"{name}: an app's icon is opaque, the menu's has an alpha channel")
                made.unlink()

    def test_sources_checked_for_the_ipad(self):
        sys.path.insert(0, str(ROOT / "tools/check"))
        import other_system
        commands = [{"directory": str(ROOT / "build"), "file": str(ROOT / name),
                     "command": f'ccache clang++ -I"{ROOT.as_posix()}/host/include" -isystem ../deps -DNAME=\\"a\\" -O3 -march=native '
                                f'-std=c++23 -Wall -MD -MF x.d -o x.o -c "{(ROOT / name).as_posix()}"'}
                    for name in ("host/src/vulkan.cpp", "host/src/audio.cpp", "host/src/vulkan.cpp")]
        ipad = dict(other_system.plan(commands, "ipad"))
        self.assertEqual(sorted(ipad), ["host/src/ios.cpp", "host/src/moltenvk.cpp", "host/src/vulkan.cpp"])
        self.assertEqual(ipad["host/src/ios.cpp"], [f"-I{ROOT.as_posix()}/host/include", "-isystem", "../deps", '-DNAME="a"', "-std=c++23", "-Wall"])
        self.assertEqual([name for name, _ in other_system.plan(commands, "linux")], ["host/src/audio.cpp", "host/src/vulkan.cpp"])
        self.assertEqual(other_system.for_msvc([*ipad["host/src/ios.cpp"], "-include", "float.h", "-DB"])[-5:],
                         [f"/I{ROOT.as_posix()}/host/include", "/external:I../deps", '/DNAME="a"', "/FIfloat.h", "/DB"])

    def test_flags_as_the_launcher_reads_them(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            (tmp / "build-flags.txt").write_bytes(b"\xef\xbb\xbfcxxflags = -old\r\n# libs = no\r\n = none\r\n"
                                                  b"cxxflags =  -O2\t-I$kit/include *.txt -D$game=$x \r\nlibs=$kit/lib/a.a\r\n")

            def run(commands):
                return subprocess.run([SHELL, "-euc", f'. "{(KIT / "smoke-flags.sh").as_posix()}"; ' + commands], cwd=tmp, env=ENV,
                                      encoding="utf-8", capture_output=True, timeout=60)

            read = run("smoke_flag_value cxxflags build-flags.txt; smoke_flag_value libs build-flags.txt")
            self.assertEqual(read.stdout.splitlines(), ["-O2\t-I$kit/include *.txt -D$game=$x", "$kit/lib/a.a"], read.stderr)
            self.assertNotEqual(run("smoke_flag_value native build-flags.txt").returncode, 0)
            # Each argument on its own: a kit folder with spaces stays one, '*' is no pattern, the driver comes first.
            built = run("said() { printf '[%s]' \"$@\"; }; smoke_build 'my kit' toad \"$(smoke_flag_value cxxflags build-flags.txt)\" "
                        "'$kit/lib/a.a' said c++ -c 'a file.cpp'")
            self.assertEqual(built.stdout, "[c++][-O2][-Imy kit/include][*.txt][-Dtoad=$x][-c][a file.cpp][my kit/lib/a.a]", built.stderr)

    def test_only_a_release_job_may_write(self):
        for file in WORKFLOWS:
            text = file.read_text(encoding="utf-8")
            jobs = re.split(r"^  (?=\w[\w-]*:$)", text[text.index("\njobs:"):], flags=re.M)
            self.assertIn("permissions:\n  contents: read", text, file.name)
            for job in jobs[1:]:
                self.assertEqual("contents: write" in job, job.startswith("release:"), f"{file.name}: {job.splitlines()[0]}")


if __name__ == "__main__":
    if not SHELL or subprocess.run([SHELL, "-c", "command -v awk && command -v sed && command -v mktemp"], env=ENV,
                                   capture_output=True).returncode != 0:
        print("shell packaging utilities unavailable")
        sys.exit(77)
    unittest.main()
