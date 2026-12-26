#!/usr/bin/env python3
"""Runs an AddressSanitizer build of the game on Windows.

    asan_game.py [--seconds N] <captaintoad.exe> [the game's arguments ...]

The game's memory has fixed addresses inside the console's 39 bits, and on Windows AddressSanitizer puts its shadow
(a terabyte) into the first gap that takes it, which is there. So the program is started suspended with those
addresses reserved, runs until the shadow lies elsewhere, and gets them back before its own code asks for them.
It must be built with clang-cl (the lifted code needs Clang) and -DQILIN_SANITIZE=address; MSVC's
clang_rt.asan_dynamic-x86_64.dll has to be on the PATH (a developer prompt). Ends with the game's exit code.
"""
from __future__ import annotations

import argparse
import ctypes
import os
import subprocess
import sys
import time

LOW, HIGH = 0x1_0000_0000, 0x80_0000_0000  # the console's 39 bits, above the program's own 4 GB
GRAIN = 0x10000
RESERVE, RELEASE, NO_ACCESS = 0x2000, 0x8000, 1
STATE_RESERVED, STATE_FREE = 0x2000, 0x10000
CREATE_SUSPENDED, CREATE_NO_WINDOW = 0x4, 0x08000000
SHADOW_AT_LEAST = 1 << 36
TIMED_OUT = 0x102


class Region(ctypes.Structure):
    _fields_ = [("base", ctypes.c_uint64), ("allocation", ctypes.c_uint64), ("first_protection", ctypes.c_uint32),
                ("partition", ctypes.c_uint16), ("size", ctypes.c_uint64), ("state", ctypes.c_uint32),
                ("protection", ctypes.c_uint32), ("type", ctypes.c_uint32)]


class StartupInfo(ctypes.Structure):
    _fields_ = [("size", ctypes.c_uint32), ("names", ctypes.c_void_p * 3), ("window", ctypes.c_uint32 * 7),
                ("flags", ctypes.c_uint32), ("show", ctypes.c_uint16), ("reserved", ctypes.c_uint16),
                ("reserved_bytes", ctypes.c_void_p), ("handles", ctypes.c_void_p * 3)]


class ProcessInfo(ctypes.Structure):
    _fields_ = [("process", ctypes.c_void_p), ("thread", ctypes.c_void_p), ("pid", ctypes.c_uint32), ("tid", ctypes.c_uint32)]


def kernel():
    k = ctypes.WinDLL("kernel32", use_last_error=True)
    handle, word, size, pointer = ctypes.c_void_p, ctypes.c_uint32, ctypes.c_size_t, ctypes.c_void_p
    k.GetStdHandle.argtypes, k.GetStdHandle.restype = [word], handle
    k.SetHandleInformation.argtypes = [handle, word, word]
    k.CreateProcessW.argtypes = [ctypes.c_wchar_p, ctypes.c_wchar_p, pointer, pointer, ctypes.c_int, word, pointer,
                                 ctypes.c_wchar_p, pointer, pointer]
    k.VirtualQueryEx.argtypes, k.VirtualQueryEx.restype = [handle, pointer, pointer, size], size
    k.VirtualAllocEx.argtypes, k.VirtualAllocEx.restype = [handle, pointer, size, word, word], pointer
    k.VirtualFreeEx.argtypes = [handle, pointer, size, word]
    k.ResumeThread.argtypes = k.SuspendThread.argtypes = [handle]
    k.WaitForSingleObject.argtypes = [handle, word]
    k.GetExitCodeProcess.argtypes = [handle, pointer]
    k.TerminateProcess.argtypes = [handle, word]
    return k


def regions(k, process, start, end=None):
    """The address space's regions from `start` on, as (first address in it, end, state)."""
    at, found = start, Region()
    while (end is None or at < end) and k.VirtualQueryEx(process, at, ctypes.byref(found), ctypes.sizeof(found)):
        stop = found.base + found.size
        yield at, stop, found.state
        at = stop


def free_parts(found, low=LOW, high=HIGH):
    """What can be reserved of the free regions: whole 64 KB steps between `low` and `high`."""
    for start, end, state in found:
        start, end = (max(start, low) + GRAIN - 1) // GRAIN * GRAIN, min(end, high) // GRAIN * GRAIN
        if state == STATE_FREE and end > start:
            yield start, end - start


def run(command, seconds):
    k = kernel()
    startup, made = StartupInfo(), ProcessInfo()
    startup.size, startup.flags = ctypes.sizeof(startup), 0x100  # STARTF_USESTDHANDLES
    for n, which in enumerate((-10, -11, -12)):
        startup.handles[n] = k.GetStdHandle(which & 0xFFFFFFFF)
        k.SetHandleInformation(startup.handles[n], 1, 1)
    line = ctypes.create_unicode_buffer(subprocess.list2cmdline(command))
    if not k.CreateProcessW(None, line, None, None, True, CREATE_SUSPENDED | CREATE_NO_WINDOW, None, None,
                            ctypes.byref(startup), ctypes.byref(made)):
        raise ctypes.WinError(ctypes.get_last_error())
    process, thread = made.process, made.thread
    try:
        held = [start for start, size in free_parts(regions(k, process, LOW, HIGH))
                if k.VirtualAllocEx(process, start, size, RESERVE, NO_ACCESS)]
        k.ResumeThread(thread)
        limit = time.monotonic() + 20
        while not any(state == STATE_RESERVED and end - start >= SHADOW_AT_LEAST
                      for start, end, state in regions(k, process, HIGH)):
            if k.WaitForSingleObject(process, 0) != TIMED_OUT:
                break
            if time.monotonic() > limit:
                raise RuntimeError("no AddressSanitizer shadow: is this an AddressSanitizer build?")
        k.SuspendThread(thread)
        for start in held:
            k.VirtualFreeEx(process, start, 0, RELEASE)
        k.ResumeThread(thread)
        if k.WaitForSingleObject(process, 0xFFFFFFFF if seconds is None else int(seconds * 1000)) == TIMED_OUT:
            raise RuntimeError(f"stopped after {seconds:g} s")
        code = ctypes.c_uint32()
        k.GetExitCodeProcess(process, ctypes.byref(code))
        return code.value
    except BaseException:
        k.TerminateProcess(process, 1)
        raise


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--seconds", type=float, help="stop the game after this long")
    ap.add_argument("command", nargs=argparse.REMAINDER)
    args = ap.parse_args()
    if not args.command:
        ap.error("give the game's program")
    if os.name != "nt":
        ap.error("only Windows needs this")
    try:
        code = run(args.command, args.seconds)
    except (OSError, RuntimeError) as err:
        ap.exit(1, f"asan_game: {err}\n")
    if code:
        print(f"asan_game: exit code {code:#x}", file=sys.stderr)
    return 1 if code else 0


if __name__ == "__main__":
    sys.exit(main())
