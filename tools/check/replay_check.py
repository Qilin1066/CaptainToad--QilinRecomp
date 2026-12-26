#!/usr/bin/env python3
"""Play scripted scenes deterministically and check what the game showed, picture hash by picture hash.

    tools/check/replay_check.py run --game <captaintoad> --game-dir <folder with layout.txt> --out <dir>
                                    [--save <data folder>] [--only name,...] [--times n] [--expected <dir>]
                                    [--shots] [--shot-frames <frames>] [--audio] [--expected-audio <dir>]
                                    [--require-audio-signal]
                                    [--gpu-timing] [--timing-frames <frames>] [--wall-p95-ms <ms>]
                                    [--timeout seconds] [--window-size <width>x<height>] [--scenes <file>]
    tools/check/replay_check.py compare <file or dir> <file or dir> [--frames <frames> | --audio] [--json]
    tools/check/replay_check.py timing <csv> [candidate.csv] [--frames <frames>] [--max-p95-regression-ms <ms>] [--json]
    tools/check/replay_check.py audio <wav> [--require-signal] [--json]
    tools/check/replay_check.py bless <out dir> <expected dir> [--only name,...] [--audio] [--dry-run] [--json] [--scenes <file>]
    tools/check/replay_check.py lint [--scenes <file>] [--json]
    tools/check/replay_check.py list [--scenes <file>] [--only name,...] [--json]
    tools/check/replay_check.py timeline <script> [--end-frame <frame>] [--json]
    tools/check/replay_check.py inspect <output-dir> [--verify] [--json]
    tools/check/replay_check.py compare-shots <left.png> <right.png> [--json]

`run` plays each scene of replay_scenes.json (beside this script) with TOAD_REPLAY (docs/testing.md: the guest's
clocks fixed, the scene's script as the controllers, each frame's picture taken before the game goes on), headless,
with TOAD_PICTURE_HASHES: every picture shown, hashed. Each scene runs from a fresh copy of --save (or an empty data
folder), or with "after" from the data folder the scene it names left in the same run, and ends at its frame count.
The hashes go to <out>/<scene>.txt, sorted; the game's log to <out>/<scene>.log. A scene passes when:
  - the game ran to its end and exited 0;
  - its "require" holds: "frames" (at least that many pictures shown), "varied" (those frames' pictures have more
    than one colour), "changes" (not every picture the same);
  - with --expected, the hashes of its "check" frames (all if it has none) are those in <expected>/<scene>.txt;
  - with --times 2, both runs gave the same hashes (the replay's own check).
  - with --audio, each run recorded a playable PCM16 WAV, and repeated runs produced identical samples.
  - with --expected-audio, each run's samples match the approved WAV for its scene.
Expected hashes are hashes only, kept outside the repository with the player's game: `bless` writes them from a run
that was looked at and found right.

`compare` checks two hash files (or two --out folders, scene by scene) and names the first frame where they part.
`lint` checks the scenes: their fields and their scripts (the runtime's script grammar, runtime/replay).
"""

from __future__ import annotations

import argparse
import csv
import heapq
import json
import math
import os
import re
import shutil
import stat
import statistics
import struct
import subprocess
import sys
import tempfile
import time
import wave
import xml.etree.ElementTree as ET
import zipfile
import zlib
from array import array
from bisect import bisect_right
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from dataclasses import dataclass, field
from pathlib import Path
from threading import Event

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1]))
from tools.staged_output import RollbackFailure, lock_output, output_stage, publish_staged
from tools.check.replay_log import log_completion_problems, log_summary
from tools.check.replay_profile import copy_replay_profile, profile_stats

SCENES = HERE / "replay_scenes.json"
RUN_REPORT = "replay-report.json"
ARTIFACT_SUFFIXES = {"hashes": ".txt", "log": ".log", "shots": ".shots", "audio": ".wav", "timing": ".timing.csv"}
FPS = 60
MAX_FRAME = (1 << 64) - 1

# ---- the script grammar (runtime/replay/src/script.cpp; both read runtime/replay/tests/script_corpus.txt) ----------

CONTROLS = ("hide_hud", "fast_forward")  # (the program's own)
BUTTONS = {b.lower() for b in ("A", "B", "X", "Y", "L", "R", "ZL", "ZR", "Plus", "Minus", "Up", "Down", "Left",
                               "Right", "LStick", "RStick")}
_FRAMES = re.compile(r"[0-9]+")
_SECONDS = re.compile(r"([0-9]+\.?[0-9]*|\.[0-9]+)[sS]")
_FLOAT = re.compile(r"[+-]?([0-9]+\.?[0-9]*|\.[0-9]+)")
_INT = re.compile(r"-?[0-9]+")
_NAME = re.compile(r"[A-Za-z0-9_.-]{1,64}")
_HEX16 = re.compile(r"[0-9A-Fa-f]{16}")
_SIZE = re.compile(r"[1-9][0-9]*x[1-9][0-9]*")
_SCENE_NAME = re.compile(r"[A-Za-z0-9][A-Za-z0-9_-]*")
_DEVICE_NAME = re.compile(r"CON|PRN|AUX|NUL|COM[1-9]|LPT[1-9]", re.IGNORECASE)
_SCRIPT_WORD_SEPARATOR = re.compile(r"[ \t]+")


def _frame_count(text: str) -> int | None:
    if not _FRAMES.fullmatch(text):
        return None
    digits = text.lstrip("0") or "0"
    if len(digits) > 20:
        return None
    value = int(digits)
    return value if value <= MAX_FRAME else None


def parse_time(text: str) -> int | None:
    """Frames ("120") or seconds ("2.5s", 150 frames); None if it isn't one."""
    if len(text) <= 41 and _SECONDS.fullmatch(text):
        seconds = float(text[:-1])
        if seconds > 10_000_000:
            return None
        whole, fraction = divmod(seconds * FPS, 1.0)
        return int(whole) + (fraction >= 0.5)
    return _frame_count(text)


def _floats(text: str, n: int) -> list[float] | None:
    parts = [p.strip(" \t\r") for p in text.split(",")]
    if len(parts) != n or not all(len(p) <= 40 and _FLOAT.fullmatch(p) for p in parts):
        return None
    return [float(p) for p in parts]


def _offset(text: str) -> tuple[str, int | None]:
    base, plus, rest = text.partition("+")
    return base, (parse_time(rest) if plus else 0)


def check_line(text: str) -> str | None:
    """Why a script line isn't one, or None."""
    text = text.split("#", 1)[0].strip(" \t\r")
    if not text:
        return None
    w = _SCRIPT_WORD_SEPARATOR.split(text)
    when = w[0]
    if when.startswith("+"):
        if parse_time(when[1:]) is None:
            return "bad time after +"
    elif when.startswith("mark:"):
        name, off = _offset(when[5:])
        if off is None:
            return "bad time after the mark"
        if not _NAME.fullmatch(name):
            return "bad mark name"
    elif when.startswith("hash:"):
        hexa, off = _offset(when[5:])
        if off is None:
            return "bad time after the hash"
        if not _HEX16.fullmatch(hexa):
            return "a hash is 16 hex digits"
    elif parse_time(when) is None:
        return "a line starts with a frame, +frames, mark:name or hash:hex"
    i = 1
    if i < len(w) and len(w[i]) == 2 and w[i][0] in "pP" and "1" <= w[i][1] <= "8":
        i += 1
    if i == len(w):
        return "no input"
    held = False
    if len(w) >= i + 2 and w[-2].lower() == "for":
        hold = parse_time(w[-1])
        if not hold or hold > (1 << 32) - 1:
            return "bad time after for"
        held = True
        w = w[:-2]
    if i == len(w):
        return "no input"
    verb, args = w[i].lower(), w[i + 1:]
    values = " ".join(args)
    if verb in ("lstick", "rstick") and "," in values:
        v = _floats(values, 2)
        if v is None:
            return "a stick takes x,y"
        return None if all(abs(x) <= 1 for x in v) else "a stick's x and y are -1 to 1"
    if verb == "touch":
        xy = [part.strip(" \t\r") for part in values.split(",")]
        if len(xy) != 2 or not all(_INT.fullmatch(p) for p in xy):
            return "touch takes x,y in pixels"
        x, y = (_frame_count(p.removeprefix("-")) for p in xy)
        if x is not None and y is not None and x < 1280 and y < 720 and all(
            not p.startswith("-") or v == 0 for p, v in zip(xy, (x, y))
        ):
            return None
        return "touch is 0..1279, 0..719"
    if verb in ("gyro", "accel"):
        v = _floats(values, 3)
        if v is None:
            return f"{verb} takes x,y,z"
        return None if all(abs(x) <= 100 for x in v) else f"{verb} is out of range"
    if verb == "mouse":
        v = _floats(values, 2)
        if v is None:
            return "mouse takes x,y"
        return None if all(abs(x) <= 1000 for x in v) else "mouse is out of range"
    if verb == "shot":
        if held:
            return "shot isn't held"
        return None if not args or (len(args) == 1 and _NAME.fullmatch(args[0])) else "shot takes a file name"
    if verb in ("end", "connect", "disconnect"):
        if held:
            return f"{verb} isn't held"
        return f"{verb} takes nothing" if args else None
    if verb == "control":
        known = len(args) == 1 and args[0].lower() in CONTROLS
        return None if known else "control takes one of " + " ".join(CONTROLS)
    for b in w[i:]:
        if b.lower() not in BUTTONS:
            return f"no input called {b}"
    return None


def check_script(lines: list[str]) -> list[str]:
    return [f"line {n}: {why}" for n, line in enumerate(lines, 1)
            if (why := check_line(line.removeprefix("\ufeff") if n == 1 else line))]


def script_timeline(lines: list[str], end_frame: int | None = None) -> dict:
    steps = []
    earliest = 0
    known = True
    conditional_end = False
    for number, line in enumerate(lines, 1):
        if number == 1:
            line = line.removeprefix("\ufeff")
        line = line.partition("#")[0].strip(" \t\r")
        if not line:
            continue
        when, *words = _SCRIPT_WORD_SEPARATOR.split(line)
        player = 1
        if re.fullmatch(r"[pP][1-8]", words[0]):
            player = int(words.pop(0)[1])
        action = " ".join(words)
        clamped = False
        if when.startswith("+"):
            earliest = min(MAX_FRAME, earliest + parse_time(when[1:]))
        elif when.startswith(("mark:", "hash:")):
            _, offset = _offset(when.split(":", 1)[1])
            earliest = min(MAX_FRAME, max(earliest, int(when.startswith("hash:"))) + offset)
            known = False
        else:
            requested = parse_time(when)
            clamped = requested < earliest
            earliest = max(earliest, requested)
        if words[0].lower() == "end":
            if known:
                end_frame = earliest if end_frame is None else min(end_frame, earliest)
            else:
                conditional_end = True
        steps.append({"line": number, "player": player, "when": when, "action": action,
                      "frame": earliest if known else None, "earliest": earliest, "clamped": clamped})
    problems = []
    for step in steps:
        step["unreachable"] = end_frame is not None and step["earliest"] > end_frame
        if step["unreachable"]:
            problems.append(f"line {step['line']}: starts no earlier than frame {step['earliest']}, after frame {end_frame}")
    return {"steps": steps, "end_frame": end_frame, "conditional_end": conditional_end, "problems": problems}


# ---- frame sets and hash files ----------------------------------------------------------------------------------

