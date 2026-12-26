#!/usr/bin/env python3
"""Build the shader pack: every Maxwell program of the player's game translated to SPIR-V, ahead of time.

  python tools/gpu/build_shader_cache.py --romfs <dir> [--exefs <dir>] --work <dir> [--out <pack>]
         [--threads 2] [--translator <exe> | --dotnet <exe> [--ryubing <source dir>]] [--spirv-val <exe>]
         [--all-romfs] [--clean] [--part <programs>] [--force | --plan [--json]]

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

--part (the Android app's way): the translator is started for so many programs at a time, and what each start made
is kept beside the pack (<out>.begun), so that a translation that was cut off goes on from there. The pack is the
same to the byte; results.tsv and summary.txt aren't written.

This runs where the game is installed (the player kit's build step), because the shaders are the player's game
data: neither the jobs nor the pack ever enter the repository. The runtime reads the pack and needs no .NET.
"""
from __future__ import annotations

import argparse
from contextlib import contextmanager
import hashlib
import http.client
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.error
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.realpath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, REPO)
sys.path.insert(0, os.path.dirname(HERE))  # The installed kit has its own tools/staged_output.py.
sys.path.insert(0, HERE)
import shader_archives as sa  # noqa: E402
from tools.staged_output import RollbackFailure, output_stage, publish_staged  # noqa: E402

# The translator's source: Ryubing (MIT), the maintained continuation of Ryujinx.
RYUBING_COMMIT = "c2c26dee1a1af592e254baecc0bb7322b2f31ca8"
RYUBING_REPOSITORY = "https://git.ryujinx.app/projects/Ryubing"
RYUBING_URL = f"{RYUBING_REPOSITORY}/archive/{RYUBING_COMMIT}.tar.gz"
RYUBING_SHA256 = "05787323c73f35489831bbfcb1555ea521c4880957665e796cb33bb3862ee1aa"
PROJECTS = ("Ryujinx.Graphics.Shader", "Ryujinx.Common", "Spv.Generator")
ROOT_FILES = ("Directory.Build.props", "Directory.Packages.props", "nuget.config", "global.json", "LICENSE.txt")


def run(cmd, quiet=False, **kw):
    if quiet:  # (one of many starts: only what a failed one said)
        ended = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kw)
        if ended.returncode:
            print(ended.stdout.decode("utf-8", "replace"), flush=True)
            raise subprocess.CalledProcessError(ended.returncode, cmd)
        return
    print("+ " + " ".join(f'"{c}"' if " " in c else c for c in cmd), flush=True)
    subprocess.run(cmd, check=True, **kw)


def extract_ryubing(archive, dest):
    with tarfile.open(archive) as t:
        for m in t.getmembers():
            parts = m.name.split("/", 1)
            if len(parts) < 2 or not parts[1]:
                continue
            if not (any(parts[1].startswith(f"src/{p}/") for p in PROJECTS) or parts[1] in ROOT_FILES):
                continue
            m.name = parts[1]
            if not (m.isfile() or m.isdir()) or ".." in m.name.split("/"):
                continue
            try:
                t.extract(m, dest, filter="data")
            except TypeError:  # Python before 3.11.4 / 3.10.12: no filters (the checks above still hold)
                t.extract(m, dest)
    (dest / ".extracted").touch()


def archive_ryubing_commit(stage: Path) -> Path:
    archive = stage / "ryubing.tar"
    with tempfile.TemporaryDirectory(dir=stage, prefix="source-") as checkout:
        git = ["git", "-C", checkout]
        run([*git, "init", "--quiet"])
        run([*git, "fetch", "--depth=1", "--no-tags", RYUBING_REPOSITORY + ".git", RYUBING_COMMIT])
        fetched = subprocess.check_output([*git, "rev-parse", "FETCH_HEAD^{commit}"], text=True).strip()
        if fetched != RYUBING_COMMIT:
            raise ValueError(f"expected translator source at {RYUBING_COMMIT}, got {fetched}")
        run([*git, "archive", "--format=tar", "--prefix=ryubing/", "--output", str(archive),
             fetched, "--", *(f"src/{project}" for project in PROJECTS), *ROOT_FILES])
    return archive


