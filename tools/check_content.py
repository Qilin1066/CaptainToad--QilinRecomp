"""Refuse files that look like game content, keys or generated game code.

Runs in CI on every push and pull request; locally, `python tools/check_content.py --staged`
before a commit (as a pre-commit hook, if you add one). By default it checks tracked files and unignored new
files in the working tree. With --staged it checks the versions in the Git index.
Use --revision to check a committed tree and --json to report violations by path.

Standard library only, so it runs before any environment is set up.
"""

import argparse
import json
import os
import re
import subprocess
import sys
from pathlib import Path, PurePosixPath

MAX_BYTES = 1024 * 1024

# Switch containers, executables and game data formats.
BLOCKED_SUFFIXES = {
    ".xci", ".xcz", ".nsp", ".nsz", ".nca", ".ncz", ".tik", ".cert",
    ".nso", ".nro", ".nrr", ".npdm", ".keys",
    ".bfres", ".bntx", ".bnsh", ".bfsha", ".sarc", ".szs", ".zs", ".pack", ".byml", ".byaml",
    ".bgyml", ".msbt", ".bars", ".bwav", ".bfwav", ".bfstm", ".bfstp", ".bfwsd", ".bfsar",
    ".bfseq", ".bfbnk", ".bfwar", ".bfgrp", ".bfttf",
    ".bfotf", ".bffnt", ".bflyt", ".bflan", ".bflim", ".sharcb", ".ptcl", ".webm", ".mp4", ".gsh",
}

# ExeFS modules carry no extension.
BLOCKED_NAMES = {"main", "sdk", "rtld", "subsdk0", "subsdk1", "main.npdm"}

# Written by the code generator into every file it emits.
GENERATED_MARKER = "QILIN_SWITCH_" + "GENERATED_FROM_GAME_CODE"

# A prod.keys / title.keys line: name containing key, kek or seed, then hex.
KEY_LINE = re.compile(
    r"^\s*[A-Za-z0-9_]*(key|kek|seed)[A-Za-z0-9_]*\s*=\s*[0-9A-Fa-f]{32,}\s*$",
    re.MULTILINE | re.IGNORECASE,  # (HEADER_KEY = ... too)
)
# A title.keys line: a rights ID, then its title key.
TITLE_KEY_LINE = re.compile(r"^\s*[0-9A-Fa-f]{32}\s*=\s*[0-9A-Fa-f]{32}\s*$", re.MULTILINE)


def git_output(args: list[str], root: Path | None = None, request: bytes | None = None) -> bytes:
    return subprocess.run(["git", "--no-replace-objects", *args], cwd=root, input=request,
                          check=True, capture_output=True).stdout


def list_files(staged: bool, root: Path | None = None) -> list[PurePosixPath]:
    if staged:
        args = ["diff", "--cached", "--name-only", "--diff-filter=ACMRT", "-z"]
    else:
        # Tracked files plus untracked ones that are not ignored: everything a commit could pick up.
        args = ["ls-files", "-z", "--cached", "--others", "--exclude-standard"]
    return list(dict.fromkeys(PurePosixPath(os.fsdecode(p)) for p in git_output(args, root).split(b"\0") if p))


def filename_problems(path: Path) -> list[str]:
    found = []
    if path.suffix.lower() in BLOCKED_SUFFIXES:
        found.append(f"blocked file type {path.suffix}")
    if path.name.lower() in BLOCKED_NAMES:
        found.append("name of a Switch executable module")
    return found


def content_problems(data: bytes) -> list[str]:
    found = []
    encoding = "utf-16" if data.startswith((b"\xff\xfe", b"\xfe\xff")) else "utf-8-sig"
    text = data.decode(encoding, errors="ignore")
    if GENERATED_MARKER.encode() in data or (encoding == "utf-16" and GENERATED_MARKER in text):
        found.append("generated from game code")
    if KEY_LINE.search(text):
        found.append("contains a key in prod.keys format")
    if TITLE_KEY_LINE.search(text):
        found.append("contains a title key in title.keys format")
    return found


def size_problem(size: int) -> str:
    return f"{size // 1024} KiB, over the {MAX_BYTES // 1024} KiB limit"


def problems_for(path: Path, allow_large: bool = False) -> list[str]:
    """Toolchain binaries above the size limit can be checked just for the generated marker."""
    found = filename_problems(path)
    if path.is_symlink():
        return found + content_problems(os.fsencode(os.readlink(path)))
    if not path.is_file():
        return found
    with path.open("rb") as file:
        size = os.fstat(file.fileno()).st_size
        if size <= MAX_BYTES:
            data = file.read(MAX_BYTES + 1)
            return found + ([size_problem(len(data))] if len(data) > MAX_BYTES else content_problems(data))
        if not allow_large:
            return found + [size_problem(size)]
        marker = GENERATED_MARKER.encode()
        tail = b""
        while block := file.read(MAX_BYTES):
            data = tail + block
            if marker in data:
                found.append("generated from game code")
                break
            tail = data[1 - len(marker):]
    return found


def batch_blobs(root: Path, sizes: dict[bytes, int]) -> dict[bytes, list[str]]:
    scanned = {}
    # Keep each command's raw response bounded even on an unusually large staged change.
    batch, total = {}, 0

    def scan():
        data = git_output(["cat-file", "--batch"], root, b"\n".join(batch) + b"\n")
        offset = 0
        for blob, size in batch.items():
            header = data.find(b"\n", offset)
            end = header + 1 + size
            if (header < 0 or data[offset:header] != b"%s blob %d" % (blob, size) or
                    end >= len(data) or data[end] != 10):
                raise ValueError("unexpected Git blob response")
            scanned[blob] = content_problems(data[header + 1:end])
            offset = end + 1
        if offset != len(data):
            raise ValueError("unexpected extra Git blob content")

    for blob, size in sizes.items():
        if size > MAX_BYTES:
            scanned[blob] = [size_problem(size)]
            continue
        if batch and total + size > 4 * MAX_BYTES:
            scan()
            batch.clear()
            total = 0
        batch[blob] = size
        total += size
    if batch:
        scan()
    return scanned