@dataclass
class FrameSet:
    ranges: list[tuple[int, int]]
    begins: list[int]
    intervals: tuple[int, ...]

    def __call__(self, frame: int) -> bool:
        index = bisect_right(self.begins, frame) - 1
        return (index >= 0 and frame <= self.ranges[index][1]) or any(
            period <= frame and frame % period == 0 for period in self.intervals
        )

    def at_or_after(self, frame: int) -> int | None:
        index = bisect_right(self.begins, frame) - 1
        if index >= 0 and frame <= self.ranges[index][1]:
            return frame
        closest = self.begins[index + 1] if index + 1 < len(self.begins) else MAX_FRAME + 1
        for period in self.intervals:
            closest = min(closest, max(period, ((frame + period - 1) // period) * period))
        return closest if closest <= MAX_FRAME else None


def parse_frames(text: str | None) -> FrameSet | None:
    """A predicate for "all", "N", "A-B", "every:N" lists (runtime/replay's FrameSet); None for all frames."""
    if not text or text.strip(" \t\r").lower() in ("", "all"):
        return None
    ranges, every = [], []
    for part in (p.strip(" \t\r") for p in text.split(",")):
        if part.startswith("every:"):
            n = _frame_count(part[6:])
            if not n:
                raise ValueError(f"bad every:N in {part}")
            every.append(n)
        elif "-" in part:
            a, b = (_frame_count(x) for x in part.split("-", 1))
            if a is None or b is None or b < a:
                raise ValueError(f"bad range {part}")
            ranges.append((a, b))
        else:
            frame = _frame_count(part)
            if frame is None:
                raise ValueError(f"bad frame {part}")
            ranges.append((frame, frame))
    merged = []
    for start, end in sorted(ranges):
        if merged and start <= merged[-1][1] + 1:
            merged[-1] = (merged[-1][0], max(end, merged[-1][1]))
        else:
            merged.append((start, end))
    begins = [start for start, _ in merged]
    intervals = (1,) if 1 in every else tuple(sorted(set(every)))

    return FrameSet(merged, begins, intervals)


@dataclass
class Picture:
    frame: int
    hash: str
    size: str
    colors: int


def parse_hash_line(line: str) -> Picture | None:
    """"00000120 picture 0123456789ABCDEF 1280x720 colors 37" (runtime/replay's hash_line)."""
    return parse_hash_fields(line.split())


def parse_hash_fields(w: list[str]) -> Picture | None:
    if len(w) not in (3, 4, 6) or w[1] != "picture" or not _HEX16.fullmatch(w[2]):
        return None
    frame = _frame_count(w[0])
    size = w[3] if len(w) > 3 else ""
    if frame is None or (size and not _SIZE.fullmatch(size)):
        return None
    colors = _frame_count(w[5]) if len(w) == 6 and w[4] == "colors" else 0
    if len(w) == 6 and (w[4] != "colors" or colors is None):
        return None
    return Picture(frame, w[2].upper(), size, colors)


def read_hashes(path: Path) -> list[str]:
    if not path.is_file():
        raise ValueError(f"{path}: expected a regular hash file")
    lines = []
    seen = None
    previous = -1
    with path.open(encoding="utf-8-sig") as stream:
        for number, line in enumerate(stream, 1):
            fields = line.split()
            if not fields:
                continue
            picture = parse_hash_fields(fields)
            if picture is None:
                raise ValueError(f"{path}, line {number}: invalid picture hash")
            if seen is None and picture.frame < previous:
                seen = {frame for frame, _ in lines}
            if picture.frame == previous or (seen is not None and picture.frame in seen):
                raise ValueError(f"{path}, line {number}: duplicate frame {picture.frame}")
            if seen is not None:
                seen.add(picture.frame)
            previous = picture.frame
            normalized = f"{picture.frame:08d} picture {picture.hash}"
            if picture.size:
                normalized += f" {picture.size}"
            if len(fields) == 6:
                normalized += f" colors {picture.colors}"
            lines.append((picture.frame, normalized))
    if seen is not None:
        lines.sort()
    return [line for _, line in lines]


def select(lines: list[str], frames) -> list[str]:
    if frames is None:
        return lines
    return [line for line in lines if (p := parse_hash_line(line)) and frames(p.frame)]


def missing_selected_frame(lines: list[str], selected: FrameSet, last_frame: int) -> int | None:
    expected = selected.at_or_after(0)
    for line in lines:
        if expected is None or expected > last_frame:
            return None
        found = parse_hash_line(line).frame
        if found > expected:
            return expected
        if found == expected:
            expected = selected.at_or_after(expected + 1)
    return expected if expected is not None and expected <= last_frame else None


def picture_detail(picture: Picture | None, line: str | None) -> dict | None:
    if picture is None or line is None:
        return None
    return {"hash": picture.hash, "size": picture.size or None,
            "colors": picture.colors if " colors " in line else None}


def compare_pictures(a: list[str], b: list[str], detail_limit: int = 0) -> dict:
    result = {"equal": False, "left_frames": len(a), "right_frames": len(b),
              "first_different_frame": None, "different_lines": 0,
              "matching_frames": 0, "changed_frames": 0, "missing_from_left": 0, "missing_from_right": 0,
              "hash_changes": 0, "size_changes": 0, "color_count_changes": 0, "differences": []}
    if not a and not b:
        result["message"] = "no pictures to compare"
    elif a == b:
        result.update(equal=True, matching_frames=len(a), message=f"identical: {len(a)} pictures")
    else:
        left, right = iter(a), iter(b)
        line_a, line_b = next(left, None), next(right, None)
        while line_a is not None or line_b is not None:
            if line_a == line_b:
                result["matching_frames"] += 1
                line_a, line_b = next(left, None), next(right, None)
                continue
            pic_a = parse_hash_line(line_a) if line_a is not None else None
            pic_b = parse_hash_line(line_b) if line_b is not None else None
            detail_a, detail_b = None, None
            if pic_b is None or (pic_a is not None and pic_a.frame < pic_b.frame):
                at = pic_a.frame
                result["missing_from_right"] += 1
                detail_a = picture_detail(pic_a, line_a)
                line_a = next(left, None)
            elif pic_a is None or pic_b.frame < pic_a.frame:
                at = pic_b.frame
                result["missing_from_left"] += 1
                detail_b = picture_detail(pic_b, line_b)
                line_b = next(right, None)
            else:
                at = pic_a.frame
                result["changed_frames"] += 1
                detail_a, detail_b = picture_detail(pic_a, line_a), picture_detail(pic_b, line_b)
                result["hash_changes"] += detail_a["hash"] != detail_b["hash"]
                result["size_changes"] += detail_a["size"] != detail_b["size"]
                result["color_count_changes"] += detail_a["colors"] != detail_b["colors"]
                line_a, line_b = next(left, None), next(right, None)
            if result["first_different_frame"] is None:
                result["first_different_frame"] = at
            if len(result["differences"]) < detail_limit:
                result["differences"].append({"frame": at, "left": detail_a, "right": detail_b})
        differ = 2 * result["changed_frames"] + result["missing_from_left"] + result["missing_from_right"]
        result["different_lines"] = differ
        result["message"] = (f"they part at frame {result['first_different_frame']} "
                             f"({differ} lines differ; {len(a)} and {len(b)} lines)")
    return result


def compare_lines(a: list[str], b: list[str]) -> tuple[bool, str]:
    compared = compare_pictures(a, b)
    return compared["equal"], compared["message"]

def check_requirements(lines: list[str], require: dict) -> list[str]:
    """What a run's hashes fail of a scene's "require"."""
    pictures = [p for p in map(parse_hash_line, lines) if p]
    by_frame = {p.frame: p for p in pictures}
    problems = []
    want = require.get("frames")
    if want and len(by_frame) < want:
        count = len(by_frame)
        problems.append(f"{count} {'frame' if count == 1 else 'frames'} shown, {want} wanted")
    for f in require.get("varied", []):
        if f not in by_frame:
            problems.append(f"no picture at frame {f}")
        elif by_frame[f].colors <= 1:
            problems.append(f"frame {f}'s picture is one colour")
    if require.get("changes") and len({p.hash for p in pictures}) <= 1:
        problems.append("every picture is the same")
    return problems


# ---- scenes -----------------------------------------------------------------------------------------------------

SCENE_KEYS = {"milestone", "frames", "script", "check", "require", "env", "after", "timeout", "note"}


def unique_json_object(pairs, source="scenes file"):
    fields = {}
    for key, value in pairs:
        if key in fields:
            raise ValueError(f"duplicate {source} key {key!r}")
        fields[key] = value
    return fields


def read_replay_script(path: Path) -> list[str]:
    if not path.is_file():
        raise ValueError(f"{path}: expected a regular script file")
    return path.read_text(encoding="utf-8-sig").removesuffix("\n").split("\n")


def load_scenes(path: Path | None = None) -> dict:
    source = path or SCENES
    scenes = json.loads(source.read_text(encoding="utf-8-sig"), object_pairs_hook=unique_json_object)
    if not isinstance(scenes, dict):
        raise ValueError("the scenes file must contain an object")
    scenes = {name: scene for name, scene in scenes.items() if not name.startswith("_")}
    for name, scene in scenes.items():
        if not isinstance(scene, dict) or "script_file" not in scene:
            continue
        if "script" in scene:
            raise ValueError(f"{name}: use either script or script_file")
        declared = scene.pop("script_file")
        if not isinstance(declared, str) or not declared.strip() or "\0" in declared:
            raise ValueError(f"{name}: script_file must be a path")
        script_path = source.parent / declared
        try:
            scene["script"] = read_replay_script(script_path)
        except (OSError, ValueError) as exc:
            raise ValueError(f"{name}: cannot read {script_path}: {exc}") from exc
    return scenes


def select_scenes(scenes: dict, only: str | None, with_dependencies: bool = False) -> dict:
    if only:
        names = [name.strip() for name in only.split(",")]
        missing = [n for n in names if n not in scenes]
        if missing:
            raise ValueError(f"no scene called {', '.join(missing)} (scenes: {', '.join(scenes)})")
        selected = set(names)
        if with_dependencies:
            for name in names:
                source = scenes[name].get("after")
                while source is not None and source not in selected:
                    selected.add(source)
                    source = scenes[source].get("after")
        scenes = {name: scene for name, scene in scenes.items() if name in selected}
    return scenes


def valid_frame(value) -> bool:
    return type(value) is int and 0 < value <= MAX_FRAME


def valid_timeout(value) -> bool:
    return type(value) in (int, float) and 0 < value <= sys.float_info.max and math.isfinite(value)


def scene_timeout(scene: dict, override: float | None) -> float:
    return override if override is not None else scene.get("timeout", max(120.0, scene["frames"] / 10))


def lint_scenes(scenes: dict, strict_schedule: bool = False) -> list[str]:
    if not scenes:
        return ["the scenes file contains no scenes"]
    problems, seen, file_names = [], set(), set()
    for name, s in scenes.items():
        if not _SCENE_NAME.fullmatch(name):
            problems.append(f"{name}: use letters, numbers, underscores or hyphens for the scene name")
        elif _DEVICE_NAME.fullmatch(name):
            problems.append(f"{name}: that scene name is reserved for a Windows device")
        if name.lower() in file_names:
            problems.append(f"{name}: another scene uses the same output name on case-insensitive file systems")
        file_names.add(name.lower())
        if not isinstance(s, dict):
            problems.append(f"{name}: a scene must be an object")
            continue
        if unknown := set(s) - SCENE_KEYS:
            problems.append(f"{name}: unknown keys {', '.join(sorted(unknown))}")
        last_frame = s.get("frames")
        if not valid_frame(last_frame):
            problems.append(f"{name}: frames must be a positive whole number supported by the runtime")
            last_frame = None
        if "milestone" in s and not isinstance(s["milestone"], str):
            problems.append(f"{name}: milestone must be text")
        script = s.get("script", [])
        if not isinstance(script, list) or not all(
            isinstance(line, str) and not any(c in line for c in "\r\n\0") for line in script
        ):
            problems.append(f"{name}: script must be a list of single lines of text")
        else:
            script_problems = check_script(script)
            if strict_schedule and not script_problems:
                schedule = script_timeline(script, last_frame)
                last_frame = schedule["end_frame"]
                script_problems = schedule["problems"]
            problems.extend(f"{name}: {p}" for p in script_problems)
        if "check" in s and not isinstance(s["check"], str):
            problems.append(f"{name}: check is text (\"all\", \"60\", \"1-60, every:30\"), not {type(s['check']).__name__}")
        else:
            try:
                checked = parse_frames(s.get("check"))
            except ValueError as e:
                problems.append(f"{name}: check: {e}")
            else:
                if checked is not None and last_frame is not None:
                    first_checked = checked.at_or_after(1)
                    if checked(0):
                        problems.append(f"{name}: check includes frame 0, before the first picture")
                    elif checked.ranges and checked.ranges[-1][1] > last_frame:
                        problems.append(f"{name}: check extends past the scene's end frame {last_frame}")
                    elif first_checked is None or first_checked > last_frame:
                        problems.append(f"{name}: check selects no pictures by frame {last_frame}")
        env = s.get("env", {})
        if not isinstance(env, dict) or not all(
            isinstance(k, str) and k and "=" not in k and "\0" not in k and isinstance(v, str) and "\0" not in v
            for k, v in env.items()
        ):
            problems.append(f"{name}: env maps names to text values (\"TOAD_FPS\": \"60\", quoted)")
        elif reserved := {k.upper() for k in env} & RUN_ENV:
            problems.append(f"{name}: env cannot override {', '.join(sorted(reserved))}")
        if "timeout" in s and not valid_timeout(s["timeout"]):
            problems.append(f"{name}: timeout must be a finite number of seconds greater than zero")
        require = s.get("require", {})
        if not isinstance(require, dict):
            problems.append(f"{name}: require must be an object")
        else:
            if unknown := set(require) - {"frames", "varied", "changes", "shots"}:
                problems.append(f"{name}: unknown requirements {', '.join(sorted(unknown))}")
            if "frames" in require:
                if not valid_frame(require["frames"]):
                    problems.append(f"{name}: require.frames must be a positive whole frame number")
                elif last_frame is not None and require["frames"] > last_frame:
                    problems.append(f"{name}: require.frames exceeds the scene's end frame")
            if "varied" in require:
                varied = require["varied"]
                if not isinstance(varied, list) or not all(map(valid_frame, varied)):
                    problems.append(f"{name}: require.varied must be a list of positive whole frame numbers")
                elif last_frame is not None and (past_end := sorted({f for f in varied if f > last_frame})):
                    problems.append(f"{name}: requires varied pictures after the end at {', '.join(map(str, past_end))}")
            if "changes" in require and not isinstance(require["changes"], bool):
                problems.append(f"{name}: require.changes must be true or false")
            if "shots" in require:
                shots = require["shots"]
                if (not isinstance(shots, list) or not shots or
                        not all(isinstance(shot, str) and _NAME.fullmatch(shot) for shot in shots)):
                    problems.append(f"{name}: require.shots must list one or more named screenshots")
                elif len(set(shot.lower() for shot in shots)) != len(shots):
                    problems.append(f"{name}: require.shots repeats a screenshot name")
                elif isinstance(script, list) and all(isinstance(line, str) for line in script) and not check_script(script):
                    known = named_script_shots(script, last_frame)
                    for shot in shots:
                        if shot not in known:
                            problems.append(f"{name}: required screenshot {shot} has no matching shot instruction")
        if "after" in s and (not isinstance(s["after"], str) or s["after"] not in seen):
            problems.append(f"{name}: starts after {s['after']}, which isn't a scene before it")
        seen.add(name)
    return problems


def validated_scenes(path: Path | None = None) -> dict:
    scenes = load_scenes(path)
    if problems := lint_scenes(scenes):
        raise ValueError(f"{path or SCENES}:\n  " + "\n  ".join(problems))
    return scenes


RUN_ENV = {
    "TOAD_SAVE_DIR", "TOAD_REPLAY", "TOAD_REPLAY_FRAMES", "TOAD_PICTURE_HASHES", "TOAD_HEADLESS", "TOAD_SHOTS",
    "TOAD_AUDIO_CAPTURE", "TOAD_SHOT_INDEX", "TOAD_SHOT_LIMIT", "TOAD_SHOT_BYTE_LIMIT",
}


def scene_env(scene: dict, save: Path, script: Path, hashes: Path, shots: Path | None, audio: Path | None = None,
              shot_frames: str | None = None, shot_index: bool = False) -> dict:
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("TOAD_")}
    env.update(scene.get("env", {}))
    env.update({
        "TOAD_SAVE_DIR": str(save),
        "TOAD_REPLAY": str(script),
        "TOAD_REPLAY_FRAMES": str(scene["frames"]),
        "TOAD_PICTURE_HASHES": str(hashes),
        "TOAD_HEADLESS": "1",
    })
    if shots:
        env["TOAD_SHOTS"] = str(shots)
        if shot_index:
            env["TOAD_SHOT_INDEX"] = "1"
        if shot_frames is not None:
            for key in tuple(env):
                if key.upper() == "TOAD_SHOT_FRAMES":
                    del env[key]
            env["TOAD_SHOT_FRAMES"] = shot_frames.strip() or "all"
    if audio:
        env["TOAD_AUDIO_CAPTURE"] = str(audio)
    return env


@dataclass
class Audio:
    path: str
    channels: int
    rate: int
    frames: int
    levels: list[dict] | None = None
    signal: list[dict] | None = None

    def report(self) -> dict:
        result = {"path": self.path, "channels": self.channels, "rate": self.rate, "frames": self.frames}
        if self.levels is not None:
            result["levels"] = self.levels
        if self.signal is not None:
            result["signal"] = self.signal
        return result


def inspect_audio(path: Path, published_path: Path, measure_levels: bool = False,
                  signal_floor: int | None = None) -> Audio:
    if not path.is_file():
        raise ValueError("no WAV recording")
    with wave.open(str(path), "rb") as wav:
        channels, rate, frames = wav.getnchannels(), wav.getframerate(), wav.getnframes()
        if channels not in (2, 6) or wav.getsampwidth() != 2 or not rate:
            raise ValueError("expected stereo or surround PCM16 audio")
        if not frames:
            raise ValueError("the WAV recording contains no audio frames")
        levels = [dict(peak=0, nonzero_samples=0, rail_samples=0) for _ in range(channels)] if measure_levels else None
        signal_stats = ([dict(sum=0, sum_squares=0, active_frames=0, first_active_frame=None, last_active_frame=None,
                              interior_gaps=0, longest_interior_silent_frames=0)
                         for _ in range(channels)] if signal_floor is not None else None)
        remaining = frames
        while remaining:
            count = min(remaining, 8192)
            data = wav.readframes(count)
            if len(data) != count * channels * 2:
                raise ValueError("the WAV recording ends before its declared length")
            if levels is not None or signal_stats is not None:
                # wave supplies 16-bit samples in the host's byte order.
                samples = array("h", data)
                for channel in range(channels):
                    signal = samples[channel::channels]
                    if levels is not None:
                        stats = levels[channel]
                        stats["peak"] = max(stats["peak"], max(signal), -min(signal))
                        stats["nonzero_samples"] += count - signal.count(0)
                        stats["rail_samples"] += signal.count(-32768) + signal.count(32767)
                    if signal_stats is not None:
                        activity = signal_stats[channel]
                        activity["sum"] += sum(signal)
                        activity["sum_squares"] += sum(value * value for value in signal)
                        start = frames - remaining + 1
                        for index, value in enumerate(signal, start):
                            if abs(value) >= signal_floor:
                                activity["active_frames"] += 1
                                if activity["first_active_frame"] is None:
                                    activity["first_active_frame"] = index
                                elif gap := index - activity["last_active_frame"] - 1:
                                    activity["interior_gaps"] += 1
                                    activity["longest_interior_silent_frames"] = max(activity["longest_interior_silent_frames"], gap)
                                activity["last_active_frame"] = index
            remaining -= count
        if wav.readframes(1):
            raise ValueError("the WAV recording ends with a partial audio frame")
    if signal_stats is not None:
        for activity in signal_stats:
            activity["mean_sample"] = activity.pop("sum") / frames
            activity["rms_sample"] = math.sqrt(activity.pop("sum_squares") / frames)
            first, last = activity["first_active_frame"], activity["last_active_frame"]
            activity["leading_silent_frames"] = first - 1 if first is not None else frames
            activity["trailing_silent_frames"] = frames - last if last is not None else frames
    return Audio(str(published_path), channels, rate, frames, levels, signal_stats)


def audio_has_signal(audio: Audio) -> bool:
    return any(stats["nonzero_samples"] for stats in (audio.levels or ()))


def compare_audio(left: Audio, right: Audio, tolerance: int = 0, window=None,
                  detail_limit: int | None = None, max_changes: int | None = None) -> dict:
    result = {"left_audio": left.report(), "right_audio": right.report(), "equal": False}
    if tolerance:
        result["sample_tolerance"] = tolerance
    if (left.channels, left.rate) != (right.channels, right.rate):
        result["message"] = (f"format differs ({left.rate} Hz, {left.channels} channels vs "
                             f"{right.rate} Hz, {right.channels} channels)")
        return result
    left_start, right_start, common = window or (1, 1, min(left.frames, right.frames))
    if not (1 <= left_start and 1 <= right_start and 1 <= common and
            left_start + common - 1 <= left.frames and right_start + common - 1 <= right.frames):
        raise ValueError("the aligned audio window does not fit both recordings")
    if window is not None:
        result["audio_window"] = {"left_start": left_start, "right_start": right_start, "frames": common}
    exhaustive = detail_limit is not None or max_changes is not None
    changed_frames = changed_samples = peak_delta = 0
    detailed_frames = []
    frame_size = left.channels * 2
    with wave.open(left.path, "rb") as a, wave.open(right.path, "rb") as b:
        for handle, info in ((a, left), (b, right)):
            if (handle.getnchannels(), handle.getframerate(), handle.getnframes(), handle.getsampwidth()) != (
                info.channels, info.rate, info.frames, 2,
            ):
                raise ValueError("a WAV recording changed during comparison")
        a.setpos(left_start - 1)
        b.setpos(right_start - 1)
        for offset in range(0, common, 8192):
            count = min(common - offset, 8192)
            first, second = a.readframes(count), b.readframes(count)
            if len(first) != count * frame_size or len(second) != count * frame_size:
                raise ValueError("a WAV recording changed during comparison")
            if first != second:
                one, two = array("h", first), array("h", second)
                mismatches = (i // left.channels for i, (x, y) in enumerate(zip(one, two)) if abs(x - y) > tolerance)
                previous = -1
                for row in mismatches:
                    if row == previous:
                        continue
                    previous = row
                    start = row * left.channels
                    pairs = zip(one[start:start + left.channels], two[start:start + left.channels])
                    differences = [{"channel": c, "left": x, "right": y, "delta": y - x}
                                   for c, (x, y) in enumerate(pairs, 1) if abs(x - y) > tolerance]
                    left_frame, right_frame = left_start + offset + row, right_start + offset + row
                    if not changed_frames:
                        result.update(first_different_audio_frame=left_frame, first_different_right_audio_frame=right_frame,
                                      first_different_audio_channel=differences[0]["channel"], first_frame_differences=differences,
                                      message=f"samples differ at audio frame {left_frame}")
                        if not exhaustive:
                            return result
                    changed_frames += 1
                    changed_samples += len(differences)
                    peak_delta = max(peak_delta, max(abs(change["delta"]) for change in differences))
                    if detail_limit and len(detailed_frames) < detail_limit:
                        detailed_frames.append({"left_frame": left_frame, "right_frame": right_frame, "channels": differences})
    missing_frames = abs(left.frames - right.frames) if window is None else 0
    if exhaustive:
        result.update(changed_frames=changed_frames, changed_samples=changed_samples, peak_delta=peak_delta,
                      unmatched_frames=missing_frames, audio_differences=detailed_frames,
                      omitted_audio_differences=changed_frames - len(detailed_frames))
    if missing_frames:
        result.setdefault("first_different_audio_frame", common + 1)
        result["message"] = f"length differs ({left.frames} vs {right.frames} audio frames)"
        return result
    if max_changes is not None:
        result["max_audio_changes"] = max_changes
        result["equal"] = changed_frames <= max_changes
        result["message"] = f"{changed_frames} audio frames differ ({max_changes} allowed)"
        return result
    if changed_frames:
        return result
    if tolerance:
        result.update(equal=True, message=f"{common} audio frames within {tolerance} PCM16 sample units")
    else:
        result.update(equal=True, message=f"identical: {common} audio frames")
    return result


TIMING_FIELDS = ("wall_ms", "game_ms", "gpu_ms", "replay_ms", "present_ms", "fence_ms", "ahead_ms", "sync_ms", "flip_ms")
TIMING_METRICS = TIMING_FIELDS + ("frame_time_change_ms",)
TIMING_COUNTS = ("submits", "syncs")
TIMING_UNAVAILABLE_IF_ZERO = {"wall_ms", "game_ms", "gpu_ms", "flip_ms"}
TIMING_STATS = ("mean", "p50", "p95", "p99", "max")
COUNT_STATS = ("mean", "max", "total")
MAX_TIMING_MS = MAX_FRAME / 1_000_000


@dataclass
class TimingPolicy:
    frames: FrameSet | None
    baseline: Path | None
    limits: list[tuple[str, str, float]]
    regressions: list[tuple[str, str, float]]
    counters: list[tuple[str, str, float]]


def timing_summary(path: Path, published_path: Path, selected, required_frames=(), frame_samples=None) -> dict:
    if not path.is_file():
        raise ValueError("the game wrote no timing CSV")
    first = last = previous = count = 0
    missing = set(required_frames)
    wall_changes = []
    last_wall = 0.0
    frame_ranges = []
    with path.open(encoding="utf-8-sig", newline="") as source:
        reader = csv.DictReader(source, strict=True)
        fields = reader.fieldnames or []
        if len(set(fields)) != len(fields) or not {"frame", "wall_ms", "gpu_ms"} <= set(fields):
            raise ValueError("the timing CSV header must include frame, wall_ms and gpu_ms")
        ranges = {name: [] for name in TIMING_FIELDS if name in fields}
        totals = {name: {"total": 0, "max": 0} for name in TIMING_COUNTS if name in fields}
        for row in reader:
            try:
                frame = _frame_count(row["frame"])
                values = {name: float(row[name]) for name in ranges}
                counters = {name: _frame_count(row[name]) for name in totals}
            except (KeyError, TypeError, ValueError) as exc:
                raise ValueError(f"invalid timing row {reader.line_num}") from exc
            if (None in row or None in row.values() or frame is None or frame <= previous
                    or any(value is None for value in counters.values())
                    or not all(0 <= value <= MAX_TIMING_MS for value in values.values())):
                raise ValueError(f"invalid timing row {reader.line_num}")
            previous = frame
            missing.discard(frame)
            if selected is not None and not selected(frame):
                continue
            first = first or frame
            if frame_ranges and frame == last + 1:
                frame_ranges[-1][1] = frame
            else:
                frame_ranges.append([frame, frame])
            wall = values["wall_ms"]
            if wall > 0 and last_wall > 0 and frame == last + 1:
                wall_changes.append(abs(wall - last_wall))
            last_wall = wall
            last = frame
            count += 1
            for name, value in values.items():
                if value or name not in TIMING_UNAVAILABLE_IF_ZERO:
                    ranges[name].append(value)
                    if frame_samples is not None and name in frame_samples:
                        frame_samples[name][frame] = value
            for name, value in counters.items():
                totals[name]["total"] += value
                totals[name]["max"] = max(totals[name]["max"], value)
    if not count:
        raise ValueError("no timing samples for the selected frames")
    if missing:
        raise ValueError(f"the timing CSV is missing presented frame {min(missing)}")
    ranges["frame_time_change_ms"] = wall_changes
    columns = {}
    for name, samples in ranges.items():
        if not samples:
            continue
        samples.sort()
        columns[name] = {"samples": len(samples), "mean": statistics.fmean(samples), "max": samples[-1]}
        for percentile in (50, 95, 99):
            columns[name][f"p{percentile}"] = samples[int(percentile / 100 * (len(samples) - 1) + 0.5)]
    for stats in totals.values():
        stats["mean"] = stats["total"] / count
    return {"path": str(published_path), "frames": count, "first_frame": first, "last_frame": last,
            "frame_ranges": frame_ranges, "metrics": columns, "counts": totals}


@dataclass
class Run:
    code: int
    wall: float
    hashes: Path
    log: Path
    problems: list[str] = field(default_factory=list)
    audio: Audio | None = None
    shots: Path | None = None
    shot_count: int | None = None
    timing: dict | None = None


def check_save_paths(source: Path, destination: Path) -> None:
    source, destination = source.resolve(), destination.resolve()
    if source.is_relative_to(destination) or destination.is_relative_to(source):
        raise ValueError(f"the starting data folder {source} overlaps the output folder {destination}")


def paths_alias(first: Path, second: Path) -> bool:
    if first.resolve() == second.resolve():
        return True
    try:
        return first.samefile(second)
    except FileNotFoundError:
        return False


def wait_for_run(process, limit, cancelled: Event | None = None):
    deadline = time.monotonic() + limit
    while True:
        if cancelled is not None and cancelled.is_set():
            raise InterruptedError("replay cancelled")
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise subprocess.TimeoutExpired(process.args, limit)
        try:
            return process.wait(timeout=min(remaining, 0.1 if cancelled is not None else 30.0))
        except subprocess.TimeoutExpired:
            if time.monotonic() >= deadline:
                raise


class PngRows:
    """Validate the 8-bit RGB and RGBA scanlines emitted by the capture writer."""

    def __init__(self, width: int, height: int, channels: int, sink=None):
        self.stride = 1 + width * channels
        self.expected = self.stride * height
        self.done = 0
        self.stream = zlib.decompressobj()
        self.sink = sink

    def feed(self, block: bytes):
        try:
            while True:
                limit = min(self.expected - self.done + 1, 65536)
                data = self.stream.decompress(block, limit)
                if self.stream.unused_data:
                    raise ValueError("trailing bytes in PNG image data")
                if self.done + len(data) > self.expected:
                    raise ValueError("PNG image data exceeds the declared dimensions")
                start = (-self.done) % self.stride
                if any(value > 4 for value in data[start::self.stride]):
                    raise ValueError("invalid PNG row filter")
                if self.sink is not None:
                    self.sink(data)
                self.done += len(data)
                block = self.stream.unconsumed_tail
                if not block and (len(data) < limit or self.stream.eof):
                    break
        except zlib.error as exc:
            raise ValueError("invalid compressed PNG image data") from exc

    def finish(self):
        if not self.stream.eof or self.done != self.expected:
            raise ValueError("PNG image data is incomplete for the declared dimensions")


def read_screenshot(path: Path, sink=None) -> tuple[int, int, int]:
    try:
        if path.is_symlink() or not path.is_file():
            raise ValueError("expected a regular PNG file")
        with path.open("rb") as file:
            header = file.read(33)
            if len(header) != 33 or header[:16] != b"\x89PNG\r\n\x1a\n\0\0\0\rIHDR":
                raise ValueError("missing PNG header")
            if zlib.crc32(header[12:29]) != struct.unpack_from(">I", header, 29)[0]:
                raise ValueError("invalid PNG header checksum")
            width, height = struct.unpack_from(">II", header, 16)
            if not (0 < width < (1 << 31) and 0 < height < (1 << 31)):
                raise ValueError("invalid PNG dimensions")
            depth, color, compression, filtering, interlace = header[24:29]
            channels = {2: 3, 6: 4}.get(color, 0)
            supported = channels and depth == 8 and (compression, filtering, interlace) == (0, 0, 0)
            if sink is not None and not supported:
                raise ValueError("pixel comparison requires a noninterlaced 8-bit RGB or RGBA PNG")
            pixels = PngRows(width, height, channels, sink) if supported else None
            read_screenshot_chunks(file, pixels)
    except ValueError as exc:
        raise ValueError(f"{path.name}: {exc}") from exc
    return width, height, channels


def read_screenshot_chunks(file, pixels):
    start = file.tell()
    end = file.seek(0, os.SEEK_END)
    file.seek(start)
    image_data = False
    seen_data = False
    ended_data = False
    while file.tell() < end:
        block = file.read(8)
        if len(block) != 8:
            raise ValueError("truncated PNG chunk header")
        size, kind = struct.unpack(">I4s", block)
        if size >= (1 << 31) or size + 4 > end - file.tell():
            raise ValueError("truncated PNG chunk")
        if kind == b"IHDR":
            raise ValueError("repeated PNG header")
        if kind == b"IEND":
            if size or file.tell() + 4 != end or file.read(4) != b"\xaeB\x60\x82":
                raise ValueError("invalid PNG end marker")
            if not image_data:
                raise ValueError("PNG has no image data")
            if pixels is not None:
                pixels.finish()
            return
        if kind == b"IDAT":
            if ended_data:
                raise ValueError("nonconsecutive PNG image data chunks")
            image_data |= size > 0
            seen_data = True
        elif seen_data:
            ended_data = True
        crc = zlib.crc32(kind)
        remaining = size
        while remaining:
            data = file.read(min(remaining, 65536))
            if not data:
                raise ValueError("truncated PNG chunk")
            remaining -= len(data)
            crc = zlib.crc32(data, crc)
            if kind == b"IDAT" and pixels is not None:
                pixels.feed(data)
        if file.read(4) != struct.pack(">I", crc):
            raise ValueError(f"invalid PNG {kind!r} chunk checksum")
    raise ValueError("missing PNG end marker")


def named_script_shots(script: list[str], end_frame: int | None) -> dict[str, int | None]:
    names = {}
    for step in script_timeline(script, end_frame)["steps"]:
        keyword, *parts = step["action"].split()
        if keyword.lower() != "shot" or not parts or step["unreachable"]:
            continue
        # The same name may be written more than once. Its final capture wins.
        names[parts[0]] = max(step["frame"], 1) if step["frame"] is not None else None
    return names


def encoded_png_checksum(path: Path) -> tuple[int, str]:
    size, checksum = 0, 0
    with path.open("rb") as file:
        while chunk := file.read(65536):
            size += len(chunk)
            checksum = zlib.crc32(chunk, checksum)
    return size, f"{checksum:08X}"


def validate_shot_index(path: Path, dimensions: dict, hashes: list[str]) -> list[str]:
    if path.is_symlink() or not path.is_file():
        raise ValueError("missing screenshot index")
    pictures = {picture.frame: picture for picture in map(parse_hash_line, hashes)}
    written = {}
    previous = 0
    with path.open(encoding="utf-8", newline="") as file:
        reader = csv.DictReader(file, strict=True)
        fields = ["frame", "file", "width", "height", "hash", "kind"]
        encoded = reader.fieldnames == fields + ["bytes", "crc32"]
        if not encoded and reader.fieldnames != fields:
            raise ValueError("invalid screenshot index header")
        for row in reader:
            if None in row or None in row.values():
                raise ValueError(f"invalid screenshot index row {reader.line_num}")
            name = row["file"]
            frame, width, height = (_frame_count(row[key]) for key in ("frame", "width", "height"))
            if (not frame or not width or not height or frame < previous or
                    not name.endswith(".png") or not _NAME.fullmatch(name[:-4]) or
                    row["kind"] not in ("numbered", "named") or not _HEX16.fullmatch(row["hash"]) or
                    (row["kind"] == "numbered" and name != f"frame_{frame:08d}.png")):
                raise ValueError(f"invalid screenshot index row {reader.line_num}")
            recorded_size = f"{width}x{height}"
            recorded = pictures.get(frame)
            if recorded and (row["hash"].upper() != recorded.hash or (recorded.size and recorded.size != recorded_size)):
                raise ValueError(f"{name}: screenshot index disagrees with picture hash at frame {frame}")
            fingerprint = None
            if encoded:
                length = _frame_count(row["bytes"])
                checksum = row["crc32"]
                if not length or not re.fullmatch(r"[0-9a-fA-F]{8}", checksum):
                    raise ValueError(f"invalid encoded screenshot checksum at row {reader.line_num}")
                fingerprint = (length, checksum.upper())
            written[name] = (frame, recorded_size, fingerprint)
            previous = frame
    for name, (_, size, fingerprint) in written.items():
        if name not in dimensions:
            raise ValueError(f"{name}: listed in the screenshot index but missing")
        if dimensions[name] != size:
            raise ValueError(f"{name}: screenshot index expects {size}, found {dimensions[name]}")
        if fingerprint is not None and fingerprint != encoded_png_checksum(path.parent / name):
            raise ValueError(f"{name}: screenshot bytes do not match the index")
    if missing := sorted(dimensions.keys() - written.keys()):
        raise ValueError(f"{missing[0]}: screenshot is missing from the index")
    return sorted(written, key=lambda name: written[name][0])


def inspect_shots(directory: Path, hashes: list[str], selector: str | None, named=None, indexed: bool = False) -> int:
    dimensions = {}
    for path in sorted(directory.glob("*.png")):
        width, height, _ = read_screenshot(path)
        dimensions[path.name] = f"{width}x{height}"
    if selector is not None or named:
        selected = parse_frames(selector)
        sizes = {}
        for line in hashes:
            picture = parse_hash_line(line)
            sizes[picture.frame] = picture.size
            if selector is None or (selected is not None and not selected(picture.frame)):
                continue
            name = f"frame_{picture.frame:08d}.png"
            if name not in dimensions:
                raise ValueError(f"{name}: missing screenshot for selected frame {picture.frame}")
            if picture.size and picture.size != dimensions[name]:
                raise ValueError(f"{name}: expected {picture.size}, found {dimensions[name]}")
        for stem, frame in (named or {}).items():
            name = f"{stem}.png"
            if name not in dimensions:
                raise ValueError(f"{name}: missing named screenshot")
            if frame is not None and (size := sizes.get(frame)) and size != dimensions[name]:
                raise ValueError(f"{name}: expected {size} for frame {frame}, found {dimensions[name]}")
    if indexed:
        validate_shot_index(directory / "shots.csv", dimensions, hashes)
    return len(dimensions)


def paeth_sample(left: int, above: int, diagonal: int) -> int:
    prediction = left + above - diagonal
    a, b, c = abs(prediction - left), abs(prediction - above), abs(prediction - diagonal)
    if a <= b and a <= c:
        return left
    return above if b <= c else diagonal


def read_png_row(file, previous: bytes, channels: int) -> bytes:
    row = file.read(len(previous) + 1)
    if len(row) != len(previous) + 1:
        raise ValueError("decoded PNG scanline is incomplete")
    mode, data = row[0], row[1:]
    if not mode:
        return data
    result = bytearray(data)
    for i, value in enumerate(data):
        left = result[i - channels] if i >= channels else 0
        above = previous[i]
        if mode == 1:
            prediction = left
        elif mode == 2:
            prediction = above
        elif mode == 3:
            prediction = (left + above) // 2
        else:
            prediction = paeth_sample(left, above, previous[i - channels] if i >= channels else 0)
        result[i] = (value + prediction) & 0xff
    return bytes(result)


def write_png_chunk(stream, kind: bytes, data: bytes):
    stream.write(struct.pack(">I4s", len(data), kind))
    stream.write(data)
    stream.write(struct.pack(">I", zlib.crc32(data, zlib.crc32(kind))))


def compare_shot_rows(left, right, width: int, left_channels: int, right_channels: int, crop: tuple,
                      threshold: int, ignore_alpha: bool, output) -> dict:
    x, y, w, h = crop
    channels = 3 if ignore_alpha else max(left_channels, right_channels)
    stats = [{"channel": name, "max": 0, "sum": 0, "changed": 0} for name in "RGBA"[:channels]]
    changed = 0
    min_x, min_y, max_x, max_y = x + w, y + h, -1, -1
    previous_left, previous_right = bytes(width * left_channels), bytes(width * right_channels)
    compressor = zlib.compressobj() if output else None
    if output:
        output.write(b"\x89PNG\r\n\x1a\n")
        write_png_chunk(output, b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
    for row in range(y + h):
        previous_left = read_png_row(left, previous_left, left_channels)
        previous_right = read_png_row(right, previous_right, right_channels)
        if row < y:
            continue
        heat = bytearray(1 + 3 * w) if output else None
        if previous_left != previous_right or left_channels != right_channels:
            for col in range(x, x + w):
                worst = 0
                for i, channel_stats in enumerate(stats):
                    a = previous_left[col * left_channels + i] if i < left_channels else 255
                    b = previous_right[col * right_channels + i] if i < right_channels else 255
                    delta = abs(a - b)
                    worst = max(worst, delta)
                    channel_stats["max"] = max(channel_stats["max"], delta)
                    channel_stats["sum"] += delta
                    channel_stats["changed"] += delta > threshold
                if worst > threshold:
                    changed += 1
                    min_x, min_y = min(min_x, col), min(min_y, row)
                    max_x, max_y = max(max_x, col), max(max_y, row)
                    if heat is not None:
                        at = 1 + 3 * (col - x)
                        heat[at], heat[at + 1] = min(255, 32 + 2 * worst), worst // 2
        if compressor is not None:
            chunk = compressor.compress(heat)
            if chunk:
                write_png_chunk(output, b"IDAT", chunk)
    if compressor is not None:
        write_png_chunk(output, b"IDAT", compressor.flush())
        write_png_chunk(output, b"IEND", b"")
    for stat in stats:
        stat["mean"] = stat.pop("sum") / (w * h)
    return {"changed_pixels": changed, "total_pixels": w * h, "changed_percent": changed * 100.0 / (w * h),
            "bounds": None if not changed else {"x": min_x, "y": min_y, "width": max_x - min_x + 1,
                                                "height": max_y - min_y + 1}, "channels": stats}


@dataclass(frozen=True)
class ShotComparison:
    threshold: int = 0
    max_changed_pixels: int = 0
    crop: tuple[int, ...] | None = None
    ignore_alpha: bool = False
    diff_image: str | None = None
    shot: tuple[str, ...] = ()
    max_total_changed_pixels: int | None = None
    details: int | None = None


def compare_shot_files(left_path: Path, right_path: Path, args: ShotComparison) -> dict:
    report = {"left": str(left_path), "right": str(right_path), "threshold": args.threshold, "passed": False}
    with (tempfile.SpooledTemporaryFile(max_size=8 << 20) as left,
          tempfile.SpooledTemporaryFile(max_size=8 << 20) as right):
        w, h, left_channels = read_screenshot(left_path, left.write)
        right_w, right_h, right_channels = read_screenshot(right_path, right.write)
        report.update(left_size=[w, h], right_size=[right_w, right_h])
        if (w, h) == (right_w, right_h):
            crop = tuple(args.crop) if args.crop else (0, 0, w, h)
            x, y, crop_w, crop_h = crop
            if x < 0 or y < 0 or crop_w <= 0 or crop_h <= 0 or x + crop_w > w or y + crop_h > h:
                raise ValueError("the comparison crop must fit inside both screenshots")
            left.seek(0)
            right.seek(0)
            if args.diff_image:
                target = Path(args.diff_image).absolute()
                if target.exists() or target.is_symlink():
                    raise ValueError(f"the diff image already exists at {target}")
                with tempfile.TemporaryDirectory(dir=target.parent, prefix=".screenshot-diff-") as stage:
                    path = Path(stage) / "diff.png"
                    with path.open("wb") as diff:
                        stats = compare_shot_rows(left, right, w, left_channels, right_channels, crop,
                                                  args.threshold, args.ignore_alpha, diff)
                    os.link(path, target)
                report["diff_image"] = str(target)
            else:
                stats = compare_shot_rows(left, right, w, left_channels, right_channels, crop,
                                          args.threshold, args.ignore_alpha, None)
            report.update(stats, crop=crop, passed=stats["changed_pixels"] <= args.max_changed_pixels,
                          max_changed_pixels=args.max_changed_pixels)
        else:
            report["problem"] = "screenshots have different dimensions"
    return report


def compare_shot_folders(left: Path, right: Path, args: ShotComparison) -> dict:
    if left.is_symlink() or right.is_symlink() or not (left.is_dir() and right.is_dir()):
        raise ValueError("folder comparison requires two real screenshot folders")
    if args.diff_image:
        raise ValueError("--diff-image requires two screenshot files")
    left_files = {path.name: path for path in left.glob("*.png")}
    right_files = {path.name: path for path in right.glob("*.png")}
    if args.shot:
        wanted = set(args.shot)
        left_files = {name: path for name, path in left_files.items() if name in wanted}
        right_files = {name: path for name, path in right_files.items() if name in wanted}
    else:
        wanted = left_files.keys() | right_files.keys()
    if not wanted:
        raise ValueError("no screenshots found in either folder")
    missing_left = sorted(wanted - left_files.keys())
    missing_right = sorted(wanted - right_files.keys())
    total_pixels = changed_pixels = compared = failed = 0
    matched = sorted(left_files.keys() & right_files.keys())
    good_details, bad_details = [], []
    for name in matched:
        try:
            result = compare_shot_files(left_files[name], right_files[name], args)
        except (OSError, ValueError) as exc:
            result = {"passed": False, "problem": str(exc)}
        if "total_pixels" in result:
            compared += 1
            total_pixels += result["total_pixels"]
            changed_pixels += result["changed_pixels"]
        failed += not result["passed"]
        entries = good_details if result["passed"] else bad_details
        if args.details is None or len(entries) < args.details:
            entries.append(dict(result, name=name))
    details = (bad_details + good_details)[:args.details]
    cap = args.max_total_changed_pixels
    total_over_budget = cap is not None and changed_pixels > cap
    return {"left": str(left), "right": str(right), "compared": compared, "failed": failed,
            "missing_left": missing_left, "missing_right": missing_right, "total_pixels": total_pixels,
            "changed_pixels": changed_pixels, "max_total_changed_pixels": cap, "total_over_budget": total_over_budget,
            "details": details, "omitted": len(matched) - len(details),
            "passed": not (failed or missing_left or missing_right or total_over_budget)}


def cmd_compare_shots(args) -> int:
    budgets = (args.max_changed_pixels, args.max_total_changed_pixels, args.details)
    if not 0 <= args.threshold <= 255 or any(count is not None and count < 0 for count in budgets):
        raise ValueError("the channel threshold must be 0 to 255 and counts must be nonnegative")
    if args.shot and any(not name.endswith(".png") or not _NAME.fullmatch(name[:-4]) for name in args.shot):
        raise ValueError("--shot needs a PNG filename such as frame_00000001.png")
    left, right = Path(args.left), Path(args.right)
    options = ShotComparison(args.threshold, args.max_changed_pixels, tuple(args.crop) if args.crop else None,
                             args.ignore_alpha, args.diff_image, tuple(args.shot or ()),
                             args.max_total_changed_pixels, args.details)
    if left.is_dir() or right.is_dir():
        report = compare_shot_folders(left, right, options)
        if args.json:
            print(json.dumps(report, indent=2))
        else:
            print(f"{report['compared']} screenshots compared, {report['changed_pixels']} pixels changed")
            for key, folder in (("missing_left", left), ("missing_right", right)):
                for name in report[key]:
                    print(f"{folder / name}: missing", file=sys.stderr)
            for detail in report["details"]:
                if not detail["passed"]:
                    print(f"{detail['name']}: {detail.get('problem', 'changed-pixel budget exceeded')}", file=sys.stderr)
            if report["omitted"]:
                print(f"{report['omitted']} file comparisons omitted")
            if report["total_over_budget"]:
                print("Total changed-pixel budget exceeded", file=sys.stderr)
        return int(not report["passed"])
    if args.shot or args.details is not None or args.max_total_changed_pixels is not None:
        raise ValueError("--shot, --details, and --max-total-changed-pixels require screenshot folders")
    report = compare_shot_files(left, right, options)
    if args.json:
        print(json.dumps(report, indent=2))
    elif "problem" in report:
        print(report["problem"], file=sys.stderr)
    else:
        print(f"{report['changed_pixels']} of {report['total_pixels']} pixels changed ({report['changed_percent']:.3f}%)")
        if bounds := report["bounds"]:
            print(f"Changed region starts at ({bounds['x']}, {bounds['y']}) and covers {bounds['width']}x{bounds['height']} pixels")
    return int(not report["passed"])


def screenshot_tile(path: Path, tile_width: int, tile_height: int, backdrop: bytes, upscale: bool):
    with tempfile.SpooledTemporaryFile(max_size=8 << 20) as image:
        width, height, channels = read_screenshot(path, image.write)
        if tile_width * height <= tile_height * width:
            fit_width, fit_height = tile_width, max(1, tile_width * height // width)
        else:
            fit_width, fit_height = max(1, tile_height * width // height), tile_height
        if not upscale and width <= tile_width and height <= tile_height:
            fit_width, fit_height = width, height
        image.seek(0)
        previous = bytes(width * channels)
        decoded_y = -1
        offsets = [min(width - 1, (2 * x + 1) * width // (2 * fit_width)) * channels for x in range(fit_width)]
        pixels = bytearray(fit_width * fit_height * 3)
        for y in range(fit_height):
            source_y = min(height - 1, (2 * y + 1) * height // (2 * fit_height))
            while decoded_y < source_y:
                previous = read_png_row(image, previous, channels)
                decoded_y += 1
            for x, source_x in enumerate(offsets):
                at = (y * fit_width + x) * 3
                alpha = previous[source_x + 3] if channels == 4 else 255
                if alpha == 255:
                    pixels[at:at + 3] = previous[source_x:source_x + 3]
                else:
                    for channel in range(3):
                        sample = previous[source_x + channel]
                        pixels[at + channel] = (sample * alpha + backdrop[channel] * (255 - alpha) + 127) // 255
        return pixels, fit_width, fit_height


def write_screenshot_sheet(stream, members: list[Path], columns: int, tile_width: int, tile_height: int,
                           gap: int, backdrop: bytes, upscale: bool) -> dict:
    rows = (len(members) + columns - 1) // columns
    width, height = columns * (tile_width + gap) + gap, rows * (tile_height + gap) + gap
    if width > 32768 or height > 32768 or width * height > 64 * 1024 * 1024:
        raise ValueError("the sheet exceeds the image size limit")
    stream.write(b"\x89PNG\r\n\x1a\n")
    write_png_chunk(stream, b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
    compressor = zlib.compressobj()
    canvas = backdrop * width

    def write_row(row):
        if chunk := compressor.compress(b"\0" + row):
            write_png_chunk(stream, b"IDAT", chunk)

    placed = []
    for row in range(rows):
        for _ in range(gap):
            write_row(canvas)
        tiles = []
        for column, path in enumerate(members[row * columns:(row + 1) * columns]):
            data, w, h = screenshot_tile(path, tile_width, tile_height, backdrop, upscale)
            x = gap + column * (tile_width + gap) + (tile_width - w) // 2
            y = gap + (tile_height - h) // 2
            tiles.append((data, x, y, w, h))
            placed.append({"file": path.name, "x": x, "y": row * (tile_height + gap) + y, "width": w, "height": h})
        for y in range(gap, gap + tile_height):
            pixels = bytearray(canvas)
            for data, left, top, w, h in tiles:
                if top <= y < top + h:
                    start = (y - top) * w * 3
                    pixels[left * 3:(left + w) * 3] = data[start:start + w * 3]
            write_row(pixels)
    for _ in range(gap):
        write_row(canvas)
    write_png_chunk(stream, b"IDAT", compressor.flush())
    write_png_chunk(stream, b"IEND", b"")
    return {"width": width, "height": height, "columns": columns, "rows": rows, "images": placed}


def cmd_screenshot_sheet(args) -> int:
    directory, target = Path(args.folder), Path(args.output).absolute()
    if directory.is_symlink() or not directory.is_dir():
        raise ValueError("expected a real screenshot folder")
    tile_width, tile_height = args.tile
    if not (1 <= args.columns <= 64 and 1 <= tile_width <= 2048 and 1 <= tile_height <= 2048 and 0 <= args.gap <= 128):
        raise ValueError("expected 1 to 64 columns, tile dimensions of 1 to 2048, and a gap of 0 to 128")
    if not re.fullmatch(r"[0-9a-fA-F]{6}", args.background):
        raise ValueError("--background takes six hexadecimal digits")
    if target.suffix.lower() != ".png" or target.exists() or target.is_symlink():
        raise ValueError("expected a new .png output file")
    available = {path.name: path for path in directory.glob("*.png")}
    if args.order == "capture":
        if args.shot:
            raise ValueError("--order capture and --shot both specify screenshot order")
        dimensions = {}
        for name, path in available.items():
            width, height, _ = read_screenshot(path)
            dimensions[name] = f"{width}x{height}"
        selected = validate_shot_index(directory / "shots.csv", dimensions, [])
    else:
        selected = list(dict.fromkeys(args.shot)) if args.shot else sorted(available)
    if not selected:
        raise ValueError("no PNG screenshots found")
    if missing := [name for name in selected if name not in available]:
        raise ValueError(f"missing screenshot {missing[0]}")
    with tempfile.TemporaryDirectory(dir=target.parent, prefix=".screenshot-sheet-") as stage:
        candidate = Path(stage) / "sheet.png"
        with candidate.open("wb") as stream:
            report = write_screenshot_sheet(stream, [available[name] for name in selected], min(args.columns, len(selected)),
                                            tile_width, tile_height, args.gap, bytes.fromhex(args.background), args.upscale)
        os.link(candidate, target)
    if args.json:
        print(json.dumps(dict(report, output=str(target)), indent=2))
    else:
        print(f"Wrote {len(selected)} screenshots at {report['width']}x{report['height']} to {target}")
    return 0


def run_scene(command: list[str], name: str, scene: dict, out: Path, save: Path | None, shots: bool,
              timeout: float | None = None, tag: str = "", audio: bool = False, shot_frames: str | None = None,
              timing: bool = False, timing_frames=None, require_audio_signal: bool = False, shot_index: bool = False,
              cancelled: Event | None = None, save_only: bool = False, max_profile_bytes: int | None = None) -> Run:
    """Run a scene against private copies and publish its outputs together."""
    save_name = f"{name}{tag}.save"
    if save is not None:
        check_save_paths(save, out / save_name)
        if not save.is_dir():
            raise ValueError(f"{name}: no starting data folder at {save}")
    log = out / f"{name}{tag}.log"
    target = out / f"{name}{tag}.txt"
    limit = scene_timeout(scene, timeout)
    problems = []
    stopped = False
    recorded = None
    timing_result = None
    shot_count = None
    required_shots = scene.get("require", {}).get("shots", [])
    scheduled_shots = named_script_shots(scene.get("script", []), scene["frames"]) if required_shots else {}
    with output_stage(out, ".toad-replay-") as stage:
        work = stage / save_name
        if save is not None:
            copy_replay_profile(save, work, save_only, max_profile_bytes)
        else:
            work.mkdir()
        script = stage / f"{name}.script.txt"
        script.write_text("\n".join(scene.get("script", [])) + "\n", encoding="utf-8")
        raw = stage / "hashes.raw"
        raw.touch()
        screenshots = stage / f"{name}{tag}.shots" if shots or shot_frames is not None or required_shots or shot_index else None
        if screenshots is not None:
            screenshots.mkdir()
        recording = stage / f"{name}{tag}.wav" if audio else None
        env = scene_env(scene, work, script, raw, screenshots, recording, shot_frames, shot_index)
        timing_csv = stage / f"{name}{tag}.timing.csv" if timing else None
        if timing_csv is not None:
            for key in tuple(env):
                if key.upper() == "TOAD_GPU_TIMING":
                    del env[key]
            env["TOAD_GPU_TIMING"] = str(timing_csv)
        pending_log = stage / log.name
        start = time.monotonic()
        with pending_log.open("wb") as lf:
            if cancelled is not None and cancelled.is_set():
                raise InterruptedError("replay cancelled")
            proc = subprocess.Popen(command, env=env, stdout=lf, stderr=subprocess.STDOUT)
            try:
                code = wait_for_run(proc, limit, cancelled)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                code = -1
                stopped = True
                problems.append(f"stopped after {limit:g} s")
            except (KeyboardInterrupt, InterruptedError):
                proc.kill()
                proc.wait()
                raise
        wall = time.monotonic() - start
        picture_file = stage / target.name
        hashes = []
        try:
            hashes = read_hashes(raw)
        except ValueError as exc:
            problems.append(f"invalid picture hashes: {exc}")
            raw.replace(picture_file)
        else:
            if not hashes:
                problems.append("the game wrote no picture hashes")
            with picture_file.open("w", encoding="utf-8") as file:
                for line in hashes:
                    file.write(line + "\n")
        outputs = [script, pending_log, picture_file, work]
        if screenshots is not None:
            outputs.append(screenshots)
            try:
                shot_count = inspect_shots(screenshots, hashes, shot_frames,
                                           {shot: scheduled_shots.get(shot) for shot in required_shots}, shot_index)
            except (OSError, ValueError, csv.Error) as exc:
                problems.append(f"invalid screenshot capture: {exc}")
        targets = {file.name: file for file in outputs}
        if recording is not None:
            try:
                recorded = inspect_audio(recording, out / recording.name, measure_levels=require_audio_signal)
            except (EOFError, OSError, ValueError, wave.Error) as exc:
                problems.append(f"invalid audio capture: {exc or 'incomplete WAV header'}")
            else:
                if require_audio_signal and not audio_has_signal(recorded):
                    problems.append("the audio capture contains only silence")
            targets[recording.name] = recording if recording.is_file() else None
        if timing_csv is not None:
            try:
                picture_frames = (parse_hash_line(line).frame for line in hashes)
                timing_result = timing_summary(timing_csv, out / timing_csv.name, timing_frames, picture_frames)
            except (OSError, ValueError, csv.Error) as exc:
                problems.append(f"invalid timing capture: {exc}")
            targets[timing_csv.name] = timing_csv if timing_csv.is_file() else None
        if cancelled is not None and cancelled.is_set():
            raise InterruptedError("replay cancelled")
        publish_staged(out.resolve(), stage, targets)
    if code != 0 and not stopped:  # first: what else is wrong mostly follows from it
        problems.insert(0, f"the game exited with {code}")
    return Run(code=code, wall=wall, hashes=target, log=log, problems=problems, audio=recorded,
               shots=out / screenshots.name if screenshots is not None else None,
               shot_count=shot_count, timing=timing_result)


def cmd_run(args) -> int:
    if args.times < 1:
        raise ValueError("--times takes 1 or more")
    if not 1 <= args.jobs <= 64:
        raise ValueError("--jobs takes between 1 and 64")
    if args.max_profile_bytes is not None and not 0 <= args.max_profile_bytes <= MAX_FRAME:
        raise ValueError("--max-profile-bytes must fit a nonnegative 64-bit whole number")
    if args.timeout is not None and not valid_timeout(args.timeout):
        raise ValueError("--timeout takes a finite number of seconds greater than zero")
    if args.audio_tolerance is not None and not 0 <= args.audio_tolerance <= 65535:
        raise ValueError("--audio-tolerance must be between 0 and 65535")
    if args.shot_frames is not None:
        parse_frames(args.shot_frames)
    if not 0 <= args.shot_limit <= MAX_FRAME or not 0 <= args.shot_byte_limit <= MAX_FRAME:
        raise ValueError("screenshot limits must fit a nonnegative 64-bit whole number")
    if args.window_size is not None:
        match = re.fullmatch(r"([0-9]{1,5})[xX]([0-9]{1,5})", args.window_size)
        if not match or not all(64 <= int(value) <= 16384 for value in match.groups()):
            raise ValueError("--window-size takes <width>x<height> (64 to 16384 each)")
    timing_frames = parse_frames(args.timing_frames)
    if args.wall_p95_ms is not None and not valid_timeout(args.wall_p95_ms):
        raise ValueError("--wall-p95-ms takes a finite number of milliseconds greater than zero")
    timing_policy = TimingPolicy(
        timing_frames, Path(args.expected_timing).resolve() if args.expected_timing else None,
        [timing_budget(value, TIMING_METRICS, TIMING_STATS) for value in args.limit_ms],
        [timing_budget(value, TIMING_METRICS, TIMING_STATS) for value in args.regression_ms],
        [timing_budget(value, TIMING_COUNTS, COUNT_STATS) for value in args.regression_count],
    )
    if (timing_policy.regressions or timing_policy.counters) and timing_policy.baseline is None:
        raise ValueError("regression budgets require --expected-timing")
    if timing_policy.baseline is not None and not timing_policy.baseline.is_dir():
        raise ValueError(f"--expected-timing: no baseline folder at {timing_policy.baseline}")
    if args.save and not Path(args.save).is_dir():
        # (else every scene would start from an empty data folder and be compared as if from this one)
        raise ValueError(f"--save: no data folder at {args.save}")
    if not Path(args.game).is_file():
        raise ValueError(f"--game: no program at {args.game}")
    if args.junit:
        junit_destination(args.junit)
    validated = validated_scenes(args.scenes)
    requested = select_scenes(validated, args.only)
    scenes = select_scenes(validated, args.only, args.with_dependencies)
    out = Path(args.out).resolve()
    report_target = out / RUN_REPORT
    if args.write_report and (report_target.is_symlink() or (report_target.exists() and not report_target.is_file())):
        raise ValueError(f"replay report destination must be a regular file: {report_target}")
    initial_save = Path(args.save).resolve() if args.save else None
    if initial_save is not None and out.is_relative_to(initial_save):
        raise ValueError(f"the output folder {out} is inside the starting data folder {initial_save}")
    expected = Path(args.expected).resolve() if args.expected else None
    expected_audio = Path(args.expected_audio).resolve() if args.expected_audio else None
    expected_shots = Path(args.expected_shots).resolve() if args.expected_shots else None
    if (args.shot_threshold or args.max_shot_changes) and expected_shots is None:
        raise ValueError("screenshot tolerances require --expected-shots")
    if not 0 <= args.shot_threshold <= 255 or args.max_shot_changes < 0:
        raise ValueError("--shot-threshold must be 0 to 255 and --max-shot-changes must be nonnegative")
    if expected_shots == out:
        raise ValueError("--expected-shots must use a different folder from --out")
    if expected == out:
        raise ValueError("--expected must use a different folder from --out")
    if expected_audio == out:
        raise ValueError("--expected-audio must use a different folder from --out")
    if timing_policy.baseline == out:
        raise ValueError("--expected-timing must use a different folder from --out")
    if initial_save is not None or expected is not None or expected_audio is not None or expected_shots is not None or timing_policy.baseline:
        # A repeated run publishes individual files and a canonical copy of the first run.
        output_count = args.times + int(args.times > 1)
        for name in scenes:
            for index in range(output_count):
                stem = name if index == 0 else f"{name}.run{index}"
                if initial_save is not None:
                    check_save_paths(initial_save, out / f"{stem}.save")
                if expected is not None and paths_alias(expected / f"{name}.txt", out / f"{stem}.txt"):
                    raise ValueError(f"{name}: an expected hash file aliases a run output")
                if expected_audio is not None and paths_alias(expected_audio / f"{name}.wav", out / f"{stem}.wav"):
                    raise ValueError(f"{name}: an expected WAV file aliases a run output")
                if expected_shots is not None and paths_alias(expected_shots / f"{name}.shots", out / f"{stem}.shots"):
                    raise ValueError(f"{name}: an expected screenshot folder aliases a run output")
                if timing_policy.baseline is not None and paths_alias(
                    timing_policy.baseline / f"{name}.timing.csv", out / f"{stem}.timing.csv"
                ):
                    raise ValueError(f"{name}: an expected timing file aliases a run output")
    command = [str(Path(args.game).absolute()), "--game", args.game_dir]
    if args.window_size is not None:
        command += ["--window-size", args.window_size]
    if args.shot_limit:
        command += ["--shot-limit", str(args.shot_limit)]
    if args.shot_byte_limit:
        command += ["--shot-byte-limit", str(args.shot_byte_limit)]
    if args.dry_run:
        return report_run_plan(args, command, scenes, requested, out, initial_save, expected, expected_audio,
                               expected_shots, timing_policy)
    out.mkdir(parents=True, exist_ok=True)
    with lock_output(out, ".replay-run.lock"):
        return run_scenes(args, command, scenes, out, initial_save, expected, expected_audio, expected_shots, timing_policy)


def report_run_plan(args, command, scenes, requested, out, initial_save, expected, expected_audio, expected_shots,
                    timing_policy) -> int:
    entries = []
    problems = []
    if out.exists() and not out.is_dir():
        problems.append(f"output path {out} must be a directory")
    for name, scene in scenes.items():
        parent = scene.get("after")
        if parent is None:
            source = str(initial_save) if initial_save is not None else None
            source_kind = "starting_profile" if initial_save is not None else "empty"
        else:
            source = str(out / f"{parent}.save")
            source_kind = "current_run" if parent in scenes else "existing_output"
            if source_kind == "existing_output" and not Path(source).is_dir():
                problems.append(f"{name}: missing prerequisite data folder {source}")
        schedule = script_timeline(scene.get("script", []), scene["frames"])
        profile = None
        if source is not None and source_kind != "current_run" and (args.save_only or args.max_profile_bytes is not None):
            if Path(source).is_dir():
                try:
                    profile = profile_stats(Path(source), args.save_only, args.max_profile_bytes)
                except (OSError, ValueError) as exc:
                    problems.append(f"{name}: {exc}")
        baseline_files = {}
        for field, root, suffix in (("expected_hash_file", expected, ".txt"),
                                    ("expected_audio_file", expected_audio, ".wav"),
                                    ("expected_timing_file", timing_policy.baseline, ".timing.csv")):
            baseline = root / (name + suffix) if root is not None else None
            baseline_files[field] = str(baseline) if baseline is not None else None
            if baseline is not None and not baseline.is_file():
                problems.append(f"{name}: missing baseline file {baseline}")
        shot_folder = expected_shots / f"{name}.shots" if expected_shots is not None else None
        baseline_files["expected_shot_folder"] = str(shot_folder) if shot_folder is not None else None
        if shot_folder is not None and (shot_folder.is_symlink() or not shot_folder.is_dir()):
            problems.append(f"{name}: missing or linked screenshot baseline {shot_folder}")
        entries.append({
            "name": name, "requested": name in requested, "after": parent, "source": source,
            "source_kind": source_kind, "latest_frame": schedule["end_frame"],
            "profile_copy": "save-only" if args.save_only else "full", "profile_inventory": profile,
            "conditional_end": schedule["conditional_end"], "instructions": len(schedule["steps"]),
            "timeout_seconds": scene_timeout(scene, args.timeout),
            "hash_file": str(out / f"{name}.txt"), "log_file": str(out / f"{name}.log"),
            **baseline_files,
        })
    if args.json:
        print(json.dumps({"passed": not problems, "dry_run": True, "command": command, "out": str(out),
                          "repeats": args.times, "jobs": min(args.times, args.jobs), "scenes": entries, "problems": problems,
                          "junit": str(Path(args.junit).absolute()) if args.junit else None}, indent=2))
    else:
        for entry in entries:
            source = entry["source"] or "empty profile"
            print(f"{entry['name']}: {args.times} run(s), through frame {entry['latest_frame']}, starting from {source}")
        for problem in problems:
            print(problem, file=sys.stderr)
    return int(bool(problems))


@contextmanager
def replay_repeats(count, jobs, launch):
    if jobs == 1 or count == 1:
        yield (launch(index, None) for index in range(count))
        return
    cancelled = Event()
    executor = ThreadPoolExecutor(max_workers=min(count, jobs), thread_name_prefix="replay")
    try:
        # Submit only one pending future per worker and always consume in repeat order.
        def ordered():
            pending = {index: executor.submit(launch, index, cancelled) for index in range(min(count, jobs))}
            for index in range(count):
                result = pending.pop(index).result()
                if index + jobs < count:
                    pending[index + jobs] = executor.submit(launch, index + jobs, cancelled)
                yield result
        yield ordered()
    finally:
        cancelled.set()
        executor.shutdown(wait=True, cancel_futures=True)


def run_scenes(args, command, scenes, out, initial_save, expected, expected_audio, expected_shots,
               timing_policy: TimingPolicy):
    results = {}
    progress = sys.stderr if args.json else sys.stdout
    timing = (args.gpu_timing or args.timing_frames is not None or args.wall_p95_ms is not None
              or bool(timing_policy.limits) or timing_policy.baseline is not None)
    capture_audio = args.audio or expected_audio is not None or args.require_audio_signal or args.audio_tolerance is not None
    capture_shots = args.shots or expected_shots is not None or bool(args.shot_limit or args.shot_byte_limit)
    shot_options = ShotComparison(threshold=args.shot_threshold, max_changed_pixels=args.max_shot_changes, details=10)
    for name, scene in scenes.items():
        result = {"name": name, "status": "failed", "problems": [], "runs": []}
        if required_shots := scene.get("require", {}).get("shots"):
            schedule = named_script_shots(scene.get("script", []), scene["frames"])
            result["required_shots"] = {shot: schedule.get(shot) for shot in required_shots}
        results[name] = result
        if "after" in scene:
            prerequisite = scene["after"]
            if prerequisite in results and results[prerequisite]["status"] != "passed":
                result["status"] = "skipped"
                result["problems"].append(f"skipped because {prerequisite} failed")
                continue
            save = out / f"{prerequisite}.save"
            if not save.is_dir():
                result["status"] = "skipped"
                result["problems"].append(f"starts after {prerequisite}, whose data folder isn't in {out}")
                continue
        else:
            save = initial_save
        runs = []
        problems = result["problems"]
        expected_profile = None
        if timing_policy.baseline is not None:
            csv_path = timing_policy.baseline / f"{name}.timing.csv"
            try:
                expected_profile = timing_summary(csv_path, csv_path, timing_policy.frames)
            except (OSError, ValueError, csv.Error) as exc:
                problems.append(f"expected timing {csv_path}: {exc}")
            result["expected_timing"] = expected_profile
        def launch(n, cancelled):
            tag = f".run{n + 1}" if args.times > 1 else ""
            try:
                return run_scene(command, name, scene, out, save, capture_shots, args.timeout, tag,
                                audio=capture_audio, shot_frames=args.shot_frames, timing=timing,
                                timing_frames=timing_policy.frames,
                                require_audio_signal=args.require_audio_signal, shot_index=args.shot_index, cancelled=cancelled,
                                save_only=args.save_only, max_profile_bytes=args.max_profile_bytes)
            except (OSError, ValueError) as exc:
                return exc
        with replay_repeats(args.times, args.jobs, launch) as repeats:
            for n, run in enumerate(repeats):
                tag = f".run{n + 1}" if args.times > 1 else ""
                if isinstance(run, Exception):
                    result["runs"].append({"error": str(run)})
                    problems.append(f"run {n + 1}: {run}")
                    if args.jobs == 1:
                        break
                    continue
                runs.append(run)
                detail = {"exit_code": run.code, "seconds": run.wall, "hashes": str(run.hashes), "log": str(run.log)}
                if capture_audio:
                    detail["audio"] = run.audio.report() if run.audio else None
                if run.shots is not None:
                    detail["shots"] = str(run.shots)
                    detail["shot_count"] = run.shot_count
                    if args.shot_index:
                        detail["shot_index"] = str(run.shots / "shots.csv")
                if timing:
                    detail["timing"] = run.timing
                result["runs"].append(detail)
                if args.diagnose_log or args.require_clean_log:
                    try:
                        diagnostics = log_summary(run.log)
                    except (OSError, ValueError) as exc:
                        problems.append(f"run {n + 1}: could not inspect its log: {exc}")
                    else:
                        detail["diagnostics"] = diagnostics
                        if args.require_clean_log:
                            problems.extend(f"run {n + 1}: {message}" for message in log_completion_problems(diagnostics))
                if expected_shots is not None and run.shots is not None:
                    baseline = expected_shots / f"{name}.shots"
                    try:
                        comparison = compare_shot_folders(baseline, run.shots, shot_options)
                    except (OSError, ValueError) as exc:
                        problems.append(f"run {n + 1}: expected screenshots {baseline}: {exc}")
                    else:
                        detail["expected_shots"] = comparison
                        if not comparison["passed"]:
                            missing = len(comparison["missing_left"]) + len(comparison["missing_right"])
                            problems.append(f"run {n + 1}: expected screenshots: {comparison['failed']} failed, {missing} missing")
                print(f"{name}{tag}: finished in {run.wall:.1f} s -> {run.hashes}", file=progress)
                if run.timing:
                    wall = run.timing["metrics"].get("wall_ms")
                    if wall:
                        print(f"{name}{tag}: wall-time p95 {wall['p95']:.2f} ms ({wall['samples']} samples)", file=progress)
                        if args.wall_p95_ms is not None and wall["p95"] > args.wall_p95_ms:
                            problems.append(f"run {n + 1}: wall-time p95 {wall['p95']:.2f} ms exceeds {args.wall_p95_ms:g} ms")
                    elif args.wall_p95_ms is not None:
                        problems.append(f"run {n + 1}: no wall-time samples for the p95 limit")
                    budget_problems = absolute_timing_problems(run.timing["metrics"], timing_policy.limits)
                    if expected_profile is not None:
                        same, changes, counts = timing_changes(expected_profile, run.timing)
                        detail["timing_comparison"] = {"same_frames": same, "changes_ms": changes, "count_changes": counts}
                        budget_problems.extend(regression_problems(same, changes, counts, timing_policy))
                    problems.extend(f"run {n + 1}: {message}" for message in budget_problems)
        for run in runs:
            problems.extend(run.problems)
        if len(runs) != args.times:
            continue
        first = runs[0]
        if expected_audio is not None and any(run.audio for run in runs):
            baseline = expected_audio / f"{name}.wav"
            try:
                reference = inspect_audio(baseline, baseline)
            except (EOFError, OSError, ValueError, wave.Error) as exc:
                problems.append(f"expected audio {baseline}: {exc or 'incomplete WAV header'}")
            else:
                for index, run in enumerate(runs):
                    if run.audio is None:
                        continue
                    try:
                        audio_result = compare_audio(reference, run.audio, args.audio_tolerance or 0)
                    except (EOFError, OSError, ValueError, wave.Error) as exc:
                        problems.append(f"expected audio {baseline}, run {index + 1}: {exc or 'incomplete WAV header'}")
                        continue
                    result["runs"][index]["expected_audio"] = audio_result
                    if index == 0:
                        result["expected_audio"] = audio_result
                    if not audio_result["equal"]:
                        prefix = "expected audio" if index == 0 else f"expected audio for run {index + 1}"
                        problems.append(f"{prefix}: {audio_result['message']}")
        for other in runs[1:]:
            if first.audio and other.audio:
                try:
                    comparison = compare_audio(first.audio, other.audio, args.audio_tolerance or 0)
                except (EOFError, OSError, ValueError, wave.Error) as exc:
                    problems.append(f"could not compare audio in {other.hashes.stem}: {exc}")
                else:
                    if not comparison["equal"]:
                        problems.append(f"audio in {other.hashes.stem} differs from run 1: {comparison['message']}")
            try:
                same, text = compare_lines(read_hashes(first.hashes), read_hashes(other.hashes))
            except (OSError, ValueError) as exc:
                if not (first.problems or other.problems):
                    problems.append(f"could not compare {other.hashes.name}: {exc}")
                continue
            print(f"{name}: run 1 and {other.hashes.name}: {text}", file=progress)
            if not same:
                problems.append(f"not deterministic: {text}")
        if args.times > 1:
            try:
                with output_stage(out, ".toad-replay-") as stage:
                    hashes = stage / f"{name}.txt"
                    log = stage / f"{name}.log"
                    save = stage / f"{name}.save"
                    shutil.copyfile(first.hashes, hashes)
                    shutil.copyfile(first.log, log)
                    shutil.copytree(out / f"{name}.run1.save", save)
                    targets = {file.name: file for file in (hashes, log, save)}
                    if capture_audio:
                        audio = stage / f"{name}.wav"
                        if first.audio:
                            shutil.copyfile(first.audio.path, audio)
                        targets[audio.name] = audio if first.audio else None
                    if first.shots is not None:
                        shots = stage / f"{name}.shots"
                        shutil.copytree(first.shots, shots)
                        targets[shots.name] = shots
                    if timing:
                        timing_csv = stage / f"{name}.timing.csv"
                        if first.timing:
                            shutil.copyfile(first.timing["path"], timing_csv)
                        targets[timing_csv.name] = timing_csv if first.timing else None
                    publish_staged(out, stage, targets)
            except (OSError, ValueError) as exc:
                problems.append(f"could not publish the scene's run output: {exc}")
        try:
            lines = read_hashes(first.hashes)
        except (OSError, ValueError) as exc:
            if not problems:
                problems.append(f"captured hashes: {exc}")
            continue
        problems += check_requirements(lines, scene.get("require", {}))
        if expected:
            want_file = expected / f"{name}.txt"
            if not want_file.exists():
                problems.append(f"no expected hashes ({want_file})")
            else:
                frames = parse_frames(scene.get("check"))
                try:
                    same, detail = compare_lines(select(read_hashes(want_file), frames), select(lines, frames))
                except (OSError, ValueError) as exc:
                    problems.append(f"expected hashes: {exc}")
                else:
                    if not same:
                        problems.append(f"expected hashes: {detail}")
        if not problems:
            result["status"] = "passed"
    passed = all(result["status"] == "passed" for result in results.values())
    if args.write_report:
        write_run_report(out, results, args.shot_frames, args.shot_index)
    if args.junit:
        write_replay_junit(args.junit, results.values())
    if args.json:
        print(json.dumps({"passed": passed, "jobs": min(args.times, args.jobs), "scenes": list(results.values())}, indent=2))
    else:
        print()
        for name, result in results.items():
            problems = result["problems"]
            print(f"{'PASS' if not problems else 'FAIL'} {name}" + ("" if not problems else ": " + "; ".join(problems)))
    return 0 if passed else 1


def junit_destination(requested: str) -> Path:
    path = Path(requested).absolute()
    if path.exists() or path.is_symlink() or path.suffix.lower() != ".xml":
        raise ValueError("expected a new JUnit .xml file")
    return path


def junit_text(value: str) -> str:
    return re.sub(r"[\x00-\x08\x0B\x0C\x0E-\x1F\uD800-\uDFFF\uFFFE\uFFFF]", "\uFFFD", value)


def write_replay_junit(requested: str, scenes, artifact_problems=None):
    target = junit_destination(requested)
    root = ET.Element("testsuites")
    suite = ET.SubElement(root, "testsuite", name="Captain Toad replays")
    failed = skipped = tests = 0
    duration = 0.0
    for scene in scenes:
        elapsed = sum(run.get("seconds", 0.0) for run in scene["runs"])
        case = ET.SubElement(suite, "testcase", classname="replay", name=scene["name"], time=f"{elapsed:.6f}")
        duration += elapsed
        tests += 1
        if scene["status"] == "failed":
            failed += 1
            ET.SubElement(case, "failure", message="replay failed").text = junit_text("\n".join(scene["problems"]))
        elif scene["status"] == "skipped":
            skipped += 1
            ET.SubElement(case, "skipped").text = junit_text("\n".join(scene["problems"]))
        if artifact_problems is not None:
            verification = ET.SubElement(suite, "testcase", classname="replay.artifacts", name=scene["name"], time="0")
            tests += 1
            if problems := artifact_problems.get(scene["name"]):
                failed += 1
                ET.SubElement(verification, "failure", message="artifact verification failed").text = junit_text("\n".join(problems))
            elif not any(run.get("artifacts") for run in scene["runs"]):
                skipped += 1
                ET.SubElement(verification, "skipped").text = "no captured artifacts"
    if not math.isfinite(duration):
        raise ValueError("total replay duration exceeds the JUnit report limit")
    summary = {"tests": str(tests), "failures": str(failed), "skipped": str(skipped), "time": f"{duration:.6f}"}
    root.attrib.update(summary)
    suite.attrib.update(summary)
    ET.indent(root)
    with tempfile.TemporaryDirectory(dir=target.parent, prefix=".replay-junit-") as stage:
        candidate = Path(stage) / "report.xml"
        ET.ElementTree(root).write(candidate, encoding="utf-8", xml_declaration=True)
        os.link(candidate, target)


def write_run_report(out: Path, results: dict, shot_frames: str | None, shot_index: bool):
    scenes = []
    for name, result in results.items():
        runs = []
        for entry in result["runs"]:
            artifacts = {}
            for kind in ("hashes", "log", "shots", "audio", "timing"):
                item = entry.get(kind)
                if not item:
                    continue
                path = Path(item if isinstance(item, str) else item["path"])
                if path.parent != out:
                    raise ValueError(f"replay artifact is outside the output folder: {path}")
                metadata = {"name": path.name}
                if kind == "shots":
                    metadata["count"] = entry["shot_count"]
                elif path.is_file() and not path.is_symlink():
                    metadata["bytes"] = path.stat().st_size
                artifacts[kind] = metadata
            runs.append({key: entry[key] for key in ("exit_code", "seconds", "error", "diagnostics") if key in entry}
                        | {"artifacts": artifacts})
        scenes.append({"name": name, "status": result["status"], "problems": result["problems"], "runs": runs,
                       "required_shots": result.get("required_shots", {})})
    report = {"format": 1, "shot_frames": shot_frames, "shot_index": shot_index, "scenes": scenes}
    with output_stage(out, ".toad-replay-") as stage:
        candidate = stage / RUN_REPORT
        candidate.write_text(json.dumps(report, indent=2, allow_nan=False) + "\n", encoding="utf-8")
        publish_staged(out, stage, {RUN_REPORT: candidate})


def run_artifact_stem(scene: dict, index: int) -> str:
    return scene["name"] + (f".run{index + 1}" if len(scene["runs"]) > 1 else "")


def verify_report_artifacts(out: Path, scene: dict, shot_frames: str | None, shot_index: bool) -> list[str]:
    problems = []
    scene_name = scene["name"]
    for index, run in enumerate(scene["runs"]):
        stem = run_artifact_stem(scene, index)
        artifacts = run["artifacts"]
        pictures = []
        for kind, suffix in ARTIFACT_SUFFIXES.items():
            if kind not in artifacts:
                continue
            record = artifacts[kind]
            name = record["name"]
            if name != stem + suffix:
                problems.append(f"{scene_name}: invalid {kind} artifact path")
                continue
            path = out / name
            try:
                if path.is_symlink() or not (path.is_dir() if kind == "shots" else path.is_file()):
                    raise ValueError("missing, redirected or wrong file type")
                if kind != "shots" and "bytes" in record and path.stat().st_size != record["bytes"]:
                    raise ValueError("size has changed since capture")
                if kind == "hashes":
                    pictures = read_hashes(path)
                    if not pictures:
                        raise ValueError("no captured picture hashes")
                elif kind == "shots":
                    count = inspect_shots(path, pictures, shot_frames, scene.get("required_shots"), shot_index)
                    if count != record.get("count"):
                        raise ValueError("screenshot count has changed since capture")
                elif kind == "audio":
                    inspect_audio(path, path)
                elif kind == "timing":
                    timing_summary(path, path, None, (parse_hash_line(line).frame for line in pictures))
            except (EOFError, OSError, ValueError, csv.Error, wave.Error) as exc:
                problems.append(f"{name}: {exc or 'invalid capture contents'}")
    return problems


def read_run_report(out: Path) -> dict:
    path = out / RUN_REPORT
    if not path.is_file() or path.is_symlink():
        raise ValueError(f"{path}: expected a regular replay report")
    return parse_run_report(path.read_text(encoding="utf-8-sig"), str(path))


def parse_run_report(text: str, path: str) -> dict:
    report = json.loads(text, object_pairs_hook=lambda pairs: unique_json_object(pairs, "replay report"))
    if not isinstance(report, dict) or type(report.get("format")) is not int or report["format"] != 1:
        raise ValueError(f"{path}: unsupported report format")
    scenes = report.get("scenes")
    frames = report.get("shot_frames")
    shot_index = report.get("shot_index", False)
    if frames is not None and not isinstance(frames, str):
        raise ValueError(f"{path}: invalid shot frame selector")
    parse_frames(frames)
    if type(shot_index) is not bool:
        raise ValueError(f"{path}: invalid screenshot index setting")
    names = set()
    if not isinstance(scenes, list) or not scenes:
        raise ValueError(f"{path}: no scene results in report")
    for scene in scenes:
        if (not isinstance(scene, dict) or not isinstance(scene.get("name"), str)
                or not _SCENE_NAME.fullmatch(scene["name"]) or _DEVICE_NAME.fullmatch(scene["name"])
                or scene["name"].lower() in names or scene.get("status") not in ("passed", "failed", "skipped")
                or not isinstance(scene.get("problems"), list) or not all(isinstance(p, str) for p in scene["problems"])
                or not isinstance(scene.get("runs"), list)):
            raise ValueError(f"{path}: malformed scene result")
        names.add(scene["name"].lower())
        known_shots = scene.get("required_shots", {})
        if not isinstance(known_shots, dict) or not all(
            _NAME.fullmatch(shot) and (frame is None or valid_frame(frame)) for shot, frame in known_shots.items()
        ):
            raise ValueError(f"{path}: malformed required screenshots")
        if scene["status"] == "passed" and not scene["runs"]:
            raise ValueError(f"{path}: passed scene without a run")
        for run in scene["runs"]:
            if (not isinstance(run, dict) or not isinstance(run.get("artifacts"), dict)
                    or not all(isinstance(item, dict) and "name" in item for item in run["artifacts"].values())):
                raise ValueError(f"{path}: malformed run result")
            elapsed = run.get("seconds", 0)
            if type(elapsed) not in (int, float) or not 0 <= elapsed <= sys.float_info.max:
                raise ValueError(f"{path}: invalid run duration")
            if scene["status"] == "passed" and (run.get("exit_code") != 0 or
                                                not {"hashes", "log"} <= set(run["artifacts"])):
                raise ValueError(f"{path}: passed run is missing required artifacts or a successful exit")
    return report


def cmd_inspect(args) -> int:
    out = Path(args.out).resolve()
    path = out / RUN_REPORT
    report = read_run_report(out)
    scenes = report["scenes"]
    counts = {status: sum(scene["status"] == status for scene in scenes) for status in ("passed", "failed", "skipped")}
    by_scene = None
    if args.verify:
        by_scene = {scene["name"]: verify_report_artifacts(out, scene, report.get("shot_frames"), report.get("shot_index", False))
                    for scene in scenes}
    problems = [problem for errors in by_scene.values() for problem in errors] if by_scene is not None else []
    passed = counts["passed"] == len(scenes) and not problems
    if args.junit:
        write_replay_junit(args.junit, scenes, by_scene)
    if args.json:
        print(json.dumps({"passed": passed, "path": str(path), "scene_counts": counts, "scenes": scenes,
                          "verified": args.verify, "artifact_problems": problems}, indent=2))
    else:
        for scene in scenes:
            print(f"{scene['name']}: {scene['status']} ({len(scene['runs'])} run(s))")
            for problem in scene["problems"]:
                print(f"  {problem}")
        for problem in problems:
            print(problem, file=sys.stderr)
    return int(not passed)


def report_hashes(root: Path, scene: dict, index: int) -> list[str]:
    name = run_artifact_stem(scene, index) + ".txt"
    record = scene["runs"][index]["artifacts"].get("hashes")
    path = root / name
    if record is None or record["name"] != name or path.is_symlink() or not path.is_file():
        raise ValueError(f"missing or invalid picture hash artifact {path}")
    lines = read_hashes(path)
    if not lines:
        raise ValueError(f"no captured picture hashes in {path}")
    return lines


def compare_scene_reports(name: str, left: Path, right: Path, before: dict | None, after: dict | None, args) -> dict:
    problems = []
    old = before and before["status"]
    new = after and after["status"]
    result = {"name": name, "before": old, "after": new, "problems": problems}
    if before is None:
        if new != "passed":
            problems.append(f"new scene is {new}")
        return result
    if after is None:
        problems.append("scene missing from the candidate report")
        return result
    if old == "passed" and new != "passed":
        problems.append(f"previously passed scene is now {new}")
    counts = len(before["runs"]), len(after["runs"])
    result["repeat_counts"] = {"left": counts[0], "right": counts[1]}
    if (args.require_same_repeats or args.hashes) and counts[0] != counts[1]:
        problems.append(f"repeat count changed from {counts[0]} to {counts[1]}")
    if old == new == "passed":
        left_times = [run["seconds"] for run in before["runs"] if "seconds" in run]
        right_times = [run["seconds"] for run in after["runs"] if "seconds" in run]
        if left_times and right_times:
            a, b = statistics.median(t / 2 for t in left_times) * 2, statistics.median(t / 2 for t in right_times) * 2
            result["wall_seconds"] = {"left_median": a, "right_median": b, "delta": b - a}
            if a > 0:
                percent = (b / a - 1) * 100
                if math.isfinite(percent):
                    result["wall_seconds"]["percent"] = percent
        if args.max_slower_percent is not None:
            percent = result.get("wall_seconds", {}).get("percent")
            if percent is None:
                problems.append("repeat durations do not provide a usable wall-time baseline")
            elif percent > args.max_slower_percent:
                problems.append(f"median runtime increased by {percent:.2f}%")
        if args.hashes:
            result["picture_hashes"] = []
            for i in range(min(counts)):
                try:
                    details = compare_pictures(report_hashes(left, before, i), report_hashes(right, after, i), args.details)
                except (OSError, ValueError) as exc:
                    details = {"equal": False, "message": str(exc)}
                result["picture_hashes"].append(dict(details, repeat=i + 1))
                if not details["equal"]:
                    problems.append(f"repeat {i + 1} picture hashes: {details['message']}")
    return result


def cmd_compare_reports(args) -> int:
    if args.details < 0 or (args.details and not args.hashes):
        raise ValueError("--details needs a nonnegative count and --hashes")
    if args.max_slower_percent is not None and not 0 <= args.max_slower_percent < math.inf:
        raise ValueError("--max-slower-percent must be finite and nonnegative")
    left, right = Path(args.left).resolve(), Path(args.right).resolve()
    a, b = read_run_report(left), read_run_report(right)
    old, new = [{scene["name"]: scene for scene in report["scenes"]} for report in (a, b)]
    names = select_scenes(dict.fromkeys(sorted(old.keys() | new.keys()), {}), args.only)
    results = []
    for name in names:
        before, after = old.get(name), new.get(name)
        change = compare_scene_reports(name, left, right, before, after, args)
        if args.verify:
            for label, root, report, scene in (("left", left, a, before), ("right", right, b, after)):
                if scene is not None:
                    verification = verify_report_artifacts(root, scene, report.get("shot_frames"), report.get("shot_index", False))
                    change["problems"].extend(f"{label}: {problem}" for problem in verification)
        results.append(change)
    passed = not any(result["problems"] for result in results)
    if args.json:
        print(json.dumps({"passed": passed, "left": str(left), "right": str(right), "scenes": results}, indent=2))
    else:
        for result in results:
            print(f"{result['name']}: {result['before'] or 'missing'} -> {result['after'] or 'missing'}")
            for problem in result["problems"]:
                print(f"  {problem}")
    return int(not passed)


def bundle_members(root: Path, report: dict) -> dict:
    members = {}
    names = set()

    def register(name: str, path: Path, folder: bool = False):
        if name.casefold() in names:
            raise ValueError(f"duplicate portable artifact name {name}")
        names.add(name.casefold())
        info = path.stat()
        members[name] = (path, None if folder else info)

    for scene in report["scenes"]:
        if problems := verify_report_artifacts(root, scene, report.get("shot_frames"), report.get("shot_index", False)):
            raise ValueError(problems[0])
        for run in scene["runs"]:
            for kind in ("hashes", "log", "shots", "audio", "timing"):
                if kind not in run["artifacts"]:
                    continue
                name = run["artifacts"][kind]["name"]
                path = root / name
                if kind == "shots":
                    register(name + "/", path, folder=True)
                    for picture in sorted(path.glob("*.png")):
                        if (not _NAME.fullmatch(picture.stem) or _DEVICE_NAME.fullmatch(picture.stem.partition(".")[0])
                                or picture.is_symlink() or not picture.is_file()):
                            raise ValueError(f"invalid portable screenshot name {picture.name}")
                        register(f"{name}/{picture.name}", picture)
                    index = path / "shots.csv"
                    if index.is_file():
                        if index.is_symlink():
                            raise ValueError(f"{index}: screenshot index is redirected")
                        if not report.get("shot_index", False):
                            inspect_shots(path, [], None, indexed=True)
                        register(f"{name}/shots.csv", index)
                else:
                    register(name, path)
    return members


def zip_member(name: str, size: int) -> zipfile.ZipInfo:
    info = zipfile.ZipInfo(name)  # Fixed timestamp and mode keep re-exports of the same report repeatable.
    info.file_size = size
    info.create_system = 3
    info.external_attr = (0o40755 << 16 | 0x10) if name.endswith("/") else 0o100644 << 16
    info.compress_type = zipfile.ZIP_DEFLATED
    return info


def write_replay_bundle(destination: Path, members: dict, manifest: bytes):
    with tempfile.TemporaryDirectory(dir=destination.parent, prefix=".replay-bundle-") as stage:
        candidate = Path(stage) / "report.zip"
        with zipfile.ZipFile(candidate, "w") as archive:
            archive.writestr(zip_member(RUN_REPORT, len(manifest)), manifest)
            for name, (path, original) in sorted(members.items()):
                if original is None:
                    archive.writestr(zip_member(name, 0), b"")
                    continue
                if path.is_symlink():
                    raise ValueError(f"{name}: artifact became redirected")
                with path.open("rb") as source, archive.open(zip_member(name, original.st_size), "w",
                                                            force_zip64=original.st_size > zipfile.ZIP64_LIMIT) as entry:
                    remaining = original.st_size
                    while remaining and (data := source.read(min(65536, remaining))):
                        remaining -= len(data)
                        entry.write(data)
                    observed = os.fstat(source.fileno())
                    if (remaining or source.read(1) or observed.st_mtime_ns != original.st_mtime_ns
                            or (observed.st_dev, observed.st_ino) != (original.st_dev, original.st_ino)):
                        raise ValueError(f"{name}: artifact changed while bundling")
        os.link(candidate, destination)


def cmd_bundle(args) -> int:
    root, destination = Path(args.folder).resolve(), Path(args.output).absolute()
    if destination.suffix.lower() != ".zip" or destination.exists() or destination.is_symlink():
        raise ValueError("expected a new .zip bundle destination")
    if args.max_bytes is not None and args.max_bytes < 0:
        raise ValueError("--max-bytes must be nonnegative")
    report = read_run_report(root)
    scenes = select_scenes({scene["name"]: scene for scene in report["scenes"]}, args.only)
    report["scenes"] = list(scenes.values())
    members = bundle_members(root, report)
    manifest = (json.dumps(report, indent=2, allow_nan=False) + "\n").encode("utf-8")
    size = len(manifest) + sum(info.st_size for _, info in members.values() if info is not None)
    if args.max_bytes is not None and size > args.max_bytes:
        raise ValueError(f"bundle contains {size} uncompressed bytes, beyond the {args.max_bytes}-byte limit")
    if not args.dry_run:
        write_replay_bundle(destination, members, manifest)
    if args.json:
        print(json.dumps({"passed": True, "published": not args.dry_run, "output": str(destination),
                          "scenes": list(scenes), "uncompressed_bytes": size, "members": [RUN_REPORT, *sorted(members)]}, indent=2))
    else:
        print(f"{'Would write' if args.dry_run else 'Wrote'} {len(members) + 1} entries, {size} uncompressed bytes, to {destination}")
    return 0


def bundle_index(archive: zipfile.ZipFile) -> dict[str, zipfile.ZipInfo]:
    members = {}
    portable_names = set()
    for info in archive.infolist():
        name = info.filename
        parts = name.removesuffix("/").split("/")
        expected_mode = stat.S_IFDIR if info.is_dir() else stat.S_IFREG
        mode = stat.S_IFMT(info.external_attr >> 16)
        if (info.orig_filename != name or mode not in (0, expected_mode)
                or (info.is_dir() and info.file_size)
                or any(part.endswith(".") or _DEVICE_NAME.fullmatch(part.partition(".")[0])
                       or not re.fullmatch(r"[A-Za-z0-9_.-]+", part) for part in parts)):
            raise ValueError(f"invalid portable member {name!r}")
        key = "/".join(parts).casefold()
        if key in portable_names:
            raise ValueError(f"ambiguous archive member {name!r}")
        portable_names.add(key)
        members[name] = info
    return members


def validate_bundle_members(report: dict, members: dict[str, zipfile.ZipInfo]) -> None:
    expected = {RUN_REPORT}
    screenshot_counts = {}
    for scene in report["scenes"]:
        for index, run in enumerate(scene["runs"]):
            stem = run_artifact_stem(scene, index)
            for kind, record in run["artifacts"].items():
                suffix = ARTIFACT_SUFFIXES.get(kind)
                if suffix is None or record["name"] != stem + suffix:
                    raise ValueError(f"{stem}: invalid {kind} artifact in bundle report")
                name = record["name"]
                if kind == "shots":
                    if type(record.get("count")) is not int or record["count"] < 0:
                        raise ValueError(f"{name}: invalid screenshot count in bundle report")
                    screenshot_counts[name] = record.get("count")
                    name += "/"
                if name not in members:
                    raise ValueError(f"missing archive member {name}")
                if kind != "shots" and "bytes" in record and members[name].file_size != record["bytes"]:
                    raise ValueError(f"{name}: archive size disagrees with the report")
                expected.add(name)
    counts = dict.fromkeys(screenshot_counts, 0)
    for name in sorted(members.keys() - expected):
        folder, _, filename = name.partition("/")
        if folder not in screenshot_counts or not (filename == "shots.csv" or
                filename.endswith(".png") and _NAME.fullmatch(filename[:-4])):
            raise ValueError(f"unexpected archive member {name}")
        counts[folder] += filename != "shots.csv"
    for folder, count in counts.items():
        if count != screenshot_counts[folder]:
            raise ValueError(f"{folder}: archived screenshot count disagrees with the report")
        if report.get("shot_index", False) and f"{folder}/shots.csv" not in members:
            raise ValueError(f"{folder}: missing archived screenshot index")


def verify_replay_bundle(archive: zipfile.ZipFile, members: dict[str, zipfile.ZipInfo], report: dict) -> list[str]:
    with tempfile.TemporaryDirectory(prefix="replay-verify-") as directory:
        root = Path(directory)
        for name, info in sorted(members.items()):
            if name == RUN_REPORT:
                continue
            path = root / name
            if info.is_dir():
                path.mkdir()
            else:
                with archive.open(info) as incoming, path.open("xb") as outgoing:
                    shutil.copyfileobj(incoming, outgoing, length=65536)
        problems = []
        indexed = report.get("shot_index", False)
        for scene in report["scenes"]:
            problems.extend(verify_report_artifacts(root, scene, report.get("shot_frames"), indexed))
        if not indexed:
            for name in members:
                if name.endswith("/shots.csv"):
                    inspect_shots((root / name).parent, [], None, indexed=True)
    return problems


def cmd_inspect_bundle(args) -> int:
    path = Path(args.archive).absolute()
    if path.is_symlink() or not path.is_file():
        raise ValueError("expected a regular replay archive")
    if args.max_bytes is not None and args.max_bytes < 0:
        raise ValueError("--max-bytes must be nonnegative")
    try:
        with zipfile.ZipFile(path, "r") as archive:
            members = bundle_index(archive)
            raw = sum(info.file_size for info in members.values())
            compressed = sum(info.compress_size for info in members.values())
            if args.max_bytes is not None and raw > args.max_bytes:
                raise ValueError(f"archive declares {raw} bytes, beyond the {args.max_bytes}-byte limit")
            if RUN_REPORT not in members:
                raise ValueError("archive has no replay report")
            report = parse_run_report(archive.read(RUN_REPORT).decode("utf-8-sig"), f"{path} / {RUN_REPORT}")
            validate_bundle_members(report, members)
            problems = verify_replay_bundle(archive, members, report) if args.verify else []
    except (zipfile.BadZipFile, NotImplementedError, RuntimeError) as exc:
        raise ValueError(f"{path}: cannot read the replay archive ({exc})") from exc
    scenes = [{"name": scene["name"], "status": scene["status"]} for scene in report["scenes"]]
    if args.require_passed:
        problems.extend(f"{scene['name']}: {scene['status']}" for scene in scenes if scene["status"] != "passed")
    if args.json:
        print(json.dumps({"passed": not problems, "archive": str(path), "verified": args.verify, "scenes": scenes,
                          "members": sorted(members), "uncompressed_bytes": raw, "compressed_bytes": compressed,
                          "problems": problems}, indent=2))
    else:
        print(f"{path}: {len(scenes)} scenes, {len(members)} archive entries, {raw} uncompressed bytes")
        for scene in scenes:
            print(f"  {scene['name']}: {scene['status']}")
        for problem in problems:
            print(problem, file=sys.stderr)
    return int(bool(problems))


def cmd_compare(args) -> int:
    a, b = Path(args.a), Path(args.b)
    if args.audio and args.frames is not None:
        raise ValueError("--frames selects video frames and cannot be used with --audio")
    if args.details is not None and args.details < 0:
        raise ValueError("--details needs a nonnegative frame count")
    if args.audio_tolerance is not None and (not args.audio or not 0 <= args.audio_tolerance <= 65535):
        raise ValueError("--audio-tolerance requires --audio and a number from 0 to 65535")
    if args.audio_window and (not args.audio or any(value <= 0 for value in args.audio_window)):
        raise ValueError("--audio-window requires --audio and three positive frame counts")
    if args.max_audio_changes is not None and (not args.audio or args.max_audio_changes < 0):
        raise ValueError("--max-audio-changes requires --audio and a nonnegative frame count")
    frames = parse_frames(args.frames)
    suffix = ".wav" if args.audio else ".txt"
    description = "scene audio recordings" if args.audio else "scene hashes"
    pairs = []
    comparisons = []

    def label(detail):
        if detail is None:
            return "(missing)"
        return " ".join(str(detail[key]) for key in ("hash", "size", "colors") if detail[key] is not None)

    def add_result(name, first, second, details):
        comparisons.append({"name": name, "left": str(first), "right": str(second), **details})
        if not args.json:
            print(f"{name}: {details['message']}")
            if args.audio and args.details is not None:
                for mismatch in details.get("audio_differences", []):
                    print(f"  left frame {mismatch['left_frame']}, right frame {mismatch['right_frame']}")
                    for change in mismatch["channels"]:
                        print(f"    channel {change['channel']}: {change['left']} -> {change['right']} ({change['delta']:+d})")
            else:
                for change in details.get("first_frame_differences", []):
                    print(f"  channel {change['channel']}: {change['left']} -> {change['right']} ({change['delta']:+d})")
            for mismatch in details.get("differences", []):
                print(f"  frame {mismatch['frame']}: {label(mismatch['left'])} -> {label(mismatch['right'])}")

    first_dir, second_dir = a.is_dir(), b.is_dir()
    if first_dir and second_dir:
        def names(folder: Path) -> set[str]:
            return {f.stem for f in folder.glob(f"*{suffix}") if _SCENE_NAME.fullmatch(f.stem) and f.is_file()}

        left, right = names(a), names(b)
        if not left and not right:
            raise ValueError(f"neither folder contains {description}")
        for name in sorted(left | right):
            x, y = a / f"{name}{suffix}", b / f"{name}{suffix}"
            if name in left and name in right:
                pairs.append((name, x, y))
            else:
                missing = "right" if name in left else "left"
                add_result(name, x, y,
                           {"equal": False, "missing": missing, "message": f"missing from {b if missing == 'right' else a}"})
    elif first_dir or second_dir:
        # One folder and one file: use the file with the same name in the folder.
        folder, file = (a, b) if first_dir else (b, a)
        other = folder / file.name
        if not other.is_file():
            raise ValueError(f"{folder} has no {file.name}")
        pairs.append((file.name, *((other, file) if first_dir else (file, other))))
    else:
        pairs.append((a.name, a, b))
    for name, x, y in pairs:
        try:
            if args.audio:
                details = compare_audio(inspect_audio(x, x), inspect_audio(y, y), args.audio_tolerance or 0,
                                        args.audio_window, args.details, args.max_audio_changes)
            else:
                details = compare_pictures(select(read_hashes(x), frames), select(read_hashes(y), frames), args.details or 0)
        except (EOFError, OSError, ValueError, wave.Error) as exc:
            details = {"equal": False, "message": str(exc) or "incomplete WAV header"}
        add_result(name, x, y, details)
    equal = all(comparison["equal"] for comparison in comparisons)
    if args.json:
        print(json.dumps({"equal": equal, "comparisons": comparisons}, indent=2))
    return 0 if equal else 1

def cmd_audio(args) -> int:
    path = Path(args.file)
    if not 1 <= args.signal_floor <= 32768:
        raise ValueError("--signal-floor must be between 1 and 32768")
    if args.min_active_channels is not None and not 1 <= args.min_active_channels <= 6:
        raise ValueError("--min-active-channels must be between 1 and 6")
    if any(value is not None and value < 0 for value in (args.max_gap_frames, args.max_rail_samples)):
        raise ValueError("audio gap and rail budgets must be nonnegative")
    try:
        audio = inspect_audio(path, path, measure_levels=True, signal_floor=args.signal_floor)
    except (EOFError, OSError, ValueError, wave.Error) as exc:
        raise ValueError(f"{path}: {exc or 'incomplete WAV header'}") from exc
    active = sum(bool(activity["active_frames"]) for activity in audio.signal)
    silent = active == 0
    problems = []
    if args.require_signal and silent:
        problems.append("the audio capture contains only silence" if args.signal_floor == 1
                        else "no audio samples reach the signal floor")
    if args.min_active_channels is not None and active < args.min_active_channels:
        problems.append(f"{active} active channels, {args.min_active_channels} required")
    for channel, (stats, activity) in enumerate(zip(audio.levels, audio.signal), start=1):
        gap = activity["longest_interior_silent_frames"]
        if args.max_gap_frames is not None and gap > args.max_gap_frames:
            problems.append(f"channel {channel}: {gap} silent frames between active samples")
        if args.max_rail_samples is not None and stats["rail_samples"] > args.max_rail_samples:
            problems.append(f"channel {channel}: {stats['rail_samples']} samples at a PCM16 limit")
    duration = audio.frames / audio.rate
    if args.json:
        print(json.dumps({"passed": not problems, "audio": audio.report(), "duration_seconds": duration,
                          "silent": silent, "signal_floor": args.signal_floor,
                          "active_channels": active, "problem": problems[0] if problems else None, "problems": problems}, indent=2))
    else:
        print(f"{path}: {audio.frames} frames, {duration:.3f} seconds, {audio.rate} Hz, {audio.channels} channels")
        for channel, (stats, activity) in enumerate(zip(audio.levels, audio.signal), start=1):
            print(f"  channel {channel}: peak {stats['peak']}, {stats['nonzero_samples']} nonzero samples, "
                  f"{stats['rail_samples']} samples at a PCM16 limit")
            print(f"    RMS {activity['rms_sample']:.2f}, mean {activity['mean_sample']:.2f}, "
                  f"{activity['active_frames']} frames at or above the signal floor, "
                  f"longest interior silence {activity['longest_interior_silent_frames']} frames")
        for problem in problems:
            print(problem, file=sys.stderr)
    return int(bool(problems))


def timing_budget(text: str, fields: tuple[str, ...], stats: tuple[str, ...]) -> tuple[str, str, float]:
    key, sep, raw_limit = text.partition("=")
    metric, dot, stat = key.partition(".")
    if not sep or not dot or metric not in fields or stat not in stats:
        raise ValueError(f"invalid budget {text!r}; use METRIC.STAT=LIMIT with "
                         f"metrics {', '.join(fields)} and statistics {', '.join(stats)}")
    try:
        limit = float(raw_limit)
    except ValueError:
        limit = math.nan
    if not math.isfinite(limit) or limit < 0:
        raise ValueError(f"invalid budget {text!r}; the limit must be finite and nonnegative")
    return metric, stat, limit


def timing_changes(before: dict, after: dict) -> tuple[bool, dict, dict]:
    changes = {name: {key: after["metrics"][name][key] - metrics[key] for key in TIMING_STATS}
               for name, metrics in before["metrics"].items() if name in after["metrics"]}
    counts = {name: {key: after["counts"][name][key] - value for key, value in metrics.items()}
              for name, metrics in before["counts"].items() if name in after["counts"]}
    return before["frame_ranges"] == after["frame_ranges"], changes, counts


def absolute_timing_problems(metrics: dict, limits: list[tuple[str, str, float]]) -> list[str]:
    problems = []
    for metric, stat, maximum in limits:
        measured = metrics.get(metric, {}).get(stat)
        if measured is None:
            problems.append(f"the capture needs {metric} samples to check its {stat}")
        elif measured > maximum:
            problems.append(f"{metric}.{stat} was {measured:.3f} ms, beyond {maximum:g} ms")
    return problems


def regression_problems(same_frames: bool, changes: dict, count_changes: dict, policy: TimingPolicy) -> list[str]:
    if not (policy.regressions or policy.counters):
        return []
    if not same_frames:
        return ["the selected frame coverage differs between captures"]
    problems = []
    for budgets, deltas, unit in ((policy.regressions, changes, " ms"), (policy.counters, count_changes, "")):
        for metric, stat, maximum in budgets:
            measured = deltas.get(metric, {}).get(stat)
            if measured is None:
                problems.append(f"both captures need {metric} samples to check its {stat} regression")
            elif measured > maximum:
                problems.append(f"{metric}.{stat} increased by {measured:.3f}{unit}, beyond {maximum:g}{unit}")
    return problems


def frame_regression_budget(text: str) -> tuple[str, float]:
    metric, sep, limit = text.partition("=")
    if not sep or metric not in TIMING_FIELDS:
        raise ValueError(f"invalid frame budget {text!r}; use a timing column followed by =LIMIT")
    _, _, maximum = timing_budget(f"{metric}.max={limit}", TIMING_FIELDS, ("max",))
    return metric, maximum


def pair_timing_frames(before: dict[int, float], after: dict[int, float], details: int) -> dict:
    deltas = []
    for frame in before.keys() & after.keys():
        left, right = before[frame], after[frame]
        deltas.append({"frame": frame, "baseline_ms": left, "candidate_ms": right, "delta_ms": right - left})
    order = lambda sample: (sample["delta_ms"], -sample["frame"])
    return {"matched": len(deltas), "missing_from_baseline": len(after) - len(deltas),
            "missing_from_candidate": len(before) - len(deltas),
            "mean_delta_ms": statistics.fmean(sample["delta_ms"] for sample in deltas) if deltas else None,
            "worst": max(deltas, key=order, default=None), "largest_increases": heapq.nlargest(
                details, (sample for sample in deltas if sample["delta_ms"] > 0), key=order)}


def cmd_timing(args) -> int:
    frames = parse_frames(args.frames)
    limit = args.max_p95_regression_ms
    if limit is not None and (args.candidate is None or not math.isfinite(limit) or limit < 0):
        raise ValueError("--max-p95-regression-ms requires a candidate and a finite nonnegative limit")
    policy = TimingPolicy(
        frames, None,
        [timing_budget(value, TIMING_METRICS, TIMING_STATS) for value in args.limit_ms],
        [timing_budget(value, TIMING_METRICS, TIMING_STATS) for value in args.regression_ms],
        [timing_budget(value, TIMING_COUNTS, COUNT_STATS) for value in args.regression_count],
    )
    if (policy.regressions or policy.counters) and args.candidate is None:
        raise ValueError("regression budgets require a candidate capture")
    frame_budgets = [frame_regression_budget(value) for value in args.frame_regression_ms]
    if frame_budgets and args.candidate is None:
        raise ValueError("--frame-regression-ms requires a candidate capture")
    if args.frame_details < 0:
        raise ValueError("--frame-details must be nonnegative")
    metrics = dict.fromkeys([*args.frame_metric, *(name for name, _ in frame_budgets)])
    paths = [args.file] if args.candidate is None else [args.file, args.candidate]
    summaries = []
    frame_timings = []
    for entry in paths:
        path = Path(entry)
        samples = {name: {} for name in metrics}
        try:
            summaries.append(timing_summary(path, path, frames, frame_samples=samples))
        except (OSError, ValueError, csv.Error) as exc:
            raise ValueError(f"{path}: {exc}") from exc
        frame_timings.append(samples)
    changes = {}
    count_changes = {}
    same_frames = None
    if len(summaries) == 2:
        same_frames, changes, count_changes = timing_changes(*summaries)
    problems = absolute_timing_problems(summaries[-1]["metrics"], policy.limits)
    if limit is not None:
        wall = changes.get("wall_ms")
        if not same_frames:
            problems.append("the selected frame coverage differs between captures")
        elif not wall:
            problems.append("both captures need wall-time samples to check a p95 regression")
        elif wall["p95"] > limit:
            problems.append(f"wall-time p95 increased by {wall['p95']:.3f} ms, beyond {limit:g} ms")
    for message in regression_problems(bool(same_frames), changes, count_changes, policy):
        if message not in problems:
            problems.append(message)
    comparisons = {}
    if len(frame_timings) == 2:
        before, after = frame_timings
        comparisons = {name: pair_timing_frames(before[name], after[name], args.frame_details) for name in metrics}
    for name, budget in frame_budgets:
        comparison = comparisons[name]
        if not same_frames:
            message = "the selected frame coverage differs between captures"
        elif comparison["missing_from_baseline"] or comparison["missing_from_candidate"]:
            message = f"{name} samples are unavailable for different frames in the two captures"
        elif not comparison["matched"]:
            message = f"both captures need {name} samples to check the per-frame budget"
        elif comparison["worst"]["delta_ms"] > budget and not math.isclose(comparison["worst"]["delta_ms"], budget,
                                                                          rel_tol=1e-12, abs_tol=0):
            worst = comparison["worst"]
            message = f"{name} increased by {worst['delta_ms']:.3f} ms at frame {worst['frame']}, beyond {budget:g} ms"
        else:
            continue
        if message not in problems:
            problems.append(message)
    for summary, samples in zip(summaries, frame_timings):
        if metrics:
            summary["slowest_frames"] = {
                name: [{"frame": frame, "ms": value} for frame, value in
                       heapq.nlargest(args.frame_details, column.items(), key=lambda item: (item[1], -item[0]))]
                for name, column in samples.items()
            }
    if args.json:
        print(json.dumps({"passed": not problems, "captures": summaries, "same_frames": same_frames,
                          "changes_ms": changes, "count_changes": count_changes,
                          "frame_comparisons": comparisons, "problems": problems}, indent=2))
    else:
        for summary in summaries:
            print(f"{summary['path']}: {summary['frames']} frames ({summary['first_frame']}-{summary['last_frame']})")
            for name, stats in summary["metrics"].items():
                print(f"  {name:13} mean {stats['mean']:8.3f}  p95 {stats['p95']:8.3f}  p99 {stats['p99']:8.3f}")
            for name, stats in summary["counts"].items():
                print(f"  {name:13} mean {stats['mean']:8.3f}  max {stats['max']:8d}  total {stats['total']:7d}")
            for name, frames in summary.get("slowest_frames", {}).items():
                for detail in frames:
                    print(f"  {name} frame {detail['frame']}: {detail['ms']:.3f} ms")
        if same_frames is False:
            print("The captures cover different sets of selected frames.")
        if changes or count_changes:
            print("Change from first to second capture")
            for name, delta in changes.items():
                print(f"  {name:13} mean {delta['mean']:+8.3f}  p95 {delta['p95']:+8.3f}  p99 {delta['p99']:+8.3f}")
            for name, delta in count_changes.items():
                print(f"  {name:13} mean {delta['mean']:+8.3f}  max {delta['max']:+8d}  total {delta['total']:+7d}")
        for name, comparison in comparisons.items():
            for sample in comparison["largest_increases"]:
                print(f"  {name} frame {sample['frame']}: {sample['delta_ms']:+.3f} ms")
        for problem in problems:
            print(problem, file=sys.stderr)
    return int(bool(problems))


def cmd_bless(args) -> int:
    out, expected = Path(args.out), Path(args.expected)
    if out.resolve() == expected.resolve():
        raise ValueError("the baseline folder must differ from the run's output folder")
    if expected.exists() and not expected.is_dir():
        raise ValueError(f"the baseline destination {expected} is not a directory")
    scenes = select_scenes(validated_scenes(args.scenes), args.only)
    prepared = {}
    audio = {}
    profiles = {}
    screenshots = {}
    problems = []
    for name, scene in scenes.items():
        src = out / f"{name}.txt"
        target = expected / f"{name}.txt"
        if paths_alias(src, target):
            raise ValueError(f"{name}: an expected hash file aliases the run output")
        if target.is_symlink() or (target.exists() and not target.is_file()):
            problems.append(f"{name}: expected hash destination {target} must be a regular file")
            continue
        try:
            captured = read_hashes(src)
        except (OSError, ValueError) as exc:
            problems.append(f"{name}: {exc}")
            continue
        selected = parse_frames(scene.get("check"))
        lines = select(captured, selected)
        if selected is not None and (missing := missing_selected_frame(lines, selected, scene["frames"])) is not None:
            problems.append(f"{name}: no hash for checked frame {missing}")
            continue
        if not lines:
            problems.append(f"{name}: no hashes for the checked frames")
            continue
        unmet = check_requirements(captured, scene.get("require", {}))
        if unmet:
            problems.extend(f"{name}: {reason}" for reason in unmet)
            continue
        prepared[name] = lines
        if args.shots:
            source = out / f"{name}.shots"
            target_shots = expected / source.name
            if paths_alias(source, target_shots):
                raise ValueError(f"{name}: an expected screenshot folder aliases the run output")
            if (source.is_symlink() or not source.is_dir() or target_shots.is_symlink() or
                    (target_shots.exists() and not target_shots.is_dir())):
                problems.append(f"{name}: expected screenshot approval needs real source and destination folders")
                continue
            requirements = scene.get("require", {}).get("shots", [])
            schedule = named_script_shots(scene.get("script", []), scene["frames"])
            named = {shot: schedule.get(shot) for shot in requirements}
            index = source / "shots.csv"
            indexed = index.exists() or index.is_symlink()
            try:
                count = inspect_shots(source, captured, None, named, indexed)
                if not count:
                    raise ValueError("no screenshots to approve")
            except (OSError, ValueError, csv.Error) as exc:
                problems.append(f"{name}: cannot approve {source}: {exc}")
            else:
                screenshots[name] = (source, captured, named, indexed, count)
        if args.audio:
            src_audio = out / f"{name}.wav"
            target_audio = expected / src_audio.name
            if paths_alias(src_audio, target_audio):
                raise ValueError(f"{name}: an expected WAV file aliases the run output")
            if target_audio.is_symlink() or (target_audio.exists() and not target_audio.is_file()):
                problems.append(f"{name}: expected WAV destination {target_audio} must be a regular file")
                continue
            try:
                inspect_audio(src_audio, src_audio)
            except (EOFError, OSError, ValueError, wave.Error) as exc:
                problems.append(f"{name}: cannot approve {src_audio}: {exc or 'incomplete WAV header'}")
            else:
                audio[name] = src_audio
        if args.timing:
            src_timing = out / f"{name}.timing.csv"
            target_timing = expected / src_timing.name
            if paths_alias(src_timing, target_timing):
                raise ValueError(f"{name}: an expected timing file aliases the run output")
            if target_timing.is_symlink() or (target_timing.exists() and not target_timing.is_file()):
                problems.append(f"{name}: expected timing destination {target_timing} must be a regular file")
                continue
            required_frames = [parse_hash_line(line).frame for line in captured]
            try:
                timing_summary(src_timing, target_timing, None, required_frames)
            except (OSError, ValueError, csv.Error) as exc:
                problems.append(f"{name}: cannot approve {src_timing}: {exc}")
            else:
                profiles[name] = (src_timing, required_frames)
    if not problems and not args.dry_run:
        expected.mkdir(parents=True, exist_ok=True)
        with output_stage(expected, ".toad-replay-") as stage:
            files = {}
            for name, lines in prepared.items():
                candidate = stage / f"{name}.txt"
                candidate.write_text("\n".join(lines) + "\n", encoding="utf-8")
                files[candidate.name] = candidate
                if name in audio:
                    recording = stage / audio[name].name
                    shutil.copyfile(audio[name], recording)
                    files[recording.name] = recording
                if name in profiles:
                    source, required_frames = profiles[name]
                    profile = stage / source.name
                    shutil.copyfile(source, profile)
                    timing_summary(profile, expected / source.name, None, required_frames)
                    files[profile.name] = profile
                if name in screenshots:
                    source, captured, named, indexed, count = screenshots[name]
                    destination = stage / source.name
                    destination.mkdir()
                    members = list(source.glob("*.png"))
                    if indexed:
                        members.append(source / "shots.csv")
                    for member in members:
                        if member.is_symlink() or not member.is_file():
                            raise ValueError(f"expected a regular screenshot artifact: {member}")
                        shutil.copyfile(member, destination / member.name)
                    if inspect_shots(destination, captured, None, named, indexed) != count:
                        raise ValueError(f"screenshots changed during approval: {source}")
                    files[destination.name] = destination
            publish_staged(expected.resolve(), stage, files)
    if args.json:
        scenes_report = [{"name": name, "hashes": len(lines), "hash_file": str(expected / (name + ".txt")),
                          "wav_file": str(expected / audio[name].name) if name in audio else None}
                         for name, lines in prepared.items()]
        if args.timing:
            for detail in scenes_report:
                profile = profiles.get(detail["name"])
                detail["timing_file"] = str(expected / profile[0].name) if profile else None
        if args.shots:
            for detail in scenes_report:
                approved = screenshots.get(detail["name"])
                detail["shot_folder"] = str(expected / approved[0].name) if approved else None
                detail["shot_count"] = approved[-1] if approved else 0
        print(json.dumps({"passed": not problems, "dry_run": args.dry_run, "published": not problems and not args.dry_run,
                          "scenes": scenes_report, "problems": problems}, indent=2))
    elif problems:
        for problem in problems:
            print(problem)
    else:
        prefix = "Would approve " if args.dry_run else ""
        for name, lines in prepared.items():
            print(f"{prefix}{name}: {len(lines)} hashes -> {expected / (name + '.txt')}")
            if name in audio:
                print(f"{prefix}{name}: WAV -> {expected / audio[name].name}")
            if name in profiles:
                print(f"{prefix}{name}: timing CSV -> {expected / profiles[name][0].name}")
            if name in screenshots:
                source, _, _, _, count = screenshots[name]
                print(f"{prefix}{name}: {count} screenshots -> {expected / source.name}")
    return int(bool(problems))


def cmd_lint(args) -> int:
    scenes = load_scenes(args.scenes)
    problems = lint_scenes(scenes, args.strict_schedule)
    if args.json:
        print(json.dumps({"passed": not problems, "scene_count": len(scenes), "problems": problems}, indent=2))
    else:
        for p in problems:
            print(p)
        print(f"{len(scenes)} scenes, {len(problems)} problems")
    return 1 if problems else 0


def cmd_timeline(args) -> int:
    end = None if args.end_frame is None else parse_time(args.end_frame)
    if args.end_frame is not None and not end:
        raise ValueError("--end-frame must be a positive frame or time")
    path = Path(args.script)
    lines = read_replay_script(path)
    invalid = check_script(lines)
    report = ({"steps": [], "end_frame": end, "conditional_end": False, "problems": invalid}
              if invalid else script_timeline(lines, end))
    if args.json:
        print(json.dumps({"passed": not report["problems"], "path": str(path), **report}, indent=2))
    else:
        for step in report["steps"]:
            frame = step["frame"] if step["frame"] is not None else f"{step['earliest']} or later"
            print(f"line {step['line']}  frame {frame}  player {step['player']}  {step['action']}")
        if report["end_frame"] is not None:
            print(f"Latest end frame {report['end_frame']}")
        if report["conditional_end"]:
            print("A script trigger can end the run earlier.")
        for problem in report["problems"]:
            print(problem, file=sys.stderr)
    return int(bool(report["problems"]))


def cmd_log(args) -> int:
    path = Path(args.file)
    summary = log_summary(path, args.details)
    problems = log_completion_problems(summary)
    if args.json:
        print(json.dumps({"path": str(path), "complete": not problems, "problems": problems, **summary}, indent=2))
    else:
        end = summary["end_frame"]
        print(f"{path}: " + (f"ended at frame {end}" if end is not None else "no replay completion marker"))
        for problem in problems:
            print(problem, file=sys.stderr)
        for event in summary["issue_events"]:
            print(f"  line {event['line']}: {event['message']}")
        if stubs := summary["stubs"]:
            print(f"{stubs['reported']} stub rows with {stubs['calls']} calls")
            for stub in stubs["top"]:
                print(f"  {stub['calls']} {stub['kind']} {stub['name']}")
    return int(args.require_complete and bool(problems))


def cmd_list(args) -> int:
    scenes = select_scenes(validated_scenes(args.scenes), args.only, args.with_dependencies)
    if args.json:
        print(json.dumps({"scenes": [{"name": name, "frames": s["frames"], "milestone": s.get("milestone", ""),
                                      "after": s.get("after")} for name, s in scenes.items()]}, indent=2))
    else:
        for name, s in scenes.items():
            summary = ", ".join(part for part in (s.get("milestone"), f"{s['frames']} frames",
                                                 f"after {s['after']}" if "after" in s else None) if part)
            print(f"{name}: {summary}")
    return 0


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run")
    r.add_argument("--game", required=True, help="the captaintoad program")
    r.add_argument("--game-dir", required=True, help="the folder with layout.txt")
    r.add_argument("--out", required=True)
    r.add_argument("--save", help="a data folder to start from (copied; default: an empty one)")
    r.add_argument("--save-only", action="store_true", help="copy save and import state without auxiliary profile files")
    r.add_argument("--max-profile-bytes", type=int, metavar="COUNT", help="cap bytes copied from each starting profile")
    r.add_argument("--only")
    r.add_argument("--with-dependencies", action="store_true", help="rerun prerequisite scenes for --only")
    r.add_argument("--dry-run", action="store_true", help="preview the run without launching the game or writing files")
    r.add_argument("--diagnose-log", action="store_true", help="summarize runtime log diagnostics for each run")
    r.add_argument("--require-clean-log", action="store_true", help="require runtime completion and no capture failures")
    r.add_argument("--write-report", action="store_true", help="save replay-report.json next to the captures")
    r.add_argument("--junit", help="write a new JUnit XML report")
    r.add_argument("--times", type=int, default=1)
    r.add_argument("--jobs", type=int, default=1, help="maximum concurrent repeats within each scene; timing can vary when shared")
    r.add_argument("--expected", help="a folder of expected hashes, <scene>.txt")
    r.add_argument("--shots", action="store_true", help="write the scripts' shots as PNG files")
    r.add_argument("--shot-frames", help="write PNG files for frames selected as N, A-B, every:N or all")
    r.add_argument("--shot-index", action="store_true", help="record and validate screenshot frame, size and hash metadata")
    r.add_argument("--shot-limit", type=int, default=0, help="fail after this many successfully written PNGs per repeat")
    r.add_argument("--shot-byte-limit", type=int, default=0, help="cap total PNG bytes written per repeat")
    r.add_argument("--expected-shots", help="compare each capture with <scene>.shots in this folder")
    r.add_argument("--shot-threshold", type=int, default=0, help="ignore up to this channel difference against expected screenshots")
    r.add_argument("--max-shot-changes", type=int, default=0, help="allow this many changed pixels per expected screenshot")
    r.add_argument("--window-size", help="set the game's headless width and height in pixels")
    r.add_argument("--audio", action="store_true", help="record the final mix as WAV and compare samples across repeats")
    r.add_argument("--expected-audio", help="record audio and compare it against <scene>.wav in this folder")
    r.add_argument("--audio-tolerance", type=int, metavar="AMPLITUDE",
                   help="maximum allowed absolute PCM16 sample difference in audio comparisons")
    r.add_argument("--require-audio-signal", action="store_true", help="record audio and fail on an all-silent WAV")
    r.add_argument("--gpu-timing", action="store_true", help="save and summarize the renderer's timing CSV")
    r.add_argument("--timing-frames", help="select frames used in the timing summary")
    r.add_argument("--wall-p95-ms", type=float, help="fail if presented-frame wall time exceeds this p95 limit")
    r.add_argument("--expected-timing", help="compare every run against <scene>.timing.csv in this folder")
    r.add_argument("--limit-ms", action="append", default=[], metavar="METRIC.STAT=LIMIT",
                   help="maximum absolute timing for each run (repeatable)")
    r.add_argument("--regression-ms", action="append", default=[], metavar="METRIC.STAT=LIMIT",
                   help="maximum timing increase over the expected capture (repeatable)")
    r.add_argument("--regression-count", action="append", default=[], metavar="COUNTER.STAT=LIMIT",
                   help="maximum counter increase over the expected capture (repeatable)")
    r.add_argument("--timeout", type=float)
    r.add_argument("--json", action="store_true", help="write a structured report of the replay runs")
    c = sub.add_parser("compare")
    c.add_argument("a")
    c.add_argument("b")
    c.add_argument("--frames")
    c.add_argument("--details", type=int, metavar="COUNT", help="include the first COUNT changed audio or picture frames")
    c.add_argument("--audio", action="store_true", help="compare PCM16 samples in WAV files or replay output folders")
    c.add_argument("--audio-tolerance", type=int, metavar="AMPLITUDE",
                   help="maximum allowed absolute PCM16 sample difference in audio comparisons")
    c.add_argument("--audio-window", nargs=3, type=int, metavar=("LEFT_START", "RIGHT_START", "COUNT"),
                   help="compare equal-length audio windows from 1-based frame numbers")
    c.add_argument("--max-audio-changes", type=int, metavar="COUNT", help="allow this many audio frames above tolerance")
    c.add_argument("--json", action="store_true", help="write a structured comparison report")
    shot_diff = sub.add_parser("compare-shots")
    shot_diff.add_argument("left")
    shot_diff.add_argument("right")
    shot_diff.add_argument("--threshold", type=int, default=0, help="ignore channel differences up to this value")
    shot_diff.add_argument("--max-changed-pixels", type=int, default=0)
    shot_diff.add_argument("--crop", nargs=4, type=int, metavar=("X", "Y", "WIDTH", "HEIGHT"))
    shot_diff.add_argument("--ignore-alpha", action="store_true")
    shot_diff.add_argument("--diff-image", help="write a new PNG showing changed pixels")
    shot_diff.add_argument("--shot", action="append", metavar="NAME", help="compare this filename in both folders")
    shot_diff.add_argument("--max-total-changed-pixels", type=int, metavar="COUNT", help="changed-pixel budget across both folders")
    shot_diff.add_argument("--details", type=int, metavar="COUNT", help="limit the number of file comparisons included in the report")
    shot_diff.add_argument("--json", action="store_true")
    sheet = sub.add_parser("screenshot-sheet")
    sheet.add_argument("folder")
    sheet.add_argument("output")
    sheet.add_argument("--columns", type=int, default=4)
    sheet.add_argument("--tile", nargs=2, type=int, default=(320, 180), metavar=("WIDTH", "HEIGHT"))
    sheet.add_argument("--gap", type=int, default=4)
    sheet.add_argument("--background", default="202020", help="six hexadecimal RGB digits")
    sheet.add_argument("--upscale", action="store_true")
    sheet.add_argument("--shot", action="append", metavar="NAME")
    sheet.add_argument("--order", choices=("name", "capture"), default="name")
    sheet.add_argument("--json", action="store_true")
    a = sub.add_parser("audio")
    a.add_argument("file")
    a.add_argument("--require-signal", action="store_true", help="fail if every sample is zero")
    a.add_argument("--signal-floor", type=int, default=1, metavar="AMPLITUDE",
                   help="minimum absolute PCM16 amplitude counted as signal")
    a.add_argument("--min-active-channels", type=int, metavar="COUNT",
                   help="fail unless at least COUNT channels reach the signal floor")
    a.add_argument("--max-gap-frames", type=int, metavar="COUNT", help="allow this many silent frames between active samples per channel")
    a.add_argument("--max-rail-samples", type=int, metavar="COUNT", help="allow this many full-scale samples per channel")
    a.add_argument("--json", action="store_true", help="write a structured audio summary")
    t = sub.add_parser("timing")
    t.add_argument("file")
    t.add_argument("candidate", nargs="?")
    t.add_argument("--frames")
    t.add_argument("--max-p95-regression-ms", type=float, help="maximum increase in the wall-time p95")
    t.add_argument("--limit-ms", action="append", default=[], metavar="METRIC.STAT=LIMIT",
                   help="maximum absolute timing of the last capture (repeatable)")
    t.add_argument("--regression-ms", action="append", default=[], metavar="METRIC.STAT=LIMIT",
                   help="maximum timing increase over the baseline (repeatable)")
    t.add_argument("--regression-count", action="append", default=[], metavar="COUNTER.STAT=LIMIT",
                   help="maximum counter increase over the baseline (repeatable)")
    t.add_argument("--frame-metric", action="append", default=[], choices=TIMING_FIELDS,
                   help="show slow individual frames for this column (repeatable)")
    t.add_argument("--frame-regression-ms", action="append", default=[], metavar="COLUMN=LIMIT",
                   help="maximum increase at any matching frame (repeatable)")
    t.add_argument("--frame-details", type=int, default=5, metavar="COUNT",
                   help="maximum number of individual frames to show for each column")
    t.add_argument("--json", action="store_true", help="write the timing summary and any changes as JSON")
    b = sub.add_parser("bless")
    b.add_argument("--shots", action="store_true", help="approve validated scene screenshots alongside picture hashes")
    b.add_argument("out")
    b.add_argument("expected")
    b.add_argument("--only")
    b.add_argument("--audio", action="store_true", help="approve each scene's WAV recording with its picture hashes")
    b.add_argument("--timing", action="store_true", help="approve each scene's timing CSV with its picture hashes")
    b.add_argument("--dry-run", action="store_true", help="validate the planned approval without writing files")
    b.add_argument("--json", action="store_true", help="write a structured baseline approval report")
    lint = sub.add_parser("lint")
    lint.add_argument("--strict-schedule", action="store_true", help="check the script schedule against each scene's end")
    lint.add_argument("--json", action="store_true", help="write a structured validation report")
    timeline = sub.add_parser("timeline")
    timeline.add_argument("script")
    timeline.add_argument("--end-frame", help="latest frame the run is allowed to reach")
    timeline.add_argument("--json", action="store_true", help="report scheduled and trigger-dependent instructions")
    inspect = sub.add_parser("inspect")
    inspect.add_argument("out")
    inspect.add_argument("--verify", action="store_true", help="validate the recorded hash, PNG, WAV and CSV artifacts")
    inspect.add_argument("--json", action="store_true", help="report saved scene results as JSON")
    inspect.add_argument("--junit", help="write a new JUnit XML report, including artifact checks with --verify")
    reports = sub.add_parser("compare-reports")
    reports.add_argument("left")
    reports.add_argument("right")
    reports.add_argument("--only")
    reports.add_argument("--verify", action="store_true", help="verify the artifacts in both reports")
    reports.add_argument("--hashes", action="store_true", help="compare corresponding picture hash files")
    reports.add_argument("--details", type=int, default=0, help="include this many changed picture frames per repeat")
    reports.add_argument("--require-same-repeats", action="store_true")
    reports.add_argument("--max-slower-percent", type=float, help="maximum increase in median wall time")
    reports.add_argument("--json", action="store_true")
    bundle = sub.add_parser("bundle")
    bundle.add_argument("folder")
    bundle.add_argument("output")
    bundle.add_argument("--only", help="include these scenes")
    bundle.add_argument("--dry-run", action="store_true")
    bundle.add_argument("--max-bytes", type=int, help="maximum uncompressed bundle size")
    bundle.add_argument("--json", action="store_true")
    inspect_bundle = sub.add_parser("inspect-bundle")
    inspect_bundle.add_argument("archive")
    inspect_bundle.add_argument("--verify", action="store_true", help="stream and revalidate each archived artifact")
    inspect_bundle.add_argument("--max-bytes", type=int, help="maximum declared uncompressed archive size")
    inspect_bundle.add_argument("--require-passed", action="store_true", help="fail if any archived scene did not pass")
    inspect_bundle.add_argument("--json", action="store_true")
    log = sub.add_parser("log")
    log.add_argument("file")
    log.add_argument("--details", type=int, default=10)
    log.add_argument("--require-complete", action="store_true")
    log.add_argument("--json", action="store_true")
    listing = sub.add_parser("list")
    listing.add_argument("--only")
    listing.add_argument("--with-dependencies", action="store_true", help="include prerequisites of selected scenes")
    listing.add_argument("--json", action="store_true", help="write scene names, durations and dependencies as JSON")
    for command in (r, b, lint, listing):
        command.add_argument("--scenes", type=Path, help="read a different scene definition file")
    args = p.parse_args(argv)
    try:
        return {"run": cmd_run, "compare": cmd_compare, "compare-shots": cmd_compare_shots, "screenshot-sheet": cmd_screenshot_sheet,
                "audio": cmd_audio, "timing": cmd_timing, "bless": cmd_bless,
                "lint": cmd_lint, "list": cmd_list, "timeline": cmd_timeline, "inspect": cmd_inspect,
                "log": cmd_log, "compare-reports": cmd_compare_reports, "bundle": cmd_bundle,
                "inspect-bundle": cmd_inspect_bundle}[args.cmd](args)
    except (OSError, ValueError, csv.Error, RollbackFailure) as exc:
        if args.cmd == "compare" and args.json:
            print(json.dumps({"equal": False, "error": str(exc), "comparisons": []}))
        elif args.cmd in ("compare-shots", "screenshot-sheet", "log", "bundle", "inspect-bundle") and args.json:
            print(json.dumps({"passed": False, "error": str(exc)}))
        elif args.cmd == "run" and args.json:
            print(json.dumps({"passed": False, "error": str(exc), "scenes": []}))
        elif args.cmd == "lint" and args.json:
            print(json.dumps({"passed": False, "error": str(exc), "scene_count": 0, "problems": []}))
        elif args.cmd == "list" and args.json:
            print(json.dumps({"error": str(exc), "scenes": []}))
        elif args.cmd == "timeline" and args.json:
            print(json.dumps({"passed": False, "error": str(exc), "steps": []}))
        elif args.cmd in ("inspect", "compare-reports") and args.json:
            print(json.dumps({"passed": False, "error": str(exc), "scenes": []}))
        elif args.cmd == "timing" and args.json:
            print(json.dumps({"passed": False, "error": str(exc), "captures": [], "same_frames": None,
                              "changes_ms": {}, "count_changes": {}, "problems": []}))
        elif args.cmd == "audio" and args.json:
            print(json.dumps({"passed": False, "error": str(exc), "audio": None}))
        elif args.cmd == "bless" and args.json:
            print(json.dumps({"passed": False, "dry_run": args.dry_run, "published": False, "scenes": [],
                              "problems": [str(exc)]}))
        else:
            print(f"{args.cmd}: {exc}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print(f"{args.cmd}: interrupted", file=sys.stderr)
        return 130


if __name__ == "__main__":
    sys.exit(main())
