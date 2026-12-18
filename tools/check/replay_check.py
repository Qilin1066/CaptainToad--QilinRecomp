#!/usr/bin/env python3
"""Play scripted scenes deterministically and check what the game showed, picture hash by picture hash.

    tools/check/replay_check.py run --game <captaintoad> --game-dir <folder with layout.txt> --out <dir>
                                    [--save <data folder>] [--only name,...] [--times n] [--expected <dir>]
                                    [--shots] [--timeout seconds]
    tools/check/replay_check.py compare <hashes or dir> <hashes or dir> [--frames <frames>]
    tools/check/replay_check.py bless <out dir> <expected dir> [--only name,...]
    tools/check/replay_check.py lint
    tools/check/replay_check.py list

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
Expected hashes are hashes only, kept outside the repository with the player's game: `bless` writes them from a run
that was looked at and found right.

`compare` checks two hash files (or two --out folders, scene by scene) and names the first frame where they part.
`lint` checks the scenes: their fields and their scripts (the runtime's script grammar, runtime/replay).
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass, field
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCENES = HERE / "replay_scenes.json"
FPS = 60

# ---- the script grammar (runtime/replay/src/script.cpp; both read runtime/replay/tests/script_corpus.txt) ----------

BUTTONS = {b.lower() for b in ("A", "B", "X", "Y", "L", "R", "ZL", "ZR", "Plus", "Minus", "Up", "Down", "Left",
                               "Right", "LStick", "RStick")}
_FRAMES = re.compile(r"[0-9]+")
_SECONDS = re.compile(r"([0-9]+\.?[0-9]*|\.[0-9]+)[sS]")
_FLOAT = re.compile(r"[+-]?([0-9]+\.?[0-9]*|\.[0-9]+)")
_INT = re.compile(r"-?[0-9]+")
_NAME = re.compile(r"[A-Za-z0-9_.-]{1,64}")
_HEX16 = re.compile(r"[0-9A-Fa-f]{16}")


def _frame_count(text: str) -> int | None:
    if not _FRAMES.fullmatch(text):
        return None
    digits = text.lstrip("0") or "0"
    if len(digits) > 20:
        return None
    value = int(digits)
    return value if value <= (1 << 64) - 1 else None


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
    parts = [p.strip() for p in text.split(",")]
    if len(parts) != n or not all(len(p) <= 40 and _FLOAT.fullmatch(p) for p in parts):
        return None
    return [float(p) for p in parts]


def _offset(text: str) -> tuple[str, int | None]:
    base, plus, rest = text.partition("+")
    return base, (parse_time(rest) if plus else 0)


def check_line(text: str) -> str | None:
    """Why a script line isn't one, or None."""
    text = text.split("#", 1)[0].strip()
    if not text:
        return None
    w = text.split()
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
    if verb in ("lstick", "rstick") and args and "," in args[0]:
        v = _floats(args[0], 2) if len(args) == 1 else None
        if v is None:
            return "a stick takes x,y"
        return None if all(abs(x) <= 1 for x in v) else "a stick's x and y are -1 to 1"
    if verb == "touch":
        xy = args[0].split(",") if len(args) == 1 else []
        if len(xy) != 2 or not all(_INT.fullmatch(p.strip()) for p in xy):
            return "touch takes x,y in pixels"
        x, y = (_frame_count(p.strip().removeprefix("-")) for p in xy)
        if x is not None and y is not None and x < 1280 and y < 720 and all(not p.startswith("-") or v == 0 for p, v in zip(xy, (x, y))):
            return None
        return "touch is 0..1279, 0..719"
    if verb in ("gyro", "accel"):
        v = _floats(args[0], 3) if len(args) == 1 else None
        if v is None:
            return f"{verb} takes x,y,z"
        return None if all(abs(x) <= 100 for x in v) else f"{verb} is out of range"
    if verb == "shot":
        if held:
            return "shot isn't held"
        return None if not args or (len(args) == 1 and _NAME.fullmatch(args[0])) else "shot takes a file name"
    if verb in ("end", "connect", "disconnect"):
        if held:
            return f"{verb} isn't held"
        return f"{verb} takes nothing" if args else None
    for b in w[i:]:
        if b.lower() not in BUTTONS:
            return f"no input called {b}"
    return None


