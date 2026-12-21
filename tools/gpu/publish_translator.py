#!/usr/bin/env python3
"""Publish the shader translator as one self-contained, trimmed executable per platform, for the player kit.

  python tools/gpu/publish_translator.py --out <dir> [--rid win-x64 --rid linux-arm64 ...] [--dotnet <exe>]
         [--ryubing <source dir>] [--work <dir>]

Run by whoever builds the downloads (a machine with the .NET 10 SDK; every platform publishes from any host). It
writes <out>/<rid>/shader_xlate[.exe] and <out>/<rid>/LICENSES/ (Ryubing's licence, the bundled .NET runtime's
licence and third-party notices, and this project's notices),
and <out>/SHA256SUMS. The player kit ships the executable for its platform, and the player's build step runs
  python tools/gpu/build_shader_cache.py --translator <it> --romfs ... --work ...
(through `qilin shaders`, the kit's step; tools/player-kit/kit-shaders.sh puts it in the kit), so the player
needs no .NET at all. The executables hold no game data: only the translator and this tool.

macOS: the apphost is unsigned when published off a Mac. Apple Silicon runs only signed code, so the kit's
packaging signs it (codesign --sign - at least, or with the kit's identity) like its other binaries.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from tools.android_ndk import ndk_toolchain
from tools.staged_output import RollbackFailure, lock_output, output_stage, publish_staged
import build_shader_cache as bsc  # noqa: E402  (Ryubing download, patched copy)

RIDS = ("win-x64", "linux-x64", "linux-arm64", "osx-arm64", "osx-x64")
ANDROID_RID = "linux-bionic-arm64"


def runtime_licences(tool, rid):
    """The .NET runtime pack the publish just bundled (its version from the restore): its LICENSE.TXT and
    THIRD-PARTY-NOTICES.TXT, which go with every copy of the runtime's code."""
    assets = json.loads(Path(tool, "obj", "project.assets.json").read_text(encoding="utf-8"))
    packages = assets["project"]["restore"]["packagesPath"]
    name = f"Microsoft.NETCore.App.Runtime.NativeAOT.{rid}" if rid == ANDROID_RID else f"Microsoft.NETCore.App.Runtime.{rid}"
    for framework in assets["project"]["frameworks"].values():
        for dep in framework.get("downloadDependencies", []):
            if dep["name"].lower() == name.lower():
                folder = os.path.join(packages, name.lower(), dep["version"].strip("[]").split(",")[0].strip())
                files = [os.path.join(folder, f) for f in ("LICENSE.TXT", "THIRD-PARTY-NOTICES.TXT")]
                if all(os.path.isfile(f) for f in files):
                    return files
    for package in assets.get("libraries", {}):
        package_name, _, version = package.partition("/")
        if package_name.lower() == name.lower():
            folder = os.path.join(packages, package_name.lower(), version)
            files = [os.path.join(folder, f) for f in ("LICENSE.TXT", "THIRD-PARTY-NOTICES.TXT")]
            if all(os.path.isfile(f) for f in files):
                return files
    raise ValueError(f"no licence files of {name} in the restore of {tool}")


def executable_name(rid):
    return "shader_xlate.exe" if rid.startswith("win") else "shader_xlate"