def download(url, target, pauses=(5, 15, 45)):
    """`url` into the file `target`: a server that is busy or a broken line is asked again after each of the pauses (s)."""
    for pause in (*pauses, None):
        try:
            with urllib.request.urlopen(url, timeout=60) as response, target.open("wb") as file:
                shutil.copyfileobj(response, file)
            return
        except (OSError, http.client.HTTPException) as error:
            lasting = isinstance(error, urllib.error.HTTPError) and error.code < 500 and error.code not in (408, 429)
            if pause is None or lasting:
                raise
            print(f"{url}: {error}; trying again in {pause} s", file=sys.stderr, flush=True)
            time.sleep(pause)


def fetch_ryubing(work):
    work = Path(work).resolve()
    dest = work / "ryubing"
    if (dest / ".extracted").is_file():
        return str(dest)
    archive = work / f"ryubing-{RYUBING_COMMIT[:10]}.tar.gz"
    with output_stage(work, ".ryubing-source-") as stage:
        if not archive.is_file():
            print(f"downloading {RYUBING_URL}", flush=True)
            try:
                download(RYUBING_URL, stage / "download")
            except urllib.error.HTTPError as error:
                if error.code not in (404, 410):
                    raise
                print("The archive is unavailable. Fetching the same pinned commit from Git.", flush=True)
                archive = archive_ryubing_commit(stage)
            else:
                digest = sha256_of(stage / "download")
                if digest != RYUBING_SHA256:
                    raise ValueError(f"translator source archive has SHA-256 {digest}, expected {RYUBING_SHA256}")
                (stage / "download").replace(archive)
        elif (digest := sha256_of(archive)) != RYUBING_SHA256:
            archive.unlink()
            raise ValueError(f"{archive}: expected SHA-256 {RYUBING_SHA256}, got {digest}. Run again to download it.")
        prepared = stage / "ryubing"
        prepared.mkdir()
        extract_ryubing(archive, prepared)
        publish_staged(work, stage, {"ryubing": prepared})
    return str(dest)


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


def source_stamp(a):
    """The extraction's inputs, independent of the downstream translator."""
    romfs = os.path.realpath(a.romfs)
    exefs = os.path.realpath(a.exefs) if a.exefs else None
    trees = {"romfs": {}, "exefs": {}}
    try:
        for tree, name, path in sa.shader_paths(romfs, exefs, a.all_romfs):
            st = os.stat(path)
            trees[tree][name] = [st.st_size, st.st_mtime_ns]
    except OSError as error:
        raise ValueError(f"can't inspect shader inputs: {error}") from error
    return {"roots": [romfs, exefs], "all_romfs": a.all_romfs, "files": trees,
            "extractor": sha256_of(os.path.join(HERE, "shader_archives.py"))}


def check_source_stamp(a, source):
    if source_stamp(a) != source:
        raise ValueError("the shader input files changed during the build")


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


def job_cache_path(work, source):
    fingerprint = hashlib.sha256(json.dumps(source, sort_keys=True).encode()).hexdigest()
    return os.path.join(work, "jobs-" + fingerprint)


@contextmanager
def shader_jobs(a, work, source):
    cached = job_cache_path(work, source)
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
        check_source_stamp(a, source)
        if a.clean:
            yield staged
            return
        try:
            os.rename(staged, cached)
        except OSError:
            if not os.path.isfile(os.path.join(cached, "jobs.tsv")):
                raise
        yield cached


def validator_path(a):
    if not a.spirv_val:
        return None
    validator = shutil.which(a.spirv_val)
    if not validator:
        raise ValueError(f"no SPIR-V validator at {a.spirv_val}")
    return validator


def pack_inputs(a, translator_file, source, validator):
    return {"source": source, "translator": sha256_of(translator_file) if translator_file else None,
            "builder": sha256_of(__file__), "validator": sha256_of(validator) if validator else None, "retry": not a.no_retry}


def jobs_digest(jobs, options):
    """What the translator is given: the programs (each code block is named by its hash), their control sections and
    the options. The same from another copy of the game, or through scripts an update changed elsewhere."""
    digest = hashlib.sha256("\0".join(options).encode())
    with open(os.path.join(jobs, "jobs.tsv"), "rb") as table:
        for line in table:
            digest.update(line)
            control = os.path.join(jobs, "ctrl_" + line.split(b"\t", 1)[0].decode("ascii", "replace") + ".bin")
            if os.path.isfile(control):
                digest.update(bytes.fromhex(sha256_of(control)))
    return digest.hexdigest()


