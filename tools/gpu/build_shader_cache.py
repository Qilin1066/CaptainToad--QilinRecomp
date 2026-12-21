#!/usr/bin/env python3
"""Build the shader pack: every Maxwell program of the player's game translated to SPIR-V, ahead of time.

  python tools/gpu/build_shader_cache.py --romfs <dir> [--exefs <dir>] --work <dir> [--out <pack>]
         [--threads 2] [--translator <exe> | --dotnet <exe> [--ryubing <source dir>]] [--spirv-val <exe>]
         [--all-romfs] [--clean] [--force | --plan [--json]]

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
from pathlib import Path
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
sys.path.insert(0, REPO)
sys.path.insert(0, os.path.dirname(HERE))  # The installed kit has its own tools/staged_output.py.
from tools.staged_output import RollbackFailure, output_stage, publish_staged  # noqa: E402

# The translator's source: Ryubing (MIT), the maintained continuation of Ryujinx.
RYUBING_COMMIT = "c2c26dee1a1af592e254baecc0bb7322b2f31ca8"
RYUBING_REPOSITORY = "https://git.ryujinx.app/projects/Ryubing"
RYUBING_URL = f"{RYUBING_REPOSITORY}/archive/{RYUBING_COMMIT}.tar.gz"
RYUBING_SHA256 = "05787323c73f35489831bbfcb1555ea521c4880957665e796cb33bb3862ee1aa"
PROJECTS = ("Ryujinx.Graphics.Shader", "Ryujinx.Common", "Spv.Generator")
ROOT_FILES = ("Directory.Build.props", "Directory.Packages.props", "nuget.config", "global.json", "LICENSE.txt")


def run(cmd, **kw):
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
                with urllib.request.urlopen(RYUBING_URL, timeout=60) as response, (stage / "download").open("wb") as file:
                    shutil.copyfileobj(response, file)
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
    return {"up_to_date": not reasons, "pack": out, "work": work, "translator": translator_file,
            "validator": validator, "threads": a.threads, "jobs_cached": os.path.isfile(os.path.join(jobs, "jobs.tsv")),
            "reuse_jobs": not a.clean and os.path.isfile(os.path.join(jobs, "jobs.tsv")),
            "inputs": {name: len(files) for name, files in source["files"].items()}, "reasons": reasons}


def build_pack(a, work, out, translator, source):
    validator = validator_path(a)
    inputs = pack_inputs(a, translator[-1], source, validator)
    stamp_file = out + ".stamp"
    marker = pack_marker(out)
    if not getattr(a, "force", False) and marker is not None and read_stamp(stamp_file) == {"inputs": inputs, "pack": marker}:
        print(f"{out} is up to date")
        return
    parent = os.path.dirname(out)
    os.makedirs(parent, exist_ok=True)
    with shader_jobs(a, work, source) as jobs, output_stage(Path(parent), ".shader-pack-") as folder:
        staged = folder / "shaders.pack"
        cmd = translator + ["--jobs", jobs, "--out", str(staged), "--threads", str(a.threads), "--report", work]
        if validator:
            cmd += ["--spirv-val", validator]
        if a.no_retry:
            cmd.append("--no-retry")
        run(cmd)
        marker = pack_marker(staged)
        if marker is None:
            raise ValueError("shader translator completed without producing a valid pack")
        stamp = folder / "stamp.json"
        with stamp.open("w", encoding="utf-8") as f:
            json.dump({"inputs": inputs, "pack": marker}, f, sort_keys=True)
        try:
            publish_staged(Path(parent).resolve(), folder,
                           {os.path.basename(out): staged, os.path.basename(stamp_file): stamp})
        except PermissionError:
            raise ValueError(f"can't replace {out}: the game is probably running and has it open; close it and "
                             "run this again") from None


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
    if a.json and not a.plan:
        ap.error("--json is available with --plan")
    work = os.path.realpath(a.work)
    sys.path.insert(0, HERE)
    import shader_archives as sa  # noqa: E402
    if sa.inside_repository(work):
        sys.exit(f"the work folder holds game data and must be outside the repository: {work}")
    out = os.path.realpath(a.out) if a.out else os.path.join(work, "shaders.pack")
    if sa.inside_repository(out):
        sys.exit(f"the shader pack holds game data and must be outside the repository: {out}")
    # A step that fails says so in one line (the player sees it under the launcher's step), not as a traceback.
    try:
        source = source_stamp(a, sa.SHADER_DIRS)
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
    except TimeoutError:
        sys.exit(f"downloading the translator's source ({RYUBING_URL}) stalled for a minute: try again, or pass --translator")
    except OSError as e:
        sys.exit(f"{e.filename or 'a file'}: {e.strerror or e}")


if __name__ == "__main__":
    main()
