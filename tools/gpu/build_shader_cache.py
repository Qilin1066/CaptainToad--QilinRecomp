#!/usr/bin/env python3
"""Build the shader pack: every Maxwell program of the player's game translated to SPIR-V, ahead of time.

  python tools/gpu/build_shader_cache.py --romfs <dir> [--exefs <dir>] --work <dir> [--out <pack>]
         [--threads 2] [--translator <exe> | --dotnet <exe> [--ryubing <source dir>]] [--spirv-val <exe>]
         [--all-romfs] [--clean]

With --translator (the player kit's way): the self-contained executable tools/gpu/publish_translator.py makes,
and only steps 4 and 5 below run, with no .NET on the machine. Without it, the translator is built from source:

Steps, each skipped when its output is already there and newer than its inputs:
  1. the Ryubing source at the pinned commit (downloaded and checked against its SHA-256, or --ryubing);
  2. a copy of the three projects the translator needs, with tools/gpu/shader_xlate/patches/*.patch applied
     (git apply; the download itself is never modified);
  3. the translator tool (dotnet build, Release) from tools/gpu/shader_xlate;
  4. the job directory: tools/gpu/shader_archives.py over the RomFS's shader folders (--all-romfs: every file,
     minutes longer, to check that no other folder holds programs) and the ExeFS NSOs;
  5. shader_xlate over the jobs: <work>/shaders.pack (or --out), results.tsv and summary.txt.

The pack is not rebuilt when <out>.stamp says it was made from the same files by the same translator and tools
(sizes and times of the shader folders' files and the ExeFS, the translator's SHA-256, these scripts), so the
player kit's step costs nothing on a rebuild. --clean removes the job directory once the pack is written.

This runs where the game is installed (the player kit's build step), because the shaders are the player's game
data: neither the jobs nor the pack ever enter the repository. The runtime reads the pack and needs no .NET.
"""
from __future__ import annotations

import argparse
from contextlib import contextmanager
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import urllib.error
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.realpath(os.path.join(HERE, "..", ".."))

# The translator's source: Ryubing (MIT), the maintained continuation of Ryujinx.
RYUBING_COMMIT = "c2c26dee1a1af592e254baecc0bb7322b2f31ca8"
RYUBING_URL = f"https://git.ryujinx.app/projects/Ryubing/archive/{RYUBING_COMMIT}.tar.gz"
RYUBING_SHA256 = "05787323c73f35489831bbfcb1555ea521c4880957665e796cb33bb3862ee1aa"
PROJECTS = ("Ryujinx.Graphics.Shader", "Ryujinx.Common", "Spv.Generator")
ROOT_FILES = ("Directory.Build.props", "Directory.Packages.props", "nuget.config", "global.json", "LICENSE.txt")


def run(cmd, **kw):
    print("+ " + " ".join(f'"{c}"' if " " in c else c for c in cmd), flush=True)
    subprocess.run(cmd, check=True, **kw)


def fetch_ryubing(work):
    dest = os.path.join(work, "ryubing")
    done = os.path.join(dest, ".extracted")  # written last: an extraction cut short is done again
    if os.path.isfile(done):
        return dest
    archive = os.path.join(work, f"ryubing-{RYUBING_COMMIT[:10]}.tar.gz")
    if not os.path.isfile(archive):
        print(f"downloading {RYUBING_URL}", flush=True)
        with urllib.request.urlopen(RYUBING_URL, timeout=60) as r, open(archive + ".part", "wb") as f:
            shutil.copyfileobj(r, f)
        os.replace(archive + ".part", archive)
    digest = sha256_of(archive)
    if digest != RYUBING_SHA256:
        # Not kept: a download cut short or an error page would otherwise fail every later run the same way.
        os.remove(archive)
        sys.exit(f"{archive}: SHA-256 {digest}, expected {RYUBING_SHA256} (removed: run again to download it again)")
    shutil.rmtree(dest, ignore_errors=True)
    os.makedirs(dest, exist_ok=True)
    with tarfile.open(archive) as t:
        for m in t.getmembers():
            parts = m.name.split("/", 1)
            if len(parts) < 2 or not parts[1]:
                continue
            if not (any(parts[1].startswith(f"src/{p}/") for p in PROJECTS) or parts[1] in ROOT_FILES):
                continue
            m.name = parts[1]
            if m.issym() or m.islnk() or ".." in m.name.split("/"):
                continue
            try:
                t.extract(m, dest, filter="data")
            except TypeError:  # Python before 3.11.4 / 3.10.12: no filters (the checks above still hold)
                t.extract(m, dest)
    open(done, "w").close()
    return dest