def snapshot_results(paths: list[Path], entries: dict, root: Path) -> dict[Path, list[str]]:
    names = [path.as_posix() for path in paths]
    if any(name not in entries for name in names):
        raise ValueError("selected names are missing from the Git snapshot")
    # Submodule commits have no file blobs in this repository.
    requested = dict.fromkeys(entries[name][1] for name in names if entries[name][0] != b"160000")
    sizes = {}
    if requested:
        reply = git_output(["cat-file", "--batch-check"], root, b"\n".join(requested) + b"\n").splitlines()
        for row in reply:
            blob, kind, size = row.split()
            if kind != b"blob" or blob not in requested:
                raise ValueError("unexpected Git object type")
            sizes[blob] = int(size)
        if sizes.keys() != requested.keys():
            raise ValueError("missing Git blob")
    scanned = batch_blobs(root, sizes)
    return {path: filename_problems(path) + scanned.get(entries[path.as_posix()][1], []) for path in paths}


def staged_results(paths: list[Path], root: Path) -> dict[Path, list[str]]:
    if not paths:
        return {}
    # Use object names from one index snapshot. Working-tree contents are irrelevant here.
    entries = {}
    for row in git_output(["ls-files", "--stage", "-z"], root).split(b"\0"):
        if not row:
            continue
        meta, name = row.split(b"\t", 1)
        mode, blob, stage = meta.split()
        if stage == b"0":
            entries[os.fsdecode(name)] = (mode, blob)
    return snapshot_results(paths, entries, root)


def revision_entries(revision: str, root: Path) -> dict:
    tree_id = git_output(["rev-parse", "--verify", "--end-of-options", f"{revision}^{{tree}}"], root).strip()
    entries = {}
    for row in git_output(["ls-tree", "-rz", "--full-tree", tree_id.decode("ascii")], root).split(b"\0"):
        if not row:
            continue
        meta, name = row.split(b"\t", 1)
        mode, _, blob = meta.split()
        entries[os.fsdecode(name)] = (mode, blob)
    return entries


def staged_problems(path: Path, root: Path) -> list[str]:
    return staged_results([path], root)[path]


def select_paths(paths: list[PurePosixPath], requested: list[str]) -> list[PurePosixPath]:
    if not requested:
        return paths
    selected = set()
    for name in requested:
        prefix = PurePosixPath(name)
        if not name or prefix.is_absolute() or ".." in prefix.parts or "\\" in name:
            raise ValueError(f"expected a repo-relative path using forward slashes: {name!r}")
        matches = [file for file in paths if file.is_relative_to(prefix)]
        if not matches:
            raise ValueError(f"no files in the selected snapshot match {name!r}")
        selected.update(matches)
    return [file for file in paths if file in selected]


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--staged", action="store_true", help="check staged files only")
    source.add_argument("--revision", help="check the complete tree of a Git revision")
    parser.add_argument("--path", action="append", default=[], help="check this repo-relative file or directory (repeatable)")
    parser.add_argument("--json", action="store_true", help="write inspection results without excerpts of file contents")
    parser.add_argument("--summary", action="store_true", help="print the number of checked files and violations")
    args = parser.parse_args(argv)

    mode = "staged" if args.staged else "revision" if args.revision is not None else "working_tree"

    def report_failure(message):
        if args.json:
            print(json.dumps({"passed": False, "source": mode, "error": message, "violations": []}))
        else:
            print(message, file=sys.stderr)
        return 1

    try:
        root = Path(os.fsdecode(git_output(["rev-parse", "--show-toplevel"]).rstrip(b"\r\n")))
    except (OSError, subprocess.CalledProcessError):
        return report_failure("Could not list files. Run this check in the project's Git checkout.")

    try:
        if args.revision is not None:
            entries = revision_entries(args.revision, root)
            paths = select_paths([PurePosixPath(name) for name in entries], args.path)
            staged = snapshot_results(paths, entries, root)
        else:
            paths = select_paths(list_files(args.staged, root), args.path)
        if args.staged:
            staged = staged_results(paths, root)
    except (OSError, subprocess.CalledProcessError, ValueError) as error:
        return report_failure(str(error) if isinstance(error, ValueError) else
                              "Could not inspect the selected Git snapshot.")

    violations = []
    for path in paths:
        try:
            problems = staged[path] if mode != "working_tree" else problems_for(root / path)
        except (OSError, subprocess.CalledProcessError, ValueError):
            problems = ["could not inspect this file"]
        if problems:
            violations.append({"path": path.as_posix(), "problems": problems})
    if args.json:
        print(json.dumps({"passed": not violations, "source": mode, "revision": args.revision,
                          "checked_files": len(paths), "violations": violations}, indent=2))
        return int(bool(violations))
    for violation in violations:
        for problem in violation["problems"]:
            print(f"{violation['path']}: {problem}")
    if args.summary:
        print(f"{len(paths)} files checked, {len(violations)} paths with violations.")
    if violations:
        print("\nGame content, keys and generated game code never go into the repository.")
        print('See README.md, "Game files".')
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