def check_script(lines: list[str]) -> list[str]:
    return [f"line {n}: {why}" for n, line in enumerate(lines, 1)
            if (why := check_line(line.removeprefix("\ufeff") if n == 1 else line))]


# ---- frame sets and hash files ----------------------------------------------------------------------------------

def parse_frames(text: str | None):
    """A predicate for "all", "N", "A-B", "every:N" lists (runtime/replay's FrameSet); None for all frames."""
    if not text or text.strip().lower() in ("", "all"):
        return None
    ranges, every = [], []
    for part in (p.strip() for p in text.split(",")):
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
    return lambda f: any(a <= f <= b for a, b in ranges) or any(f and f % n == 0 for n in every)


@dataclass
class Picture:
    frame: int
    hash: str
    size: str
    colors: int


def parse_hash_line(line: str) -> Picture | None:
    """"00000120 picture 0123456789ABCDEF 1280x720 colors 37" (runtime/replay's hash_line)."""
    w = line.split()
    if len(w) < 3 or w[1] != "picture" or not w[0].isdigit():
        return None
    colors = int(w[5]) if len(w) >= 6 and w[4] == "colors" else 0
    return Picture(int(w[0]), w[2].upper(), w[3] if len(w) > 3 else "", colors)


def read_hashes(path: Path) -> list[str]:
    return sorted(line.strip() for line in path.read_text(encoding="utf-8").splitlines() if line.strip())


def select(lines: list[str], frames) -> list[str]:
    if frames is None:
        return lines
    return [line for line in lines if (p := parse_hash_line(line)) and frames(p.frame)]


def compare_lines(a: list[str], b: list[str]) -> tuple[bool, str]:
    if a == b:
        return True, f"identical: {len(a)} pictures"
    first = next((i for i, (x, y) in enumerate(zip(a, b)) if x != y), min(len(a), len(b)))
    at = (a[first] if first < len(a) else b[first]).split()[0]
    differ = len(set(a) ^ set(b))
    return False, f"they part at frame {int(at)} ({differ} lines differ; {len(a)} and {len(b)} lines)"


def check_requirements(lines: list[str], require: dict) -> list[str]:
    """What a run's hashes fail of a scene's "require"."""
    pictures = [p for p in map(parse_hash_line, lines) if p]
    by_frame = {p.frame: p for p in pictures}
    problems = []
    want = require.get("frames")
    last = max(by_frame, default=0)
    if want and last < want:
        problems.append(f"{last} frames shown, {want} wanted")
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


def load_scenes(only: str | None = None, path: Path | None = None) -> dict:
    scenes = json.loads((path or SCENES).read_text(encoding="utf-8"))
    scenes = {k: v for k, v in scenes.items() if not k.startswith("_")}
    if only:
        names = only.split(",")
        missing = [n for n in names if n not in scenes]
        if missing:
            sys.exit(f"no scene called {', '.join(missing)} (scenes: {', '.join(scenes)})")
        scenes = {n: scenes[n] for n in names}
    return scenes


def lint_scenes(scenes: dict) -> list[str]:
    problems, seen = [], []
    for name, s in scenes.items():
        if unknown := set(s) - SCENE_KEYS:
            problems.append(f"{name}: unknown keys {', '.join(sorted(unknown))}")
        if not isinstance(s.get("frames"), int) or s["frames"] <= 0:
            problems.append(f"{name}: frames, the frame it ends at, is a whole number")
        problems += [f"{name}: {p}" for p in check_script(s.get("script", []))]
        if "check" in s and not isinstance(s["check"], str):
            problems.append(f"{name}: check is text (\"all\", \"60\", \"1-60, every:30\"), not {type(s['check']).__name__}")
        else:
            try:
                parse_frames(s.get("check"))
            except ValueError as e:
                problems.append(f"{name}: check: {e}")
        env = s.get("env", {})
        if not isinstance(env, dict) or not all(isinstance(k, str) and isinstance(v, str) for k, v in env.items()):
            problems.append(f"{name}: env maps names to text values (\"TOAD_FPS\": \"60\", quoted)")
        if "after" in s and s["after"] not in seen:
            problems.append(f"{name}: starts after {s['after']}, which isn't a scene before it")
        seen.append(name)
    return problems