def write_whole(path, text):
    """A small file that is there whole or not at all, a battery that ends just now included."""
    with open(path + ".new", "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
        f.flush()
        os.fsync(f.fileno())
    os.replace(path + ".new", path)


def pack_index(path, count):
    """A pack's index, as (key, record offset, record bytes)."""
    with open(path, "rb") as f:
        f.seek(struct.unpack("<8sIIQ", f.read(24))[3])
        table = f.read(count * 32)
    if len(table) != count * 32:
        raise ValueError(f"{path} is cut short")
    return [(key, at, size) for key, at, size, _ in struct.iter_unpack("<16sQII", table)]


class BegunPack:
    """A pack that is written part by part, and goes on after a cut: <out>.begun holds the header's place and the
    records as the translator lays them out, <out>.begun.json how much of it is whole. The programs go in the order of
    their keys, which is the pack's own, so the result is the one that a single start would have written."""

    def __init__(self, out, made_from):
        self.path, self.note, self.made_from = out + ".begun", out + ".begun.json", made_from
        note = read_stamp(self.note)
        whole = isinstance(note, dict) and note.get("made_from") == made_from and self.sound(note)
        self.done, self.index, self.size = (note["done"], note["index"], note["size"]) if whole else (0, [], 24)
        with open(self.path, "r+b" if whole else "wb") as f:
            f.truncate(self.size)  # (a part that was cut off while it was added goes; a new file gets its header's place)

    def sound(self, note):
        try:
            done, size, index = note["done"], note["size"], note["index"]
            return (isinstance(done, int) and done > 0 and size >= 24 and os.path.getsize(self.path) >= size and
                    all(len(bytes.fromhex(key)) == 16 and 24 <= at and at + length <= size for key, at, length in index))
        except (KeyError, TypeError, ValueError, OSError):
            return False

    def add(self, pack, programs):
        marker = pack_marker(pack)
        if marker is None:
            raise ValueError("shader translator completed without producing a valid pack")
        with open(pack, "rb") as f:
            count = struct.unpack("<8sIIQ", f.read(24))[2]
        with open(pack, "rb") as part, open(self.path, "r+b") as f:
            f.seek(self.size)
            for key, at, size in pack_index(pack, count):
                f.write(b"\0" * (-f.tell() % 8))
                self.index.append([key.hex(), f.tell(), size])
                part.seek(at)
                f.write(part.read(size))
            self.size = f.tell()
            f.flush()
            os.fsync(f.fileno())
        self.done += programs
        write_whole(self.note, json.dumps({"made_from": self.made_from, "done": self.done, "size": self.size, "index": self.index}))

    def finish(self, staged):
        with open(self.path, "r+b") as f:
            f.seek(self.size)
            f.write(b"\0" * (-self.size % 8))
            index = f.tell()
            for key, at, size in sorted(self.index):
                f.write(struct.pack("<16sQII", bytes.fromhex(key), at, size, 0))
            f.seek(0)
            f.write(struct.pack("<8sIIQ", b"TOADSPV1", 1, len(self.index), index))
        os.replace(self.path, staged)

    def discard(self):
        for path in (self.path, self.note, self.note + ".new"):
            if os.path.exists(path):
                os.remove(path)


def translate_parts(translator, jobs, out, staged, folder, part, options, made_from, move):
    """The jobs translated `part` programs at a time into `staged`, going on from what <out>.begun has. move: the job files are
    nobody's after this, and needn't be copied for each start."""
    with open(os.path.join(jobs, "jobs.tsv"), encoding="utf-8") as f:
        head, *lines = f.read().splitlines()
    lines.sort(key=lambda line: line.split("\t", 1)[0])
    begun = BegunPack(out, made_from)
    if begun.done:
        print(f"going on after {begun.done} of {len(lines)} shaders", flush=True)
    while begun.done < len(lines):
        now = lines[begun.done:begun.done + part]
        with tempfile.TemporaryDirectory(prefix="part-", dir=folder) as work:
            these, made = os.path.join(work, "jobs"), os.path.join(work, "part.pack")
            os.mkdir(these)
            for key in (line.split("\t", 1)[0] for line in now):
                for name in (f"code_{key}.bin", f"ctrl_{key}.bin"):
                    (os.replace if move else shutil.copyfile)(os.path.join(jobs, name), os.path.join(these, name))
            with open(os.path.join(these, "jobs.tsv"), "w", encoding="utf-8", newline="\n") as f:
                f.write("\n".join([head, *now]) + "\n")
            run(translator + ["--jobs", these, "--out", made, "--report", work] + options, quiet=True)
            begun.add(made, len(now))
        print(f"  {begun.done}/{len(lines)}", flush=True)
    begun.finish(staged)
    return begun


def same_translation(stamp, marker, inputs, jobs):
    """Whether the pack there came from this translator and these very jobs, whatever files they were taken from."""
    if marker is None or not isinstance(stamp, dict) or stamp.get("pack") != marker or stamp.get("jobs") != jobs:
        return False
    before = stamp.get("inputs")
    return isinstance(before, dict) and all(before.get(k) == inputs[k] for k in ("translator", "validator", "retry"))


def build_plan(a, work, out, translator_file, source):
    validator = validator_path(a)
    expected = pack_inputs(a, translator_file, source, validator)
    stamp = read_stamp(out + ".stamp")
    marker = pack_marker(out)
    reasons = []
    if a.force:
        reasons.append("rebuild requested")
    if marker is None:
        reasons.append("pack missing or its header is invalid")
    if not isinstance(stamp, dict) or not isinstance(stamp.get("inputs"), dict):
        reasons.append("build stamp missing or invalid")
    else:
        if marker != stamp.get("pack"):
            reasons.append("pack file identity differs from the build stamp")
        for field in expected.keys():
            if field == "translator" and not translator_file:
                continue
            if expected[field] != stamp["inputs"].get(field):
                reasons.append(f"{field} changed")
    if not translator_file:
        reasons.append("translator must be resolved before cache freshness can be confirmed")
    jobs = job_cache_path(work, source)
    jobs_cached = os.path.isfile(os.path.join(jobs, "jobs.tsv"))
    return {"up_to_date": not reasons, "pack": out, "work": work, "translator": translator_file,
            "validator": validator, "threads": a.threads, "jobs_cached": jobs_cached,
            "reuse_jobs": not a.clean and jobs_cached,
            "inputs": {name: len(files) for name, files in source["files"].items()}, "reasons": reasons}


def build_pack(a, work, out, translator, source):
    validator = validator_path(a)
    inputs = pack_inputs(a, translator[-1], source, validator)
    stamp_file = out + ".stamp"
    marker = pack_marker(out)
    before = read_stamp(stamp_file)
    force = getattr(a, "force", False)
    if not force and marker is not None and isinstance(before, dict) and before.get("inputs") == inputs and before.get("pack") == marker:
        print(f"{out} is up to date")
        return
    parent = os.path.dirname(out)
    os.makedirs(parent, exist_ok=True)
    with shader_jobs(a, work, source) as jobs, output_stage(Path(parent), ".shader-pack-") as folder:
        staged = folder / "shaders.pack"
        options = (["--spirv-val", validator] if validator else []) + (["--no-retry"] if a.no_retry else [])
        digest = jobs_digest(jobs, options)
        if not force and same_translation(before, marker, inputs, digest):
            check_source_stamp(a, source)
            stamp = folder / "stamp.json"
            with stamp.open("w", encoding="utf-8") as f:
                json.dump({"inputs": inputs, "jobs": digest, "pack": marker}, f, sort_keys=True)
            publish_staged(Path(parent).resolve(), folder, {os.path.basename(stamp_file): stamp})
            print(f"{out} holds these very shaders already")
            return
        options += ["--threads", str(a.threads)]
        begun = None
        if getattr(a, "part", 0):
            made_from = [digest, inputs["translator"], inputs["validator"]]
            if force:
                BegunPack(out, None).discard()
            begun = translate_parts(translator, jobs, out, staged, folder, a.part, options, made_from, a.clean)
        else:
            run(translator + ["--jobs", jobs, "--out", str(staged), "--report", work] + options)
        marker = pack_marker(staged)
        if marker is None:
            raise ValueError("shader translator completed without producing a valid pack")
        check_source_stamp(a, source)
        # On the storage itself before the stamp says so: the header alone is looked at later, and after a battery that
        # ended just now the rest may never have been written.
        with staged.open("r+b") as f:
            os.fsync(f.fileno())
        stamp = folder / "stamp.json"
        with stamp.open("w", encoding="utf-8") as f:
            json.dump({"inputs": inputs, "jobs": digest, "pack": marker}, f, sort_keys=True)
        try:
            publish_staged(Path(parent).resolve(), folder,
                           {os.path.basename(out): staged, os.path.basename(stamp_file): stamp})
        except PermissionError:
            raise ValueError(f"can't replace {out}: the game is probably running and has it open; close it and "
                             "run this again") from None
        if begun:
            begun.discard()


def main():
    for stream in (sys.stdout, sys.stderr):  # (a pipe on Windows takes the PC's code page: a folder named in other
        if hasattr(stream, "reconfigure"):   # letters ended the program. Its reader, the launcher, takes UTF-8.)
            stream.reconfigure(encoding="utf-8", errors="backslashreplace")
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--romfs", required=True)
    ap.add_argument("--exefs")
    ap.add_argument("--work", required=True)
    ap.add_argument("--out")
    ap.add_argument("--threads", type=int, default=2)
    ap.add_argument("--translator", help="a published shader_xlate executable: no .NET SDK, no build")
    ap.add_argument("--all-romfs", action="store_true", help="scan every RomFS file, not just the shader folders")
    ap.add_argument("--clean", action="store_true", help="remove the job directory once the pack is written")
    ap.add_argument("--part", type=int, default=0, metavar="PROGRAMS",
                    help="translate so many programs at a time and go on after a cut from what is done")
    ap.add_argument("--dotnet", default=shutil.which("dotnet") or "dotnet")
    ap.add_argument("--ryubing", help="an unpacked Ryubing source tree at the pinned commit, instead of downloading")
    ap.add_argument("--spirv-val")
    ap.add_argument("--no-retry", action="store_true")
    ap.add_argument("--force", action="store_true", help="translate again even when the existing pack is current")
    ap.add_argument("--plan", action="store_true", help="inspect build inputs and cache freshness without writing or downloading")
    ap.add_argument("--json", action="store_true", help="emit the build plan as JSON")
    a = ap.parse_args()
    if not os.path.isdir(a.romfs):
        ap.error(f"no RomFS directory at {a.romfs}")
    if a.exefs and not os.path.isdir(a.exefs):
        ap.error(f"no ExeFS directory at {a.exefs}")
    if not 1 <= a.threads <= (1 << 31) - 1:
        ap.error("--threads must be a positive 32-bit integer")
    if a.part < 0:
        ap.error("--part must be a number of programs")
    if a.json and not a.plan:
        ap.error("--json is available with --plan")
    work = os.path.realpath(a.work)
    if sa.inside_repository(work):
        sys.exit(f"the work folder holds game data and must be outside the repository: {work}")
    out = os.path.realpath(a.out) if a.out else os.path.join(work, "shaders.pack")
    if sa.inside_repository(out):
        sys.exit(f"the shader pack holds game data and must be outside the repository: {out}")
    # A step that fails says so in one line (the player sees it under the launcher's step), not as a traceback.
    try:
        source = source_stamp(a)
        if a.plan:
            translator_file = os.path.realpath(a.translator) if a.translator else None
            if translator_file and not os.path.isfile(translator_file):
                raise ValueError(f"no translator at {translator_file}")
            plan = build_plan(a, work, out, translator_file, source)
            if a.json:
                print(json.dumps(plan, indent=2))
            else:
                print(f"{out}: {'up to date' if plan['up_to_date'] else 'needs a build'}")
                for reason in plan["reasons"]:
                    print(f"  {reason}")
                print(f"  Translation jobs {'can be reused' if plan['reuse_jobs'] else 'need extraction'}")
            return
        os.makedirs(work, exist_ok=True)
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
        build_pack(a, work, out, translator, source)
    except (ValueError, RollbackFailure) as e:
        if a.plan and a.json:
            print(json.dumps({"up_to_date": False, "error": str(e)}))
            sys.exit(1)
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
    except MemoryError:
        sys.exit("out of memory while the game's shaders were read: close other programs and try again")
    except TimeoutError:
        sys.exit(f"downloading the translator's source ({RYUBING_URL}) stalled for a minute: try again, or pass --translator")
    except OSError as e:
        sys.exit(f"{e.filename or 'a file'}: {e.strerror or e}")


if __name__ == "__main__":
    main()
