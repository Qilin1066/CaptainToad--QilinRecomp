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
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import build_shader_cache as bsc  # noqa: E402  (Ryubing download, patched copy)

RIDS = ("win-x64", "linux-x64", "linux-arm64", "osx-arm64", "osx-x64")
ANDROID_RID = "linux-bionic-arm64"


def runtime_licences(tool, rid):
    """The .NET runtime pack the publish just bundled (its version from the restore): its LICENSE.TXT and
    THIRD-PARTY-NOTICES.TXT, which go with every copy of the runtime's code."""
    assets = json.load(open(os.path.join(tool, "obj", "project.assets.json"), encoding="utf-8"))
    packages = assets["project"]["restore"]["packagesPath"]
    name = f"Microsoft.NETCore.App.Runtime.NativeAOT.{rid}" if rid == ANDROID_RID else f"Microsoft.NETCore.App.Runtime.{rid}"
    for framework in assets["project"]["frameworks"].values():
        for dep in framework.get("downloadDependencies", []):
            if dep["name"] == name:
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
    sys.exit(f"no licence files of {name} in the restore of {tool}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", required=True)
    ap.add_argument("--rid", action="append", choices=RIDS + (ANDROID_RID,), help="default: all desktop targets")
    ap.add_argument("--dotnet", default=shutil.which("dotnet") or "dotnet")
    ap.add_argument("--ryubing", help="an unpacked Ryubing source tree at the pinned commit, instead of downloading")
    ap.add_argument("--work", help="download and build folder (default: <out>/.work)")
    ap.add_argument("--android-ndk", help="NDK r29 root, required for the Android Bionic ARM64 target")
    a = ap.parse_args()
    if ANDROID_RID in (a.rid or ()):
        if not a.android_ndk:
            ap.error("--android-ndk is required for the Bionic target")
        root = os.path.realpath(a.android_ndk)
        props = os.path.join(root, "source.properties")
        if not os.path.isfile(props) or "Pkg.Revision = 29.0.14206865" not in open(props, encoding="utf-8").read():
            ap.error("use Android NDK r29.0.14206865")
        prebuilt = os.path.join(root, "toolchains", "llvm", "prebuilt")
        ndk_bins = [os.path.join(prebuilt, n, "bin") for n in os.listdir(prebuilt)
                    if os.path.isdir(os.path.join(prebuilt, n, "bin"))]
        if len(ndk_bins) != 1:
            ap.error("the NDK must contain exactly one host toolchain")
    out = os.path.realpath(a.out)
    work = os.path.realpath(a.work or os.path.join(out, ".work"))
    os.makedirs(work, exist_ok=True)
    if os.path.exists(a.dotnet):
        a.dotnet = os.path.abspath(a.dotnet)
    src = os.path.realpath(a.ryubing) if a.ryubing else bsc.fetch_ryubing(work)
    ryubing = bsc.patched_copy(src, work)
    tool = os.path.join(work, "shader_xlate")
    os.makedirs(tool, exist_ok=True)
    for f in os.listdir(os.path.join(bsc.HERE, "shader_xlate")):
        if f.endswith((".cs", ".csproj")):
            shutil.copy2(os.path.join(bsc.HERE, "shader_xlate", f), tool)
    env = dict(os.environ, DOTNET_CLI_TELEMETRY_OPTOUT="1", DOTNET_NOLOGO="1")
    sums = []
    # The sources restore will use (and any disabled): a failed restore on a new machine starts here.
    subprocess.run([a.dotnet, "nuget", "list", "source"], env=env, cwd=ryubing, check=False)
    for rid in a.rid or RIDS:
        dest = os.path.join(out, rid)
        shutil.rmtree(dest, ignore_errors=True)
        publish = [a.dotnet, "publish", os.path.join(tool, "ShaderXlate.csproj"), "-c", "Release", "-r", rid,
                   "-m:2", "-nologo", "-v:q", f"-p:RyubingSrc={ryubing}", "-o", dest]
        build_env = env
        if rid == ANDROID_RID:
            publish.extend(("-p:PublishAot=true", "-p:DisableUnsupportedError=true",
                            "-p:PublishAotUsingRuntimePack=true", "-p:PublishSingleFile=false",
                            "-p:EnableCompressionInSingleFile=false"))
            build_env = dict(env, PATH=ndk_bins[0] + os.pathsep + env["PATH"])
        bsc.run(publish, env=build_env, cwd=ryubing)
        exe = "shader_xlate.exe" if rid.startswith("win") else "shader_xlate"
        for f in os.listdir(dest):  # the single file and nothing else
            if f != exe:
                p = os.path.join(dest, f)
                shutil.rmtree(p) if os.path.isdir(p) else os.remove(p)
        lic = os.path.join(dest, "LICENSES")
        os.makedirs(lic)
        shutil.copy2(os.path.join(ryubing, "LICENSE.txt"), os.path.join(lic, "Ryubing-LICENSE.txt"))
        shutil.copy2(os.path.join(bsc.REPO, "THIRD-PARTY-NOTICES.md"), lic)
        dotnet_licence, dotnet_notices = runtime_licences(tool, rid)
        shutil.copy2(dotnet_licence, os.path.join(lic, "dotnet-runtime-LICENSE.txt"))
        shutil.copy2(dotnet_notices, os.path.join(lic, "dotnet-runtime-THIRD-PARTY-NOTICES.txt"))
        digest = hashlib.sha256(open(os.path.join(dest, exe), "rb").read()).hexdigest()
        sums.append(f"{digest}  {rid}/{exe}")
        print(f"{rid}/{exe}: {os.path.getsize(os.path.join(dest, exe)) >> 20} MiB")
    with open(os.path.join(out, "SHA256SUMS"), "w", newline="\n") as f:
        f.write("\n".join(sums) + "\n")


if __name__ == "__main__":
    main()