def scene_env(scene: dict, save: Path, script: Path, hashes: Path, shots: Path | None) -> dict:
    env = dict(os.environ)
    for k in [k for k in env if k.startswith("TOAD_")]:
        del env[k]  # (only what the scene sets)
    env.update({
        "TOAD_SAVE_DIR": str(save),
        "TOAD_REPLAY": str(script),
        "TOAD_REPLAY_FRAMES": str(scene["frames"]),
        "TOAD_PICTURE_HASHES": str(hashes),
        "TOAD_HEADLESS": "1",
    })
    if shots:
        env["TOAD_SHOTS"] = str(shots)
    env.update({str(k): str(v) for k, v in scene.get("env", {}).items()})
    return env


@dataclass
class Run:
    code: int
    wall: float
    hashes: Path
    log: Path
    problems: list[str] = field(default_factory=list)


def run_scene(command: list[str], name: str, scene: dict, out: Path, save: Path | None, shots: bool,
              timeout: float | None = None, tag: str = "") -> Run:
    """One run of a scene: its data folder from `save` (copied), hashes into <out>/<name><tag>.txt."""
    work = out / f"{name}{tag}.save"
    if work.exists():
        shutil.rmtree(work)
    if save and save.exists():
        shutil.copytree(save, work, ignore=shutil.ignore_patterns("*.log", "*.lock"))
    else:
        work.mkdir(parents=True)
    script = out / f"{name}.script.txt"
    script.write_text("\n".join(scene.get("script", [])) + "\n", encoding="utf-8")
    log = out / f"{name}{tag}.log"
    target = out / f"{name}{tag}.txt"
    with tempfile.TemporaryDirectory(prefix="toad-replay-") as tmp:
        raw = Path(tmp) / "hashes.raw"
        raw.touch()
        env = scene_env(scene, work, script, raw, out / f"{name}{tag}.shots" if shots else None)
        limit = timeout or scene.get("timeout") or max(120.0, scene["frames"] / 10)
        start = time.monotonic()
        problems = []
        with open(log, "wb") as lf:
            proc = subprocess.Popen(command, env=env, stdout=lf, stderr=subprocess.STDOUT)
            try:
                code = proc.wait(timeout=limit)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                code = -1
                problems.append(f"stopped after {limit:.0f} s")
        wall = time.monotonic() - start
        target.write_text("\n".join(read_hashes(raw)) + "\n", encoding="utf-8")
    if code != 0 and not problems:
        problems.append(f"the game exited with {code}")
    return Run(code, wall, target, log, problems)


def cmd_run(args) -> int:
    if args.times < 1:
        sys.exit("--times takes 1 or more")
    if args.save and not Path(args.save).is_dir():
        # (else every scene would start from an empty data folder and be compared as if from this one)
        sys.exit(f"--save: no data folder at {args.save}")
    if not Path(args.game).is_file():
        sys.exit(f"--game: no program at {args.game}")
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    scenes = load_scenes(args.only)
    if problems := lint_scenes(load_scenes()):
        sys.exit("replay_scenes.json:\n  " + "\n  ".join(problems))
    command = [args.game, "--game", args.game_dir]
    expected = Path(args.expected) if args.expected else None
    results = {}
    for name, scene in scenes.items():
        if "after" in scene:
            save = out / f"{scene['after']}.save"
            if not save.exists():
                sys.exit(f"{name}: starts after {scene['after']}, whose data folder isn't in {out} (run that first)")
        else:
            save = Path(args.save) if args.save else None
        runs = []
        for n in range(args.times):
            tag = f".run{n + 1}" if args.times > 1 else ""
            run = run_scene(command, name, scene, out, save, args.shots, args.timeout, tag)
            runs.append(run)
            print(f"{name}{tag}: {scene['frames']} frames in {run.wall:.1f} s -> {run.hashes}")
        first = runs[0]
        problems = list(first.problems)
        for other in runs[1:]:
            problems += other.problems
            same, text = compare_lines(read_hashes(first.hashes), read_hashes(other.hashes))
            print(f"{name}: run 1 and {other.hashes.name}: {text}")
            if not same:
                problems.append(f"not deterministic: {text}")
        if args.times > 1:
            shutil.copyfile(first.hashes, out / f"{name}.txt")
            if (out / f"{name}.run1.log").exists():  # (the <scene>.log the documentation names: run 1's)
                shutil.copyfile(out / f"{name}.run1.log", out / f"{name}.log")
            if (out / f"{name}.save").exists():
                shutil.rmtree(out / f"{name}.save")
            shutil.copytree(out / f"{name}.run1.save", out / f"{name}.save")
        lines = read_hashes(out / f"{name}.txt")
        problems += check_requirements(lines, scene.get("require", {}))
        if expected:
            want_file = expected / f"{name}.txt"
            if not want_file.exists():
                problems.append(f"no expected hashes ({want_file})")
            else:
                frames = parse_frames(scene.get("check"))
                same, text = compare_lines(select(read_hashes(want_file), frames), select(lines, frames))
                if not same:
                    problems.append(f"expected hashes: {text}")
        results[name] = problems
    print()
    for name, problems in results.items():
        print(f"{'PASS' if not problems else 'FAIL'} {name}" + ("" if not problems else ": " + "; ".join(problems)))
    return 1 if any(results.values()) else 0


