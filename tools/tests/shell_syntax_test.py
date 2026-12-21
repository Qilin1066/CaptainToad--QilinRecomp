"""Parse every shell script in the repository with sh -n and bash -n.

The scripts run as /bin/sh (dash, or bash in POSIX mode) when started
directly, and as bash when a player types `bash tools/<script>.sh`: bash
reads a quote inside ${...} as opening one even within double quotes, which
once broke a build script under bash only (Simpsons Road Rage's). A script
whose first line names bash is read by bash alone (dash would refuse what
bash allows it). Files shared with the other ports (tools/shared/manifest.json,
where there is one) are checked in their master's repository, not here.
Skipped (exit 77) where neither shell runs (a Windows machine without Git's
bash).
"""
import json
import os
import pathlib
import shutil
import subprocess
import sys

root = pathlib.Path(__file__).resolve().parents[2]


def shared_paths():
    manifest = root / "tools" / "shared" / "manifest.json"
    if not manifest.is_file():
        return []
    groups = json.loads(manifest.read_text(encoding="utf-8")).get("groups", {})
    return [p for group in groups.values() for p in group.get("paths", [])]


def listed_scripts():
    # The scripts git knows (no build folders' copies); where git can't say
    # (a source archive), the ones under tools/ and at the top.
    try:
        out = subprocess.run(["git", "-C", str(root), "ls-files", "-z", "--cached", "--others", "--exclude-standard", "--", "*.sh"],
                             capture_output=True, timeout=60, check=True).stdout
        names = [os.fsdecode(n) for n in out.split(b"\0") if n]
        if names:
            return names
    except (OSError, subprocess.SubprocessError):
        pass
    found = list(root.glob("*.sh")) + list(root.glob("tools/**/*.sh"))
    return [p.relative_to(root).as_posix() for p in found]


def candidates(shell):
    yield shutil.which(shell)
    # On Windows, Git's own sh and bash (Git\usr\bin), found from git.exe
    # (Git\cmd or Git\bin) when they aren't on PATH, as from a PowerShell.
    git = shutil.which("git")
    if git:
        git_path = pathlib.Path(git).resolve()
        for top in git_path.parents[1:3]:
            yield str(top / "usr" / "bin" / f"{shell}.exe")


def shell_env():
    startup = {"BASH_ENV", "ENV", "SHELLOPTS", "BASHOPTS"}
    return {name: value for name, value in os.environ.items() if name.upper() not in startup}


def find_shell(shell, env):
    for path in dict.fromkeys(candidates(shell)):
        if path and pathlib.Path(path).is_file():
            try:
                # System32's bash launcher may be installed even when WSL cannot start.
                probe = subprocess.run([path, "-c", "true"], capture_output=True, timeout=10, env=env)
            except (OSError, subprocess.TimeoutExpired):
                continue
            if probe.returncode == 0:
                return path
    return None


def main():
    shared = shared_paths()
    scripts = sorted({
        name for name in listed_scripts()
        if not name.startswith("third_party/") and (root / name).is_file()
        and not any(name == p or (p.endswith("/") and name.startswith(p)) for p in shared)
    })
    if not scripts:
        print("no shell scripts in this source tree")
        return 77
    env = shell_env()
    shells = {name: path for name in ("sh", "bash") if (path := find_shell(name, env))}
    failed = []
    parsed = skipped = checks = 0
    for name in scripts:
        with (root / name).open("rb") as file:
            first = file.readline()
        readers = ("bash",) if first.startswith(b"#!") and b"bash" in first else ("sh", "bash")
        available = [shell for shell in readers if shell in shells]
        if not available:
            skipped += 1
            continue
        parsed += 1
        for shell in available:
            checks += 1
            try:
                result = subprocess.run([shells[shell], "-n", (root / name).as_posix()], capture_output=True,
                                        encoding="utf-8", errors="replace", timeout=30, env=env)
            except (OSError, subprocess.TimeoutExpired) as exc:
                failed.append(f"{name} ({shell}): {exc}")
                continue
            if result.returncode != 0:
                failed.append(f"{name} ({shell}): {result.stderr.strip()}")
    for line in failed:
        print(line)
    print(f"{parsed} scripts checked in {checks} shell runs, {skipped} skipped, {len(failed)} failures")
    if failed:
        return 1
    return 0 if parsed else 77


if __name__ == "__main__":
    sys.exit(main())