def publish_targets(out, rids, dotnet, tool, ryubing, env, ndk_bin=None):
    out.mkdir(parents=True, exist_ok=True)
    with output_stage(out, ".shader-xlate-") as stage:
        targets = {}
        for rid in rids:
            built = stage / f"{rid}-build"
            publish = [dotnet, "publish", os.path.join(tool, "ShaderXlate.csproj"), "-c", "Release", "-r", rid,
                       "-m:2", "-nologo", "-v:q", f"-p:RyubingSrc={ryubing}", "-o", str(built)]
            build_env = env
            if rid == ANDROID_RID:
                publish.extend(("-p:PublishAot=true", "-p:DisableUnsupportedError=true",
                                "-p:PublishAotUsingRuntimePack=true", "-p:PublishSingleFile=false",
                                "-p:EnableCompressionInSingleFile=false"))
                build_env = dict(env, PATH=str(ndk_bin) + os.pathsep + env.get("PATH", ""))
            bsc.run(publish, env=build_env, cwd=ryubing)
            exe = executable_name(rid)
            source = built / exe
            if not source.is_file() or not source.stat().st_size:
                raise ValueError(f"{rid} did not produce {exe}")
            target = stage / rid
            licenses = target / "LICENSES"
            licenses.mkdir(parents=True)
            shutil.copy2(source, target / exe)
            shutil.copy2(Path(ryubing) / "LICENSE.txt", licenses / "Ryubing-LICENSE.txt")
            shutil.copy2(Path(bsc.REPO) / "THIRD-PARTY-NOTICES.md", licenses)
            dotnet_license, dotnet_notices = runtime_licences(tool, rid)
            shutil.copy2(dotnet_license, licenses / "dotnet-runtime-LICENSE.txt")
            shutil.copy2(dotnet_notices, licenses / "dotnet-runtime-THIRD-PARTY-NOTICES.txt")
            targets[rid] = target

        sums = []
        for rid in (*RIDS, ANDROID_RID):
            exe = executable_name(rid)
            directory = targets.get(rid, out / rid)
            source = directory / exe
            if not source.is_file() or directory.is_symlink() or source.is_symlink():
                continue
            with source.open("rb") as binary:
                digest = hashlib.file_digest(binary, "sha256").hexdigest()
            sums.append(f"{digest}  {rid}/{exe}")
        manifest = stage / "SHA256SUMS"
        manifest.write_text("\n".join(sums) + "\n", encoding="ascii", newline="\n")
        targets[manifest.name] = manifest
        publish_staged(out, stage, targets)
        for rid in rids:
            exe = executable_name(rid)
            print(f"{rid}/{exe}: {(out / rid / exe).stat().st_size >> 20} MiB")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", required=True)
    ap.add_argument("--rid", action="append", choices=RIDS + (ANDROID_RID,), help="default: all desktop targets")
    ap.add_argument("--dotnet", default=shutil.which("dotnet") or "dotnet")
    ap.add_argument("--ryubing", help="an unpacked Ryubing source tree at the pinned commit, instead of downloading")
    ap.add_argument("--work", help="download and build folder (default: <out>/.work)")
    ap.add_argument("--android-ndk", help="NDK r29 root, required for the Android Bionic ARM64 target")
    a = ap.parse_args()
    rids = tuple(dict.fromkeys(a.rid or RIDS))
    if ANDROID_RID in rids and not a.android_ndk:
        ap.error("--android-ndk is required for the Bionic target")

    out = Path(a.out).resolve()
    work = Path(a.work).resolve() if a.work else out / ".work"
    if any(work.is_relative_to(out / rid) for rid in rids):
        ap.error("the work folder must be outside the release folders being replaced")
    try:
        ndk_bin = ndk_toolchain(Path(a.android_ndk)) / "bin" if ANDROID_RID in rids else None
        if ndk_bin is not None and not ndk_bin.is_dir():
            raise ValueError(f"missing Android toolchain binaries under {ndk_bin}")
        out.mkdir(parents=True, exist_ok=True)
        with lock_output(out, ".translator-build.lock"):
            work.mkdir(parents=True, exist_ok=True)
            dotnet = os.path.abspath(a.dotnet) if os.path.exists(a.dotnet) else a.dotnet
            src = os.path.realpath(a.ryubing) if a.ryubing else bsc.fetch_ryubing(str(work))
            ryubing = bsc.patched_copy(src, str(work))
            tool = work / "shader_xlate"
            tool.mkdir(exist_ok=True)
            for source in (Path(bsc.HERE) / "shader_xlate").iterdir():
                if source.suffix in {".cs", ".csproj"}:
                    shutil.copy2(source, tool)
            env = dict(os.environ, DOTNET_CLI_TELEMETRY_OPTOUT="1", DOTNET_NOLOGO="1")
            subprocess.run([dotnet, "nuget", "list", "source"], env=env, cwd=ryubing, check=False)
            publish_targets(out, rids, dotnet, tool, ryubing, env, ndk_bin)
    except (OSError, ValueError, RollbackFailure, subprocess.CalledProcessError) as error:
        ap.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
