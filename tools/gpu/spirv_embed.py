"""Common checks for compiling and embedding the project's shaders."""
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import tempfile


def find_program(name, *defaults):
    for candidate in (name,) if name else defaults:
        if Path(candidate).is_file():
            return str(Path(candidate).resolve())
        resolved = shutil.which(candidate)
        if resolved:
            return resolved
    raise ValueError(f"cannot find {name or ' or '.join(defaults)}")


def run_tool(command, what):
    result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            encoding="utf-8", errors="replace", check=False)
    if result.returncode:
        detail = result.stdout.strip()
        raise ValueError(f"{what} failed (exit {result.returncode})" + (f"\n{detail}" if detail else ""))


def compile_shader(tool, source, destination, target, *flags):
    run_tool([tool, "-V", "--target-env", target, *flags, source, "-o", destination], source.name)


def spirv_words(path, name, validator=None, target=None):
    data = path.read_bytes()
    if len(data) < 20 or len(data) % 4:
        raise ValueError(f"{name}: incomplete SPIR-V output")
    magic, _, _, bound, reserved = struct.unpack_from("<5I", data)
    if magic != 0x07230203 or not bound or reserved:
        raise ValueError(f"{name}: invalid SPIR-V header")
    words = struct.unpack(f"<{len(data) // 4}I", data)
    at = 5
    if at == len(words):
        raise ValueError(f"{name}: missing SPIR-V instructions")
    while at < len(words):
        count = words[at] >> 16
        if not count or count > len(words) - at:
            raise ValueError(f"{name}: invalid SPIR-V instruction at word {at}")
        at += count
    if validator:
        run_tool([validator, "--target-env", target, path], f"validation of {name}")
    return words


def word_lines(words):
    for first in range(0, len(words), 8):
        yield "    " + ", ".join(f"0x{word:08x}" for word in words[first:first + 8]) + ","


def write_outputs(outputs, check=False):
    """Publish only complete changed files, or report stale ones without editing."""
    changed = {}
    for path, text in outputs.items():
        data = text.encode("utf-8")
        try:
            existing = path.read_bytes()
        except FileNotFoundError:
            changed[path] = (data, None)
        else:
            if existing.replace(b"\r\n", b"\n") != data:
                changed[path] = (data, stat.S_IMODE(path.stat().st_mode))
    if check and changed:
        raise ValueError("generated shader files need updating:\n" + "\n".join(str(path) for path in changed))

    staged = {}
    try:
        for path, (data, mode) in changed.items():
            with tempfile.NamedTemporaryFile(dir=path.parent, prefix=f".{path.name}.", delete=False) as output:
                temporary = Path(output.name)
                staged[path] = temporary
                output.write(data)
            if mode is not None and os.name != "nt":
                temporary.chmod(mode)
        # Finish writing all staged files before publishing any, so a full disk cannot leave mixed versions.
        for path, temporary in staged.items():
            temporary.replace(path)
    finally:
        for temporary in staged.values():
            temporary.unlink(missing_ok=True)
    return list(changed)
