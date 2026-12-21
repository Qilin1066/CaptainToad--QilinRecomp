"""Publish staged build outputs and restore existing outputs on failure."""

from contextlib import contextmanager
from pathlib import Path
import errno
import os
import shutil
import stat
import tempfile
import time

_PUBLICATION_LOCK = ".qilin-publish.lock"

if os.name == "nt":
    import msvcrt
else:
    import fcntl


class RollbackFailure(RuntimeError):
    """The staging directory must remain because it holds a previous release."""


@contextmanager
def lock_output(out, name):
    """Hold a process-wide advisory lock for an output folder's operation."""
    path = out / name
    if path.is_symlink():
        raise ValueError(f"lock path must be a regular file: {path}")
    flags = os.O_CREAT | os.O_RDWR | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_NONBLOCK", 0)
    fd = os.open(path, flags, 0o600)
    try:
        if not stat.S_ISREG(os.fstat(fd).st_mode):
            raise ValueError(f"lock path must be a regular file: {path}")
        for attempt in range(20):
            try:
                if os.name == "nt":
                    msvcrt.locking(fd, msvcrt.LK_NBLCK, 1)
                else:
                    fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except OSError as error:
                if error.errno not in (errno.EACCES, errno.EAGAIN, errno.EDEADLK):
                    raise
                if attempt == 19:
                    raise ValueError(f"another build is using {out} ({name})") from error
                time.sleep(0.05)
        yield
    finally:
        os.close(fd)


def publish_staged(out, stage, targets):
    """Install staged files or directories. A None source removes an obsolete regular file."""
    with lock_output(out, _PUBLICATION_LOCK):
        replace_targets(out, stage, targets)


def replace_targets(out, stage, targets):
    names = set()
    sources = set()
    for name, source in targets.items():
        normalized = os.path.normcase(name)
        if not name or Path(name).name != name or name in (".", "..") or normalized == _PUBLICATION_LOCK:
            raise ValueError(f"invalid release output name: {name!r}")
        if normalized in names:
            raise ValueError(f"duplicate release output name: {name!r}")
        names.add(normalized)
        target = out / name
        if target.is_symlink() or target.resolve().parent != out:
            raise ValueError(f"refusing to replace a redirected release path: {target}")
        if source is None:
            if target.exists() and not target.is_file():
                raise ValueError(f"unexpected file type at {target}")
            continue
        resolved = source.resolve()
        if source.is_symlink() or resolved == stage or not resolved.is_relative_to(stage):
            raise ValueError(f"release source is outside staging: {source}")
        if resolved in sources:
            raise ValueError(f"duplicate staged output: {source}")
        sources.add(resolved)
        if not (source.is_file() or source.is_dir()):
            raise ValueError(f"missing staged output: {source}")
        if target.exists():
            same_type = target.is_dir() if source.is_dir() else target.is_file()
            if not same_type:
                raise ValueError(f"unexpected file type at {target}")
    for source in sources:
        if any(parent in sources for parent in source.parents):
            raise ValueError(f"staged output is inside another staged output: {source}")

    previous, rejected = stage / "previous", stage / "rejected"
    previous.mkdir()
    rejected.mkdir()
    installed, saved = [], []
    try:
        for name, source in targets.items():
            target = out / name
            if target.exists():
                target.replace(previous / name)
                saved.append(name)
            if source is not None:
                source.replace(target)
                installed.append(name)
    except BaseException as original:
        failures = {}
        for name in reversed(installed):
            try:
                (out / name).replace(rejected / name)
            except BaseException as error:
                failures[name] = str(error)
        for name in reversed(saved):
            try:
                (previous / name).replace(out / name)
                failures.pop(name, None)
            except BaseException as error:
                failures[name] = str(error)
        if failures:
            details = "; ".join(f"{name}: {error}" for name, error in failures.items())
            raise RollbackFailure(f"could not restore the previous release: {details}; files retained in {stage}") from original
        raise


@contextmanager
def output_stage(out, prefix):
    out = out.resolve()
    stage = Path(tempfile.mkdtemp(dir=out, prefix=prefix)).resolve()
    if stage.parent != out:
        raise ValueError(f"staging path is outside the output folder: {stage}")
    try:
        yield stage
    except RollbackFailure:
        raise
    except BaseException:
        shutil.rmtree(stage, ignore_errors=True)
        raise
    else:
        shutil.rmtree(stage)
