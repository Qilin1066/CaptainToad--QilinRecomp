"""Inspect and copy input profiles for isolated replays."""

import fnmatch
import os
import shutil
import stat
from contextlib import contextmanager
from pathlib import Path


SAVE_ROOTS = frozenset({
    "save", "save.new", "save.old", "save.tmp", "save.work", "save.work.previous",
    "save-import", "save-import.previous", "save-import.incoming", "save-import.done", "save-import.txt",
    "captaintoad.ini",
})


def ignored(profile: Path, save_only: bool):
    def exclude(directory, names):
        root = Path(directory) == profile
        return [name for name in names if fnmatch.fnmatch(name, "*.log") or fnmatch.fnmatch(name, "*.lock")
                or (save_only and root and os.path.normcase(name) not in SAVE_ROOTS)]
    return exclude


def profile_stats(profile: Path, save_only: bool, max_bytes: int | None = None) -> dict:
    excluded = ignored(profile, save_only)
    pending = [profile]
    totals = {"files": 0, "folders": 0, "bytes": 0}
    while pending:
        folder = pending.pop()
        with os.scandir(folder) as entries:
            for entry in entries:
                if excluded(folder, [entry.name]):
                    continue
                info = entry.stat(follow_symlinks=False)
                if entry.is_symlink() or getattr(info, "st_file_attributes", 0) & getattr(stat, "FILE_ATTRIBUTE_REPARSE_POINT", 0):
                    raise ValueError(f"profile entry is redirected: {entry.path}")
                if stat.S_ISDIR(info.st_mode):
                    pending.append(Path(entry.path))
                    totals["folders"] += 1
                elif stat.S_ISREG(info.st_mode):
                    totals["files"] += 1
                    totals["bytes"] += info.st_size
                    if max_bytes is not None and totals["bytes"] > max_bytes:
                        raise ValueError(f"profile copy exceeds the {max_bytes}-byte budget")
                else:
                    raise ValueError(f"profile entry is not a regular file or folder: {entry.path}")
    return totals


@contextmanager
def limited_profile_file(source):
    # Open the named regular file without following a link on platforms providing O_NOFOLLOW.
    flags = os.O_RDONLY | getattr(os, "O_BINARY", 0) | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_NONBLOCK", 0)
    with os.fdopen(os.open(source, flags), "rb") as file:
        if not stat.S_ISREG(os.fstat(file.fileno()).st_mode):
            raise ValueError(f"profile entry changed type: {source}")
        yield file


def copy_replay_profile(profile: Path, destination: Path, save_only: bool, max_bytes: int | None):
    exclude = ignored(profile, save_only)
    if not save_only and max_bytes is None:
        shutil.copytree(profile, destination, ignore=exclude)
        return
    profile_stats(profile, save_only, max_bytes)
    written = 0

    def copy_file(source, target):
        nonlocal written
        with limited_profile_file(source) as incoming, open(target, "xb") as outgoing:
            while block := incoming.read(65536):
                written += len(block)
                if max_bytes is not None and written > max_bytes:
                    raise ValueError(f"profile copy exceeds the {max_bytes}-byte budget")
                outgoing.write(block)
        shutil.copystat(source, target, follow_symlinks=False)
        return target

    shutil.copytree(profile, destination, ignore=exclude, symlinks=True, copy_function=copy_file)
    profile_stats(destination, save_only, max_bytes)
