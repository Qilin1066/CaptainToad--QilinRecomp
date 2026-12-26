#!/usr/bin/env python3
"""The Android app's own build of the game (DeviceBuild), on a desktop JVM with stand-ins for Android and for the
compiler (android/phone_tools.cpp): ended in the middle, again and again, it goes on from what it has, compiles
nothing twice, and never takes half a game for a finished one."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import zipfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--javac", default="javac")
parser.add_argument("--java", default="java")
parser.add_argument("--tools", required=True, help="android/phone_tools.cpp, compiled")
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]
app = root / "tools/player-kit/android/app/src/main/java/io/github/qilin1066/captaintoad"
SOURCES = ("DeviceBuild", "DeviceRecipe", "CopyMarks", "GameFiles", "ObjectCache", "PhoneCpu", "Room", "ToolOutput", "VulkanSupport")

# As much of Android as DeviceBuild asks for.
ANDROID = {
    "android/util/Log": "public class Log { public static int w(String t, String m, Throwable e) { System.out.println(m + \": \" + e); return 0; } }",
    "android/os/Process": "public class Process { public static int myPid() { return 0; } public static void killProcess(int pid) {} }",
    "android/os/SystemClock": "public class SystemClock { public static void sleep(long ms) {} }",
    "android/os/Build": "public class Build { public static String MANUFACTURER = \"\", MODEL = \"\", SOC_MODEL = \"\";"
                        " public static class VERSION { public static String RELEASE = \"\"; public static int SDK_INT = 35; } }",
    "android/os/PowerManager": "public class PowerManager { private static int asked = 0;"
                               " public synchronized int getCurrentThermalStatus() { return ++asked < Integer.getInteger(\"qilin.hot\", 0) ? 5 : 0; } }",
    "android/os/storage/StorageManager": "public class StorageManager { public java.util.UUID getUuidForPath(java.io.File f) throws java.io.IOException { return null; }"
                                         " public long getAllocatableBytes(java.util.UUID u) throws java.io.IOException { return 1L << 40; }"
                                         " public void allocateBytes(java.util.UUID u, long n) throws java.io.IOException {} }",
    "android/app/ActivityManager": "public class ActivityManager { public static class MemoryInfo { public long totalMem, availMem = 8L << 30, threshold; }"
                                   " public void getMemoryInfo(MemoryInfo m) {} }",
    "android/content/pm/FeatureInfo": "public class FeatureInfo { public String name; public int version; }",
    "android/content/pm/ApplicationInfo": "public class ApplicationInfo { public String nativeLibraryDir, sourceDir; }",
    "android/content/pm/PackageManager": "public class PackageManager { public static final String FEATURE_VULKAN_HARDWARE_VERSION = \"v\";"
                                         " public FeatureInfo[] getSystemAvailableFeatures() { return new FeatureInfo[0]; } }",
    "android/content/res/AssetManager": "public class AssetManager { public java.io.File in; public java.io.InputStream open(String n)"
                                        " throws java.io.IOException { return new java.io.FileInputStream(new java.io.File(in, n)); } }",
    "android/content/Context": """import java.io.File;