def keep_sources_enabled(config):
    """The copy's package sources used even where the machine's own NuGet settings disable them (a CI runner that
    sends nuget.org to its own cache disables nuget.org by name, which would leave no source for the packages)."""
    if not os.path.isfile(config):
        return
    with open(config, encoding="utf-8-sig") as f:
        text = f.read()
    if "<disabledPackageSources>" in text:
        return
    text = text.replace("</configuration>",
                        "    <disabledPackageSources>\n        <clear />\n    </disabledPackageSources>\n</configuration>", 1)
    with open(config, "w", encoding="utf-8") as f:
        f.write(text)


def patched_copy(src, work):
    """The three projects and the root build files, copied, with our patches applied to the copy."""
    patches = sorted(os.path.join(HERE, "shader_xlate", "patches", p)
                     for p in os.listdir(os.path.join(HERE, "shader_xlate", "patches")) if p.endswith(".patch"))
    dest = os.path.join(work, "ryubing-patched")
    stamp = os.path.join(dest, ".patched")
    newest = max([os.path.getmtime(p) for p in patches] + [os.path.getmtime(__file__)])
    if os.path.isfile(stamp) and os.path.getmtime(stamp) >= newest:
        return dest
    shutil.rmtree(dest, ignore_errors=True)
    for p in PROJECTS:
        shutil.copytree(os.path.join(src, "src", p), os.path.join(dest, "src", p),
                        ignore=shutil.ignore_patterns("bin", "obj"))
    for f in ROOT_FILES:
        if os.path.isfile(os.path.join(src, f)):
            shutil.copy2(os.path.join(src, f), os.path.join(dest, f))
    for p in patches:
        run(["git", "apply", "--ignore-whitespace", "-p1", p], cwd=dest)
    keep_sources_enabled(os.path.join(dest, "nuget.config"))
    open(stamp, "w").close()
    return dest


def build_tool(dotnet, ryubing, work):
    tool_src = os.path.join(HERE, "shader_xlate")
    tool = os.path.join(work, "shader_xlate")
    out = os.path.join(work, "shader_xlate-bin")
    dll = os.path.join(out, "shader_xlate.dll")
    sources = [os.path.join(tool_src, f) for f in os.listdir(tool_src) if f.endswith((".cs", ".csproj"))]
    if os.path.isfile(dll) and os.path.getmtime(dll) >= max(os.path.getmtime(s) for s in sources + [os.path.join(ryubing, ".patched")]):
        return dll
    os.makedirs(tool, exist_ok=True)
    for s in sources:
        shutil.copy2(s, tool)
    env = dict(os.environ, DOTNET_CLI_TELEMETRY_OPTOUT="1", DOTNET_NOLOGO="1")
    run([dotnet, "build", os.path.join(tool, "ShaderXlate.csproj"), "-c", "Release", "-m:2", "-nologo", "-v:q",
         f"-p:RyubingSrc={ryubing}", "-o", out], env=env, cwd=ryubing)
    return dll


