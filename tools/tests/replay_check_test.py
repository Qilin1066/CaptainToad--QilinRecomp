#!/usr/bin/env python3
"""tools/check/replay_check.py without the game: its script check against the runtime's corpus, frame sets, hash
lines, comparisons, requirements, the scenes file, and whole runs of a fake game that writes hashes as the program
does (TOAD_REPLAY_FRAMES, TOAD_PICTURE_HASHES, TOAD_SAVE_DIR). Exit 0 when every check passes."""
import io
import json
import os
import sys
import tempfile
import textwrap
from contextlib import redirect_stdout
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "check"))
import replay_check as rc  # noqa: E402

failures = []


def check(cond, what):
    print(("ok " if cond else "FAIL ") + what)
    if not cond:
        failures.append(what)


def corpus():
    cases = 0
    for line in (ROOT / "runtime" / "replay" / "tests" / "script_corpus.txt").read_text(encoding="utf-8").splitlines():
        if not line or line.startswith("#"):
            continue
        want = line.startswith("ok ")
        text = line[3:] if want else line[4:]
        why = rc.check_line(text)
        check((why is None) == want, f"{'parses' if want else 'refused'}: {text}" + (f" ({why})" if want and why else ""))
        cases += 1
    check(cases > 30, "the corpus has its cases")
    check(rc.check_script(["1 A", "", "# c", "2 nothing"]) == ["line 4: no input called nothing"], "errors name the line")
    check(rc.check_script(["\ufeff1 LStick"]) == [], "a UTF-8 BOM at the start of a script is accepted")


def frames_and_hashes():
    check(rc.parse_time("2.5s") == 150 and rc.parse_time("12") == 12 and rc.parse_time("x") is None, "times")
    check(rc.parse_time("9999999.5s") == 599999970 and rc.parse_time("0.075s") == 5, "seconds retain precision and round half up")
    f = rc.parse_frames("1,60,100-200,every:7")
    check(f(1) and f(60) and f(150) and f(14) and not f(2) and not f(201) and not f(0), "a frame set")
    check(rc.parse_frames("all") is None and rc.parse_frames("") is None, "all frames")
    for bad in ("5-2", "every:0", "x", "every:+2", "18446744073709551616", "every:18446744073709551616"):
        try:
            rc.parse_frames(bad)
            check(False, f"refused: {bad}")
        except ValueError:
            check(True, f"refused: {bad}")
    p = rc.parse_hash_line("00000120 picture 0123456789abcdef 1280x720 colors 37")
    check(p and p.frame == 120 and p.hash == "0123456789ABCDEF" and p.size == "1280x720" and p.colors == 37, "a hash line")
    check(rc.parse_hash_line("hash 1 2") is None, "not a hash line")
    a = [line(f, f) for f in range(1, 6)]
    b = a[:3] + [line(4, 99), line(5, 5)]
    check(rc.compare_lines(a, a) == (True, "identical: 5 pictures"), "the same")
    same, text = rc.compare_lines(a, b)
    check(not same and "part at frame 4" in text and "2 lines differ" in text, "they part at frame 4: " + text)
    check(rc.select(a, rc.parse_frames("2,5")) == [a[1], a[4]], "selecting frames")
    same, _ = rc.compare_lines(rc.select(a, rc.parse_frames("1-3")), rc.select(b, rc.parse_frames("1-3")))
    check(same, "the checked frames alone")


def line(frame, h, colors=3):
    return f"{frame:08d} picture {h:016X} 8x4 colors {colors}"


def requirements():
    lines = [line(f, f, 1 if f == 2 else 3) for f in range(1, 11)]
    check(rc.check_requirements(lines, {"frames": 10, "varied": [3], "changes": True}) == [], "a run that's all there")
    p = rc.check_requirements(lines, {"frames": 11, "varied": [2, 12]})
    check(p == ["10 frames shown, 11 wanted", "frame 2's picture is one colour", "no picture at frame 12"], "what it lacks")
    still = [line(f, 7) for f in range(1, 4)]
    check(rc.check_requirements(still, {"changes": True}) == ["every picture is the same"], "a still screen")


def scenes():
    real = rc.load_scenes()
    check(rc.lint_scenes(real) == [], "the scenes file")
    for m in ("boot_first_frame", "title_screen", "file_select", "first_level_start"):
        check(m in real, f"a scene for {m}")
    bad = {"a": {"frames": 0, "script": ["1 Q"], "check": "3-1", "bogus": 1}, "b": {"frames": 5, "after": "c"}}
    problems = rc.lint_scenes(bad)
    check(len(problems) == 5, "a bad scenes file's problems: " + "; ".join(problems))
    env = rc.scene_env({"frames": 9, "env": {"TOAD_LANGUAGE": "fr"}}, Path("s"), Path("x.txt"), Path("h"), Path("p"))
    check(env["TOAD_REPLAY"] == "x.txt" and env["TOAD_REPLAY_FRAMES"] == "9" and env["TOAD_HEADLESS"] == "1" and
          env["TOAD_SHOTS"] == "p" and env["TOAD_LANGUAGE"] == "fr" and env["TOAD_SAVE_DIR"] == "s", "a scene's environment")