public class Context {
    public static final int MODE_PRIVATE = 0;
    private final File home;
    public Context(File home) { this.home = home; }
    public String getPackageName() { return "toad.device"; }
    public File getFilesDir() { return new File(home, "files"); }
    public File getDir(String name, int mode) { File d = new File(home, "app_" + name); d.mkdirs(); return d; }
    public android.content.pm.PackageManager getPackageManager() { return new android.content.pm.PackageManager(); }
    public android.content.pm.ApplicationInfo getApplicationInfo() {
        android.content.pm.ApplicationInfo i = new android.content.pm.ApplicationInfo();
        i.nativeLibraryDir = new File(home, "lib").getPath();
        i.sourceDir = new File(home, "base.apk").getPath();
        return i;
    }
    public android.content.res.AssetManager getAssets() {
        android.content.res.AssetManager a = new android.content.res.AssetManager();
        a.in = home;
        return a;
    }
    public <T> T getSystemService(Class<T> c) {
        try { return c.getConstructor().newInstance(); } catch (ReflectiveOperationException e) { throw new IllegalStateException(e); }
    }
}""",
    "io/github/qilin1066/captaintoad/BuildConfig": "class BuildConfig { static final boolean DEBUG = false; static final String VERSION_NAME = \"0\"; }",
    "io/github/qilin1066/captaintoad/LauncherActivity": "class LauncherActivity { static java.io.File gameFolder(android.content.Context c)"
                                                        " { return DeviceBuild.importedImage(c, new java.io.File(c.getFilesDir(), \"disc\")); } }",
}


def check(ok, what):
    if not ok:
        raise SystemExit(f"FAILED: {what}")


with tempfile.TemporaryDirectory(prefix="toad phone ") as temporary:
    top = Path(temporary)
    sources = [str(app / f"{name}.java") for name in SOURCES if (app / f"{name}.java").is_file()]
    for name, text in ANDROID.items():
        file = top / "source" / (name + ".java")
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text(f"package {name.rpartition('/')[0].replace('/', '.')};\n{text}\n", encoding="utf-8")
        sources.append(str(file))
    classes = top / "classes"
    classes.mkdir()
    subprocess.run([args.javac, "-encoding", "UTF-8", "-d", str(classes), *sources, str(root / "tools/tests/android/BuildCutTest.java")], check=True)

    class Phone:
        def __init__(self, name):
            self.home, self.calls = top / name, top / name / "calls"
            for folder in ("calls", "lib", "files/disc/exefs"):
                (self.home / folder).mkdir(parents=True)
            for tool in ("lift", "clang"):
                shutil.copy(args.tools, self.home / "lib" / f"libqilin_{tool}.so")
                os.chmod(self.home / "lib" / f"libqilin_{tool}.so", 0o755)
            (self.home / "base.apk").write_text("app")
            (self.home / "files/disc/exefs/main").write_text("game")
            with zipfile.ZipFile(self.home / "device-kit.zip", "w") as kit:
                kit.writestr("runtime.a", "a")
                kit.writestr("builtins.a", "a")
                kit.writestr("include/nx/cpu.h", "h")
                kit.writestr("clang/include/a.h", "h")
                for cpu in ("aarch64", "x86_64"):
                    kit.writestr(f"sysroot/usr/lib/{cpu}-linux-android/33/crtbegin_so.o", "o")
                kit.writestr("sysroot/usr/include/c++/v1/vector", "h")

        def start(self, *what, cut="", kill="", fail="", hot=0, cores=2):
            """One start of the app: what it said."""
            run = subprocess.run([args.java, f"-XX:ActiveProcessorCount={cores}", "-Dqilin.pause=1", f"-Dqilin.hot={hot}", "-cp", str(classes),
                                  "io.github.qilin1066.captaintoad.BuildCutTest", str(self.home), *what],
                                 env=os.environ | {"QILIN_TEST_CALLS": str(self.calls), "QILIN_TEST_CUT": str(cut), "QILIN_TEST_KILL": kill,
                                                   "QILIN_TEST_FAIL": fail},
                                 capture_output=True, text=True, timeout=60)
            check("Exception in thread" not in run.stderr and "AssertionError" not in run.stderr, f"{what}: {run.stderr}")
            return run.stdout

        def called(self):
            return [self.calls.joinpath(str(n)).read_text() for n in range(1, 1 + sum(f.name.isdigit() for f in self.calls.iterdir()))]

        def library(self):
            file = self.home / "app_recompile/libmain.so"
            return file.read_text() if file.is_file() else ""

    whole = Phone("whole")
    said = whole.start("build")
    check("after: ready true, begun false" in said, f"a build in one go: {said}")
    calls, library = whole.called(), whole.library()
    check(library.count("<") == 8 and sum(c.startswith("compile") for c in calls) == 8, f"the build compiles and links every file: {calls}")

    check((whole.home / "app_recompile/minutes.txt").read_text() == "1", "how long a whole build took here is kept")

    # The app updated over it: not ready, said to be the update's doing, and only what the new app changes is compiled.
    phone = Phone("updated")
    phone.start("build")
    before = sum(c.startswith("compile") for c in phone.called())
    (phone.home / "base.apk").write_text("a newer app")
    os.chmod(phone.home / "app_recompile/libmain.so", 0o644)  # (it is read-only, which only Windows minds when it is replaced)
    said = phone.start("build")
    check("before: ready false, begun false, updated true" in said and "after: ready true, begun false, updated false" in said, f"after an app update: {said}")
    check(sum(c.startswith("compile") for c in phone.called()) == before and phone.library() == library,
          f"an app update that changes no code compiles nothing: {phone.called()}")

    # Ended at each kind of step: under the lifter, the shaders' translator, the first and a later compiler, the linker,
    # and between two steps.
    cuts = [calls.index("lift") + 1, calls.index("shaders") + 1, calls.index("headers") + 3, len(calls) - 2, len(calls), "Linking"]
    for n, cut in enumerate(cuts):
        phone = Phone(f"cut {n}")
        said = phone.start("build", *([cut] if isinstance(cut, str) else []), cut=cut)
        check("after" not in said, f"cut at {cut}: the app was to end: {said}")
        said = phone.start("build")
        check("before: ready false, begun true" in said, f"cut at {cut}: half a build is no game, and is known to be begun: {said}")
        check("after: ready true, begun false" in said and phone.library() == library, f"cut at {cut}: the next build ends it: {said}")
        check(not (phone.home / "app_recompile/minutes.txt").exists(), f"cut at {cut}: a part of a build says nothing of a whole one's time")
        compiled = sum(c.startswith("compile") for c in phone.called())
        check(compiled <= 8 + 2, f"cut at {cut}: only what was at work is compiled again, not {compiled} files")
        left = [p.name for p in (phone.home / "app_recompile").iterdir()]
        check(not {"job", "generated", "building"} & set(left), f"cut at {cut}: nothing is left behind: {left}")

    # A program that Android ends for want of memory is started again, and the build goes on by itself.
    for step in ("lift", "shaders", "ld.lld"):
        phone = Phone(f"killed {step[:4]}")
        said = phone.start("build", kill=step)
        check("after: ready true" in said and phone.library() == library and phone.called().count(step) == 2, f"{step} ended by Android: {said}")

    # With four processors the shaders are translated beside the lifter and the compilers, and a translator that Android
    # ends there is started again.
    for step in ("", "shaders"):
        phone = Phone(f"beside{step}")
        said = phone.start("build", cores=4, kill=step)
        check("after: ready true" in said and phone.library() == library and phone.called().count("shaders") == (2 if step else 1) and
              (phone.home / "app_recompile/game/shaders.pack").is_file(), f"the shaders beside the rest: {said}")

    # Too hot: nothing is compiled, and the player is told; then it goes on.
    phone = Phone("hot")
    said = phone.start("build", hot=12)
    check("after: ready true" in said and "too hot" in said and phone.library() == library, f"a phone that is too hot: {said}")

    # One that fails is judged by its own words, not by those of the compiler beside it; the log has them whole.
    phone = Phone("fails")
    said = phone.start("build", fail="compile code_003.cpp", cores=6)
    log = (phone.home / "files/device-build.log").read_text()
    check("failed: " in said and "error: not C++" in said and "want of memory" not in log, f"a file that doesn't compile: {said} {log}")
    check("code_003.cpp\nerror: not C++\n" in log and [f.name for f in (phone.home / "files").glob("*.log*")] == ["device-build.log"],
          f"each program's words together in the one log: {log}")

    # A library cut short (the battery ended before it was all on the storage) is no game.
    file = whole.home / "app_recompile/libmain.so"
    os.chmod(file, 0o644)
    file.write_text(library[:100])
    said = whole.start("build")
    check("before: ready false" in said and "after: ready true" in said and whole.library() == library, f"a library cut short: {said}")
    check(sum(c.startswith("compile") for c in whole.called()) == 8, "... and it is only linked again")

    # A removal that stops part way, here at a file that can't be removed, leaves no game to play.
    stuck = whole.home / "app_recompile/objects/stuck"
    stuck.mkdir(parents=True)
    (stuck / "a").write_text("x")
    with open(stuck / "a"):  # (what Windows minds; the folder's mode is for the others)
        os.chmod(stuck, 0o555)
        said = whole.start("remove")
        os.chmod(stuck, 0o755)
    check("before: ready true" in said and "after: ready false" in said, f"a removal that stopped part way: {said}")

    # Removed, it is gone, but for the note that it needs all of its code.
    note = whole.home / "app_recompile/game/lift-full.txt"
    note.write_text("main+900\n")
    os.chmod(file, 0o644)  # (Windows deletes no file that is read-only)
    data = whole.home / "files/qilin/captaintoad"  # (a mod whose copy was cut off goes with it; the player's own stays)
    own = [data / name for name in ("save/a.bin", "mods/Hat/romfs/a", "mod.replaced/Cap/romfs/a", "screenshots/1.png", "captaintoad.ini")]
    for one in (*own, data / "mod.importing/romfs/a"):
        one.parent.mkdir(parents=True, exist_ok=True)
        one.write_text("x")
    said = whole.start("remove")
    check(all(one.is_file() for one in own) and not (data / "mod.importing").exists(), "saves, settings, mods and screenshots stay")
    left = [p.name for p in (whole.home / "app_recompile/game").iterdir()]
    check("after: ready false" in said and left == ["lift-full.txt"] and note.read_text() == "main+900\n" and
          not (whole.home / "files/disc").exists(), f"the game removed: {said} {left}")

    # The copy of the game: what was copied isn't read again; the half file is.
    phone = Phone("copy")
    phone.start("import", "5")
    said = phone.start("import")
    check("copy: content://games/toad" in said and "read: 3\n" in said, f"a copy that was cut off goes on: {said}")
    check("copy: null" in phone.start("import"), "a copy that is whole is no copy begun")
print("android build: ok")