def cmd_compare(args) -> int:
    a, b = Path(args.a), Path(args.b)
    frames = parse_frames(args.frames)
    pairs = []
    if a.is_dir() and b.is_dir():
        for f in sorted(a.glob("*.txt")):
            if ".run" not in f.name and ".script" not in f.name and (b / f.name).exists():
                pairs.append((f.stem, f, b / f.name))
        if not pairs:
            sys.exit("no scene's hashes in both folders")
    elif a.is_dir() or b.is_dir():
        # One folder and one file: the folder's file of the same name.
        folder, file = (a, b) if a.is_dir() else (b, a)
        other = folder / file.name
        if not other.is_file():
            sys.exit(f"{folder} has no {file.name}: compare takes two hash files or two --out folders")
        pairs.append((file.name, *((other, file) if a.is_dir() else (file, other))))
    else:
        pairs.append((a.name, a, b))
    failed = False
    for name, x, y in pairs:
        same, text = compare_lines(select(read_hashes(x), frames), select(read_hashes(y), frames))
        print(f"{name}: {text}")
        failed |= not same
    return 1 if failed else 0


def cmd_bless(args) -> int:
    out, expected = Path(args.out), Path(args.expected)
    expected.mkdir(parents=True, exist_ok=True)
    for name, scene in load_scenes(args.only).items():
        src = out / f"{name}.txt"
        if not src.exists():
            print(f"{name}: no hashes in {out}")
            continue
        lines = select(read_hashes(src), parse_frames(scene.get("check")))
        (expected / f"{name}.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
        print(f"{name}: {len(lines)} hashes -> {expected / (name + '.txt')}")
    return 0


def cmd_lint(_args) -> int:
    problems = lint_scenes(load_scenes())
    for p in problems:
        print(p)
    print(f"{len(load_scenes())} scenes, {len(problems)} problems")
    return 1 if problems else 0


def cmd_list(_args) -> int:
    for name, s in load_scenes().items():
        print(f"{name}: {s.get('milestone', '')}, {s['frames']} frames" + (f", after {s['after']}" if "after" in s else ""))
    return 0


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run")
    r.add_argument("--game", required=True, help="the captaintoad program")
    r.add_argument("--game-dir", required=True, help="the folder with layout.txt")
    r.add_argument("--out", required=True)
    r.add_argument("--save", help="a data folder to start from (copied; default: an empty one)")
    r.add_argument("--only")
    r.add_argument("--times", type=int, default=1)
    r.add_argument("--expected", help="a folder of expected hashes, <scene>.txt")
    r.add_argument("--shots", action="store_true", help="write the scripts' shots as PNG files")
    r.add_argument("--timeout", type=float)
    c = sub.add_parser("compare")
    c.add_argument("a")
    c.add_argument("b")
    c.add_argument("--frames")
    b = sub.add_parser("bless")
    b.add_argument("out")
    b.add_argument("expected")
    b.add_argument("--only")
    sub.add_parser("lint")
    sub.add_parser("list")
    args = p.parse_args(argv)
    return {"run": cmd_run, "compare": cmd_compare, "bless": cmd_bless, "lint": cmd_lint, "list": cmd_list}[args.cmd](args)


if __name__ == "__main__":
    sys.exit(main())