def sha256_of(path):
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def source_stamp(a, shader_dirs):
    """The extraction's inputs, independent of the downstream translator."""
    romfs = os.path.realpath(a.romfs)
    exefs = os.path.realpath(a.exefs) if a.exefs else None
    trees = {"romfs": {}, "exefs": {}}
    romfs_roots = [romfs] if a.all_romfs else [os.path.join(romfs, d) for d in shader_dirs]
    for root, name, base in [(p, "romfs", romfs) for p in romfs_roots] + ([(exefs, "exefs", exefs)] if exefs else []):
        for dirpath, _, names in os.walk(root):
            for n in names:
                path = os.path.join(dirpath, n)
                st = os.stat(path)
                trees[name][os.path.relpath(path, base).replace(os.sep, "/")] = [st.st_size, st.st_mtime_ns]
    return {"roots": [romfs, exefs], "all_romfs": a.all_romfs, "files": trees,
            "extractor": sha256_of(os.path.join(HERE, "shader_archives.py"))}


def pack_marker(path):
    """Read the pack header and its file identity without scanning shader binaries."""
    try:
        with open(path, "rb") as f:
            info = os.fstat(f.fileno())
            magic, version, count, index = struct.unpack("<8sIIQ", f.read(24))
    except (OSError, struct.error):
        return None
    if (magic != b"TOADSPV1" or version != 1 or not 24 <= index <= info.st_size or
            count > (index - 24) // 104 or index + count * 32 != info.st_size):
        return None
    return [info.st_size, info.st_mtime_ns]


def read_stamp(path):
    try:
        with open(path, encoding="utf-8") as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def write_stamp(path, stamp):
    with tempfile.TemporaryDirectory(prefix=".shader-stamp-", dir=os.path.dirname(path)) as folder:
        staged = os.path.join(folder, "stamp")
        with open(staged, "w", encoding="utf-8") as f:
            json.dump(stamp, f, sort_keys=True)
        os.replace(staged, path)


@contextmanager
def shader_jobs(a, work, source):
    fingerprint = hashlib.sha256(json.dumps(source, sort_keys=True).encode()).hexdigest()
    cached = os.path.join(work, "jobs-" + fingerprint)
    if not a.clean and os.path.isfile(os.path.join(cached, "jobs.tsv")):
        yield cached
        return
    with tempfile.TemporaryDirectory(prefix=".shader-jobs-", dir=work) as folder:
        staged = os.path.join(folder, "jobs")
        # -I as this script was started (the kit's qilin does): the player's PYTHONHOME or PYTHONPATH, set for
        # another Python, would otherwise stop the kit's Python here.
        cmd = [sys.executable, "-I", os.path.join(HERE, "shader_archives.py"), "extract", a.romfs, staged]
        run(cmd + (["--exefs", a.exefs] if a.exefs else []) + (["--all"] if a.all_romfs else []))
        if not os.path.isfile(os.path.join(staged, "jobs.tsv")):
            raise ValueError("shader extraction completed without a job table")
        if a.clean:
            yield staged
            return
        try:
            os.rename(staged, cached)
        except OSError:
            if not os.path.isfile(os.path.join(cached, "jobs.tsv")):
                raise
        yield cached


def build_pack(a, work, out, translator, source):
    validator = None
    if a.spirv_val:
        validator = shutil.which(a.spirv_val)
        if not validator:
            raise ValueError(f"no SPIR-V validator at {a.spirv_val}")
    inputs = {"source": source, "translator": sha256_of(translator[-1]), "builder": sha256_of(__file__),
              "validator": sha256_of(validator) if validator else None, "retry": not a.no_retry}
    stamp_file = out + ".stamp"
    marker = pack_marker(out)
    if marker is not None and read_stamp(stamp_file) == {"inputs": inputs, "pack": marker}:
        print(f"{out} is up to date")
        return
    parent = os.path.dirname(out)
    os.makedirs(parent, exist_ok=True)
    with shader_jobs(a, work, source) as jobs, tempfile.TemporaryDirectory(prefix=".shader-pack-", dir=parent) as folder:
        staged = os.path.join(folder, "shaders.pack")
        cmd = translator + ["--jobs", jobs, "--out", staged, "--threads", str(a.threads), "--report", work]
        if validator:
            cmd += ["--spirv-val", validator]
        if a.no_retry:
            cmd.append("--no-retry")
        run(cmd)
        marker = pack_marker(staged)
        if marker is None:
            raise ValueError("shader translator completed without producing a valid pack")
        try:
            os.replace(staged, out)
        except PermissionError:
            raise ValueError(f"can't replace {out}: the game is probably running and has it open; close it and "
                             "run this again") from None
        write_stamp(stamp_file, {"inputs": inputs, "pack": marker})


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--romfs", required=True)
    ap.add_argument("--exefs")
    ap.add_argument("--work", required=True)
    ap.add_argument("--out")
    ap.add_argument("--threads", type=int, default=2)
    ap.add_argument("--translator", help="a published shader_xlate executable: no .NET SDK, no build")
    ap.add_argument("--all-romfs", action="store_true", help="scan every RomFS file, not just the shader folders")
    ap.add_argument("--clean", action="store_true", help="remove the job directory once the pack is written")
    ap.add_argument("--dotnet", default=shutil.which("dotnet") or "dotnet")
    ap.add_argument("--ryubing", help="an unpacked Ryubing source tree at the pinned commit, instead of downloading")
    ap.add_argument("--spirv-val")
    ap.add_argument("--no-retry", action="store_true")
    a = ap.parse_args()
    if not os.path.isdir(a.romfs):
        ap.error(f"no RomFS directory at {a.romfs}")
    if a.exefs and not os.path.isdir(a.exefs):
        ap.error(f"no ExeFS directory at {a.exefs}")
    work = os.path.realpath(a.work)
    sys.path.insert(0, HERE)
    import shader_archives as sa  # noqa: E402
    if sa.inside_repository(work):
        sys.exit(f"the work folder holds game data and must be outside the repository: {work}")
    out = os.path.realpath(a.out) if a.out else os.path.join(work, "shaders.pack")
    if sa.inside_repository(out):
        sys.exit(f"the shader pack holds game data and must be outside the repository: {out}")
    os.makedirs(work, exist_ok=True)
    # A step that fails says so in one line (the player sees it under the launcher's step), not as a traceback.
    try:
        if a.translator:
            translator = [os.path.realpath(a.translator)]
            if not os.path.isfile(translator[0]):
                sys.exit(f"no translator at {translator[0]}")
        else:
            if os.path.exists(a.dotnet):
                a.dotnet = os.path.abspath(a.dotnet)
            src = os.path.realpath(a.ryubing) if a.ryubing else fetch_ryubing(work)
            ryubing = patched_copy(src, work)
            translator = [a.dotnet, build_tool(a.dotnet, ryubing, work)]
        build_pack(a, work, out, translator, source_stamp(a, sa.SHADER_DIRS))
    except ValueError as e:
        sys.exit(str(e))
    except subprocess.CalledProcessError as e:
        sys.exit(f"{os.path.basename(str(e.cmd[0]))} stopped (exit {e.returncode}): see its output above")
    except FileNotFoundError as e:
        name = os.path.basename(str(e.filename or "")).lower()
        if name.startswith("dotnet"):
            sys.exit(f"can't run {e.filename}: install the .NET 10 SDK, or pass --translator (a published shader_xlate)")
        if name.startswith("git"):
            sys.exit(f"can't run {e.filename}: install Git (it applies the translator's patches)")
        sys.exit(f"{e.filename}: not found")
    except urllib.error.URLError as e:
        sys.exit(f"can't download the translator's source ({RYUBING_URL}): {e.reason}; or pass --translator")
    except TimeoutError:
        sys.exit(f"downloading the translator's source ({RYUBING_URL}) stalled for a minute: try again, or pass --translator")
    except OSError as e:
        sys.exit(f"{e.filename or 'a file'}: {e.strerror or e}")


if __name__ == "__main__":
    main()