FAKE = textwrap.dedent("""\
    # A stand-in for captaintoad: a picture a frame, hashed as the program hashes them, in no particular order.
    import os, sys
    from pathlib import Path
    n = int(os.environ["TOAD_REPLAY_FRAMES"])
    save = Path(os.environ["TOAD_SAVE_DIR"])
    runs = int((save / "runs").read_text()) if (save / "runs").exists() else 0
    (save / "runs").write_text(str(runs + 1))
    script = Path(os.environ["TOAD_REPLAY"]).read_text()
    drift = os.environ.get("FAKE_DRIFT")
    if drift and Path(drift).exists():
        bump = 1
    else:
        bump = 0
        if drift:
            Path(drift).write_text("next run differs")
    with open(os.environ["TOAD_PICTURE_HASHES"], "w") as f:
        for frame in reversed(range(1, n + 1)):
            h = (frame * 0x9E3779B97F4A7C15 + len(script) + runs * 1000 + (bump if frame > 3 else 0)) & (2**64 - 1)
            f.write(f"{frame:08d} picture {h:016X} 1280x720 colors {1 if frame == 1 else 9}\\n")
    print("ran", sys.argv[1:])
    sys.exit(int(os.environ.get("FAKE_EXIT", "0")))
""")


def runs():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        fake = tmp / "fake_game.py"
        fake.write_text(FAKE, encoding="utf-8")
        scenes_file = tmp / "scenes.json"
        scenes_file.write_text(json.dumps({
            "first": {"frames": 10, "script": ["5 A"], "check": "5,10", "require": {"frames": 10, "varied": [5]}},
            "second": {"frames": 6, "after": "first", "script": []},
        }), encoding="utf-8")
        old_scenes = rc.SCENES
        rc.SCENES = scenes_file
        try:
            out = tmp / "out"
            args = ["run", "--game", sys.executable, "--game-dir", str(fake), "--out", str(out)]
            # (--game-dir stands in as the fake's script: the command is [python, --game, fake.py]; see below)
            real_run_scene = rc.run_scene

            def run_scene(command, *rest, **kw):
                return real_run_scene([sys.executable, str(fake)] + command[1:], *rest, **kw)

            rc.run_scene = run_scene
            buf = io.StringIO()
            with redirect_stdout(buf):
                code = rc.main(args + ["--times", "2"])
            text = buf.getvalue()
            check(code == 0 and "PASS first" in text and "PASS second" in text, "two scenes pass, run twice each")
            check("identical: 10 pictures" in text, "the two runs compared")
            lines = rc.read_hashes(out / "first.txt")
            check(len(lines) == 10 and lines == sorted(lines), "the hashes kept sorted")
            check((out / "second.save" / "runs").read_text() == "2", "\"after\" starts from the first scene's data folder")

            with redirect_stdout(io.StringIO()):
                rc.main(["bless", str(out), str(tmp / "expected")])
            check(len(rc.read_hashes(tmp / "expected" / "first.txt")) == 2, "blessed: the checked frames only")
            buf = io.StringIO()
            with redirect_stdout(buf):
                code = rc.main(args + ["--only", "first", "--expected", str(tmp / "expected")])
            check(code == 0 and "PASS first" in buf.getvalue(), "the same hashes as expected")

            os.environ["FAKE_DRIFT"] = str(tmp / "drift")
            buf = io.StringIO()
            with redirect_stdout(buf):
                code = rc.main(args + ["--only", "first", "--times", "2"])
            del os.environ["FAKE_DRIFT"]
            check(code == 1 and "not deterministic" in buf.getvalue() and "part at frame 4" in buf.getvalue(),
                  "two runs that differ fail, naming the frame")
            buf = io.StringIO()
            with redirect_stdout(buf):
                code = rc.main(["compare", str(out / "first.run1.txt"), str(out / "first.run2.txt"), "--frames", "1-3"])
            check(code == 0, "compared on frames 1-3 alone they agree")

            scenes_file.write_text(json.dumps({"first": {"frames": 10, "script": ["9 A for 2"], "require": {"varied": [1]}}}))
            buf = io.StringIO()
            with redirect_stdout(buf):
                code = rc.main(args + ["--expected", str(tmp / "expected")])
            text = buf.getvalue()
            check(code == 1 and "frame 1's picture is one colour" in text and "expected hashes: they part at frame 5" in text,
                  "a changed script fails against the expected hashes and the requirements")

            os.environ["FAKE_EXIT"] = "3"
            buf = io.StringIO()
            with redirect_stdout(buf):
                code = rc.main(args)
            del os.environ["FAKE_EXIT"]
            check(code == 1 and "the game exited with 3" in buf.getvalue(), "a crash fails")
            check("ran" in (out / "first.log").read_text(), "the game's output in the log")
        finally:
            rc.SCENES = old_scenes
            rc.run_scene = real_run_scene


def main():
    corpus()
    frames_and_hashes()
    requirements()
    scenes()
    runs()
    print(f"{len(failures)} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
