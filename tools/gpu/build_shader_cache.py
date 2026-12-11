#!/usr/bin/env python3
"""Build the shader pack: every Maxwell program of the player's game translated to SPIR-V, ahead of time.

  python tools/gpu/build_shader_cache.py --romfs <dir> [--exefs <dir>] --work <dir> [--out <pack>]
         [--threads 2] [--dotnet <exe>] [--ryubing <source dir>] [--spirv-val <exe>]

Steps, each skipped when its output is already there and newer than its inputs:
  1. the Ryubing source at the pinned commit (downloaded and checked against its SHA-256, or --ryubing);
  2. a copy of the three projects the translator needs, with tools/gpu/shader_xlate/patches/*.patch applied
     (git apply; the download itself is never modified);
  3. the translator tool (dotnet build, Release) from tools/gpu/shader_xlate;
  4. the job directory: tools/gpu/shader_archives.py over the RomFS (and the ExeFS NSOs);
  5. shader_xlate over the jobs: <work>/shaders.pack (or --out), results.tsv and summary.txt.

This runs where the game is installed (the player kit's build step), because the shaders are the player's game
data: neither the jobs nor the pack ever enter the repository. The runtime reads the pack and needs no .NET.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import subprocess
import sys
import tarfile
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
    if os.path.isfile(os.path.join(dest, "LICENSE.txt")):
        return dest
    archive = os.path.join(work, f"ryubing-{RYUBING_COMMIT[:10]}.tar.gz")
    if not os.path.isfile(archive):
        print(f"downloading {RYUBING_URL}", flush=True)
        with urllib.request.urlopen(RYUBING_URL) as r, open(archive + ".part", "wb") as f:
            shutil.copyfileobj(r, f)
        os.replace(archive + ".part", archive)
    digest = hashlib.sha256(open(archive, "rb").read()).hexdigest()
    if digest != RYUBING_SHA256:
        sys.exit(f"{archive}: SHA-256 {digest}, expected {RYUBING_SHA256}")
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
            t.extract(m, dest, filter="data")
    return dest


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


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--romfs", required=True)
    ap.add_argument("--exefs")
    ap.add_argument("--work", required=True)
    ap.add_argument("--out")
    ap.add_argument("--threads", type=int, default=2)
    ap.add_argument("--dotnet", default=shutil.which("dotnet") or "dotnet")
    ap.add_argument("--ryubing", help="an unpacked Ryubing source tree at the pinned commit, instead of downloading")
    ap.add_argument("--spirv-val")
    ap.add_argument("--no-retry", action="store_true")
    a = ap.parse_args()
    work = os.path.realpath(a.work)
    if os.path.commonpath((work, REPO)) == REPO:
        sys.exit(f"the work folder holds game data and must be outside the repository: {work}")
    os.makedirs(work, exist_ok=True)
    if os.path.exists(a.dotnet):
        a.dotnet = os.path.abspath(a.dotnet)
    src = os.path.realpath(a.ryubing) if a.ryubing else fetch_ryubing(work)
    ryubing = patched_copy(src, work)
    dll = build_tool(a.dotnet, ryubing, work)
    jobs = os.path.join(work, "jobs")
    if not os.path.isfile(os.path.join(jobs, "jobs.tsv")):
        cmd = [sys.executable, os.path.join(HERE, "shader_archives.py"), "extract", a.romfs, jobs]
        run(cmd + (["--exefs", a.exefs] if a.exefs else []))
    out = os.path.realpath(a.out) if a.out else os.path.join(work, "shaders.pack")
    cmd = [a.dotnet, dll, "--jobs", jobs, "--out", out, "--threads", str(a.threads), "--report", work]
    if a.spirv_val:
        cmd += ["--spirv-val", a.spirv_val]
    if a.no_retry:
        cmd.append("--no-retry")
    run(cmd)


if __name__ == "__main__":
    main()
