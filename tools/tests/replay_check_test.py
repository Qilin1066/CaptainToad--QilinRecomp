#!/usr/bin/env python3
"""tools/check/replay_check.py without the game: its script check against the runtime's corpus, frame sets, hash
lines, comparisons, requirements, the scenes file, and whole runs of a fake game that writes hashes as the program
does (TOAD_REPLAY_FRAMES, TOAD_PICTURE_HASHES, TOAD_SAVE_DIR). Exit 0 when every check passes."""
import io
import json
import os
import struct
import sys
import tempfile
import textwrap
import wave
import xml.etree.ElementTree as ET
import zipfile
import zlib
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from threading import Barrier, Event
from unittest.mock import Mock, patch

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
    merged = rc.parse_frames("18446744073709551615,9-11,1-8,5,18446744073709551614,every:17,every:17")
    check(merged(11) and not merged(12) and merged(17) and merged(rc.MAX_FRAME), "merge range boundaries exactly")
    every = rc.parse_frames("every:2,every:1,every:3")
    check(every(1) and not every(0), "every:1 covers other periods without matching frame zero")
    for bad in ("5-2", "every:0", "x", "every:+2", "18446744073709551616", "every:18446744073709551616"):
        try:
            rc.parse_frames(bad)
            check(False, f"refused: {bad}")
        except ValueError:
            check(True, f"refused: {bad}")
    p = rc.parse_hash_line("00000120 picture 0123456789abcdef 1280x720 colors 37")
    check(p and p.frame == 120 and p.hash == "0123456789ABCDEF" and p.size == "1280x720" and p.colors == 37, "a hash line")
    check(rc.parse_hash_line("hash 1 2") is None, "not a hash line")
    check(rc.parse_hash_line("1 picture 0123456789abcdef 8x4 colors none") is None, "invalid colors are reported")
    check(rc.compare_lines([], []) == (False, "no pictures to compare"), "empty comparisons fail")
    a = [line(f, f) for f in range(1, 6)]
    b = a[:3] + [line(4, 99), line(5, 5)]
    check(rc.compare_lines(a, a) == (True, "identical: 5 pictures"), "the same")
    same, text = rc.compare_lines(a, b)
    check(not same and "part at frame 4" in text and "2 lines differ" in text, "they part at frame 4: " + text)
    check(rc.select(a, rc.parse_frames("2,5")) == [a[1], a[4]], "selecting frames")
    same, _ = rc.compare_lines(rc.select(a, rc.parse_frames("1-3")), rc.select(b, rc.parse_frames("1-3")))
    check(same, "the checked frames alone")
    same, text = rc.compare_lines(a[1:], a)
    check(not same and "part at frame 1" in text, "the first missing frame is reported")
    with tempfile.TemporaryDirectory() as tmp:
        hashes = Path(tmp) / "hashes.txt"
        high, low = line(100_000_000, 2), line(9_999_999, 1)
        hashes.write_text(high + "\n" + low + "\n", encoding="utf-8-sig")
        check(rc.read_hashes(hashes) == [low, high], "hashes sort by numerical frame with a UTF-8 BOM")
        hashes.write_text(low.replace("colors 3", "colors 003") + "\n" + high + "\n", encoding="utf-8")
        check(rc.read_hashes(hashes) == [low, high], "ordered logs normalize numeric color counts")
        hashes.write_text(high + "\n" + low + "\n" + low + "\n", encoding="utf-8")
        try:
            rc.read_hashes(hashes)
            check(False, "duplicate frames are refused")
        except ValueError as exc:
            check("line 3: duplicate frame 9999999" in str(exc), "duplicate frames are refused")


def timelines():
    with tempfile.TemporaryDirectory() as tmp:
        script = Path(tmp) / "timing script.txt"
        script.write_text("# comment\n4 A\n2 p2 B\n+0.1s shot early\n+2 end\n13 p8 disconnect\n", encoding="utf-8-sig")
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(["timeline", str(script), "--end-frame", "20", "--json"])
        plan = json.loads(output.getvalue())
        steps = plan["steps"]
        check(code == 1 and plan["end_frame"] == 12 and [s["frame"] for s in steps] == [4, 4, 10, 12, 13]
              and steps[1]["clamped"] and steps[1]["player"] == 2 and steps[-1]["player"] == 8
              and steps[-1]["unreachable"] and "line 6:" in plan["problems"][0],
              "timeline follows absolute clamping, relative times, player numbers and an earlier script end")
        script.write_text("hash:0000000000000001+2 A\n+4 p3 B\nmark:after+1 end\n",
                          encoding="utf-8")
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(["timeline", str(script), "--end-frame", "20", "--json"])
        plan = json.loads(output.getvalue())
        check(code == 0 and plan["conditional_end"] and [s["earliest"] for s in plan["steps"]] == [3, 7, 8]
              and all(s["frame"] is None for s in plan["steps"]),
              "timeline leaves trigger-driven starts unresolved and records their lower bounds")
        script.write_text("0 not-a-button\n", encoding="utf-8")
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(["timeline", str(script), "--json"])
        plan = json.loads(output.getvalue())
        check(code == 1 and not plan["steps"] and "line 1" in plan["problems"][0],
              "timeline preserves line-specific grammar diagnostics")
        config = Path(tmp) / "scenes.json"
        config.write_text(json.dumps({"bounded": {"frames": 20, "script": ["12 end", "13 A"], "check": "14"}}),
                          encoding="utf-8")
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(["lint", "--scenes", str(config), "--strict-schedule", "--json"])
        problems = json.loads(output.getvalue())["problems"]
        check(code == 1 and len(problems) == 2 and "after frame 12" in problems[0] and "extends past" in problems[1],
              "strict scene lint detects commands and picture selectors beyond the effective end")


def screenshot_diffs():
    with tempfile.TemporaryDirectory() as tmp:
        left, right, mask = (Path(tmp) / name for name in ("left.png", "right.png", "diff.png"))

        def write_png(path, width, channels, rows):
            with path.open("wb") as file:
                file.write(b"\x89PNG\r\n\x1a\n")
                rc.write_png_chunk(file, b"IHDR", struct.pack(">IIBBBBB", width, len(rows), 8, 2 if channels == 3 else 6, 0, 0, 0))
                rc.write_png_chunk(file, b"IDAT", zlib.compress(b"".join(rows)))
                rc.write_png_chunk(file, b"IEND", b"")

        plain = bytes([0, 10, 20, 30, 40, 50, 60])
        write_png(left, 2, 3, [plain] * 5)
        write_png(right, 2, 3, [plain, bytes([1, 10, 20, 30, 30, 30, 30]), bytes([2] + [0] * 6),
                                bytes([3, 5, 10, 15, 15, 15, 15]), bytes([4] + [0] * 6)])
        args = ["compare-shots", str(left), str(right), "--json"]
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(args)
        check(code == 0 and json.loads(output.getvalue())["changed_pixels"] == 0,
              "screenshot comparison reconstructs pixels from all five PNG filters")
        right_rows = [bytes([0, 10, 20, 30, 255, 40, 50, 60, 255])] * 5
        right_rows[1] = bytes([0, 10, 20, 30, 250, 40, 50, 60, 255])
        right_rows[3] = bytes([0, 10, 20, 30, 255, 40, 72, 60, 255])
        write_png(right, 2, 4, right_rows)
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(args + ["--diff-image", str(mask)])
        report = json.loads(output.getvalue())
        check(code == 1 and report["changed_pixels"] == 2 and report["changed_percent"] == 20
              and report["bounds"] == {"x": 0, "y": 1, "width": 2, "height": 3},
              "screenshot comparisons measure changes, original-coordinate bounds and percentages")
        check(report["channels"][1] == {"channel": "G", "max": 22, "changed": 1, "mean": 2.2}
              and report["channels"][3]["max"] == 5 and rc.read_screenshot(mask) == (2, 5, 3),
              "screenshot comparison emits per-channel metrics and a valid PNG difference image")
        saved = mask.read_bytes()
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(args + ["--diff-image", str(mask)])
        check(code == 1 and "already exists" in json.loads(output.getvalue())["error"] and mask.read_bytes() == saved,
              "a screenshot difference image cannot replace an existing file")
        for options in (["--ignore-alpha", "--max-changed-pixels", "1"], ["--threshold", "5", "--max-changed-pixels", "1"],
                        ["--crop", "1", "3", "1", "1", "--max-changed-pixels", "1"]):
            with redirect_stdout(io.StringIO()) as output:
                code = rc.main(args + options)
            report = json.loads(output.getvalue())
            check(code == 0 and report["changed_pixels"] == 1, f"screenshot comparison applies {options}")
        write_png(right, 1, 3, [bytes([0, 0, 0, 0])])
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(args)
        check(code == 1 and json.loads(output.getvalue())["problem"] == "screenshots have different dimensions",
              "screenshot comparison reports dimensions before attempting to align images")
        base, trial = Path(tmp) / "base", Path(tmp) / "trial"
        base.mkdir()
        trial.mkdir()
        for name in ("a.png", "b.png"):
            (base / name).write_bytes(left.read_bytes())
            write_png(trial / name, 2, 4, right_rows)
        (base / "missing.png").write_bytes(left.read_bytes())
        (trial / "new.png").write_bytes(left.read_bytes())
        folder_args = ["compare-shots", str(base), str(trial), "--max-changed-pixels", "2", "--json"]
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(folder_args + ["--details", "1"])
        report = json.loads(output.getvalue())
        check(code == 1 and report["compared"] == 2 and report["changed_pixels"] == 4 and report["total_pixels"] == 20
              and report["missing_left"] == ["new.png"] and report["missing_right"] == ["missing.png"]
              and report["details"][0]["name"] == "a.png" and report["omitted"] == 1,
              "folder comparison aggregates matching screenshots and reports files missing on either side")
        for budget, expected in ((3, 1), (4, 0)):
            with redirect_stdout(io.StringIO()) as output:
                code = rc.main(folder_args + ["--shot", "a.png", "--shot", "b.png", "--max-total-changed-pixels", str(budget)])
            check(code == expected and json.loads(output.getvalue())["total_over_budget"] == bool(expected),
                  "selected screenshots share an optional aggregate change budget")
        (trial / "b.png").write_bytes(b"broken")
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(folder_args + ["--details", "1"])
        report = json.loads(output.getvalue())
        check(code == 1 and report["compared"] == 1 and report["details"][0]["name"] == "b.png"
              and "PNG header" in report["details"][0]["problem"],
              "folder comparison retains valid results and prioritizes decode failures in bounded details")
        montage = Path(tmp) / "montage.png"
        write_png(base / "transparent.png", 1, 4, [bytes([0, 255, 0, 0, 128])])
        sheet_args = ["screenshot-sheet", str(base), str(montage), "--tile", "4", "3", "--gap", "1",
                      "--columns", "2", "--background", "000000", "--shot", "transparent.png", "--shot", "a.png", "--json"]
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(sheet_args)
        report = json.loads(output.getvalue())
        check(code == 0 and [report["width"], report["height"]] == [11, 5] and report["images"] == [
            {"file": "transparent.png", "x": 2, "y": 2, "width": 1, "height": 1},
            {"file": "a.png", "x": 7, "y": 1, "width": 1, "height": 3},
        ], "a sheet preserves the chosen order and places aspect-fitted screenshots inside their tiles")
        rows = io.BytesIO()
        check(rc.read_screenshot(montage, rows.write) == (11, 5, 3), "the contact sheet decodes as standard RGB PNG")
        rows.seek(0)
        previous = bytes(33)
        for _ in range(3):
            previous = rc.read_png_row(rows, previous, 3)
        check(previous[6:9] == bytes([128, 0, 0]) and previous[21:24] == bytes([40, 50, 60]),
              "sheet pixels blend source alpha and retain original colors in opaque pixels")
        saved = montage.read_bytes()
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(sheet_args)
        check(code == 1 and montage.read_bytes() == saved, "a sheet never replaces an existing output")
        broken_sheet = Path(tmp) / "broken.png"
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(["screenshot-sheet", str(trial), str(broken_sheet), "--json"])
        check(code == 1 and not broken_sheet.exists() and "b.png" in json.loads(output.getvalue())["error"],
              "the sheet does not publish a partial image when a source fails to decode")
        legacy_index = base / "shots.csv"
        legacy_index.write_text("frame,file,width,height,hash,kind\n"
                                "2,b.png,2,5,0000000000000001,named\n"
                                "3,a.png,2,5,0000000000000002,named\n", encoding="utf-8")
        frames = rc.validate_shot_index(legacy_index, {"a.png": "2x5", "b.png": "2x5"}, [])
        check(frames == ["b.png", "a.png"], "a legacy index without encoded checksums still determines capture order")


def parallel_repeats():
    barrier = Barrier(2, timeout=60)
    finished_second = Event()

    def perform(index, cancelled):
        if index < 2:
            barrier.wait()
            if index == 0:
                if not finished_second.wait(5):
                    raise RuntimeError("the second replay did not run concurrently")
            else:
                finished_second.set()
        return index

    with rc.replay_repeats(5, 2, perform) as repeats:
        check(list(repeats) == list(range(5)), "concurrent repeats overlap and are returned in stable repeat order")

    cancelled = Event()
    child = Mock()
    child.args = ["fake replay"]

    def waiting(timeout):
        cancelled.set()
        raise rc.subprocess.TimeoutExpired(child.args, timeout)

    child.wait.side_effect = waiting
    try:
        rc.wait_for_run(child, 10, cancelled)
        check(False, "a cancelled replay stops waiting")
    except InterruptedError:
        check(child.wait.call_count == 1 and child.wait.call_args.kwargs["timeout"] == 0.1,
              "a concurrent replay observes cancellation without waiting for its full timeout")


def junit_results():
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / "replays.xml"
        scenes = [
            {"name": "first", "status": "failed", "problems": ["A < B & C\x01"], "runs": [{"seconds": 0.5}]},
            {"name": "second", "status": "skipped", "problems": ["waiting on first"], "runs": []},
        ]
        rc.write_replay_junit(str(path), scenes)
        report = ET.parse(path).getroot()
        check(report.get("tests") == "2" and report.get("failures") == "1" and report.get("skipped") == "1"
              and report.get("time") == "0.500000", "JUnit totals include failed and skipped replay cases")
        check(report.find(".//failure").text == "A < B & C\uFFFD" and report.find(".//skipped").text == "waiting on first",
              "JUnit preserves report diagnostics as valid XML text")


def replay_log_diagnostics():
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / "run.log"
        path.write_bytes(b"the run ends at frame 99\n"
                         b"frame 1: waiting 10 s for its picture\n"
                         b"frame 1: waiting 50 s for its picture\n"
                         b"frames 5 to 7 shown without their pictures taken (attach_display: lockstep)\n"
                         b"frame 8: no picture to read back\n"
                         b"frame 9: screenshot byte limit reached\n"
                         b"FATAL: test error\n" + b"x" * 9000 + b"FATAL: within a long line\n"
                         b"frame 12: the end (2 script lines never started)\n"
                         b"stub report: 4 names reached a stub\n"
                         b"stub service         11 First\nstub service         19 Second\nstub svc              4 Third\n")
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(["log", str(path), "--details", "2", "--require-complete", "--json"])
        report = json.loads(output.getvalue())
        check(code == 1 and report["end_frame"] == 12 and report["pending_script_lines"] == 2
              and report["picture_waits"] == 2 and report["longest_wait_seconds"] == 50
              and report["skipped_pictures"] == 3 and report["long_lines"] == 1 and report["fatal_count"] == 1,
              "log inspection identifies completed frames, waiting captures, skipped pictures and failure counts")
        check(len(report["issue_events"]) == 2 and report["omitted_events"] == 4
              and report["stubs"]["calls"] == 34 and not report["stubs"]["complete"]
              and [item["name"] for item in report["stubs"]["top"]] == ["Second", "First"],
              "log details are bounded and stub summaries identify incomplete reports and the busiest entries")
        path.write_text("the run ends at frame 99\nframe 12: the end\n", encoding="utf-8")
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(["log", str(path), "--require-complete", "--json"])
        check(code == 0 and json.loads(output.getvalue())["complete"], "an early runtime completion marker can be valid")


def report_differences():
    with tempfile.TemporaryDirectory() as root:
        left, right = Path(root) / "old", Path(root) / "new"
        left.mkdir()
        right.mkdir()

        def scene(name, status, durations):
            runs = []
            for index, elapsed in enumerate(durations, 1):
                stem = f"{name}.run{index}" if len(durations) > 1 else name
                artifacts = {kind: {"name": f"{stem}.{extension}"} for kind, extension in (("hashes", "txt"), ("log", "log"))}
                runs.append({"exit_code": 0, "seconds": elapsed, "artifacts": artifacts})
            return {"name": name, "status": status, "problems": [], "runs": runs}

        a = [scene("stable", "passed", [1.0, 2.0, 7.0]), scene("lost", "passed", [5]), scene("broken", "passed", [1])]
        b = [scene("stable", "passed", [3.0, 4.0]), scene("broken", "failed", []), scene("added", "passed", [1])]
        for root, scenes in ((left, a), (right, b)):
            (root / rc.RUN_REPORT).write_text(json.dumps({"format": 1, "scenes": scenes}), encoding="utf-8")
        args = ["compare-reports", str(left), str(right), "--json"]
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(args + ["--max-slower-percent", "20", "--require-same-repeats"])
        results = {item["name"]: item for item in json.loads(output.getvalue())["scenes"]}
        check(code == 1 and results["stable"]["wall_seconds"]["percent"] == 75
              and results["stable"]["repeat_counts"] == {"left": 3, "right": 2} and len(results["stable"]["problems"]) == 2,
              "replay report comparison checks median wall duration and repeat coverage")
        check(results["lost"]["after"] is None and results["broken"]["problems"] and not results["added"]["problems"],
              "replay report comparison distinguishes removed, regressed and newly passing scenes")
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(args + ["--only", "added,stable"])
        check(code == 0 and len(json.loads(output.getvalue())["scenes"]) == 2, "replay comparison can select named scenes")


def isolated_profiles():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        original, copy = root / "profile", root / "isolated"
        (original / "save").mkdir(parents=True)
        (original / "save" / "game.dat").write_bytes(b"abcd")
        (original / "save" / "old.log").write_bytes(b"skip")
        (original / "save.new").mkdir()
        (original / "save.new" / "game.dat").write_bytes(b"new")
        (original / "captaintoad.ini").write_bytes(b"# settings\n")
        (original / "screenshot.png").write_bytes(b"excluded")
        plan = rc.profile_stats(original, True)
        check(plan["files"] == 3 and plan["folders"] == 2 and plan["bytes"] == 18,
              "a minimal profile plan measures committed, pending and settings files")
        try:
            rc.copy_replay_profile(original, copy, True, 17)
            check(False, "a starting profile budget rejects oversized inputs")
        except ValueError:
            check(not copy.exists(), "the starting profile budget fails before creating the copy")
        rc.copy_replay_profile(original, copy, True, 18)
        check((copy / "save" / "game.dat").read_bytes() == b"abcd" and (copy / "save.new" / "game.dat").read_bytes() == b"new"
              and not (copy / "screenshot.png").exists() and not (copy / "save" / "old.log").exists(),
              "a minimal replay copies only required profile state at the exact byte budget")
        try:
            (original / "save" / "redirect").symlink_to(root, target_is_directory=True)
        except OSError:
            return
        try:
            rc.profile_stats(original, True)
            check(False, "redirected entries cannot enter a guarded profile copy")
        except ValueError as exc:
            check("redirected" in str(exc), "the copy plan reports a redirected profile entry")


def portable_bundles():
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        source = root / "source"
        source.mkdir()
        scenes = []
        for scene in ("first", "second"):
            (source / f"{scene}.txt").write_text("00000001 picture 0123456789ABCDEF 8x4 colors 4\n", encoding="utf-8")
            (source / f"{scene}.log").write_text("frame 1: the end", encoding="utf-8")
            scenes.append({"name": scene, "status": "passed", "problems": [],
                           "runs": [{"exit_code": 0, "artifacts": {
                               "hashes": {"name": f"{scene}.txt"}, "log": {"name": f"{scene}.log", "bytes": (source / f"{scene}.log").stat().st_size},
                           }}]})
        (source / "first.save").mkdir()
        (source / "first.save" / "excluded.txt").touch()
        (source / rc.RUN_REPORT).write_text(json.dumps({"format": 1, "scenes": scenes}), encoding="utf-8")
        target = root / "out.zip"
        args = ["bundle", str(source), str(target), "--only", "first", "--json"]
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(args + ["--dry-run"])
        plan = json.loads(output.getvalue())
        check(code == 0 and not plan["published"] and not target.exists()
              and plan["members"] == [rc.RUN_REPORT, "first.log", "first.txt"], "bundle dry runs list only selected report artifacts")
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(args + ["--max-bytes", str(plan["uncompressed_bytes"] - 1)])
        check(code == 1 and not target.exists() and "uncompressed bytes" in json.loads(output.getvalue())["error"],
              "a replay bundle honors its uncompressed size budget")
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(args + ["--max-bytes", str(plan["uncompressed_bytes"])])
        check(code == 0 and target.exists(), "the exact uncompressed size fits the bundle budget")
        second = root / "second.zip"
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main([*args[:2], str(second), *args[3:]])
        check(code == 0 and target.read_bytes() == second.read_bytes(), "bundles of identical input are byte-for-byte repeatable")
        unpacked = root / "unpacked"
        with zipfile.ZipFile(target) as archive:
            archive.extractall(unpacked)
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(["inspect", str(unpacked), "--verify", "--json"])
        check(code == 0 and json.loads(output.getvalue())["scene_counts"]["passed"] == 1,
              "selected reports and artifacts can be verified after unpacking")
        saved = target.read_bytes()
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(args)
        check(code == 1 and target.read_bytes() == saved, "bundling preserves an existing ZIP destination")
        inspect = ["inspect-bundle", str(target), "--json"]
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(inspect + ["--verify", "--require-passed"])
        inspected = json.loads(output.getvalue())
        check(code == 0 and inspected["verified"] and inspected["scenes"] == [{"name": "first", "status": "passed"}]
              and inspected["uncompressed_bytes"] == plan["uncompressed_bytes"] and inspected["compressed_bytes"] > 0,
              "a bundle can be summarized and verified without unpacking it into the working directory")
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(inspect + ["--max-bytes", str(plan["uncompressed_bytes"] - 1)])
        check(code == 1 and "beyond" in json.loads(output.getvalue())["error"], "archive inspection enforces the uncompressed byte budget")
        with zipfile.ZipFile(target) as archive:
            members = {key: archive.read(key) for key in archive.namelist()}
        for title, contents, expected in (
            ("absent", {key: data for key, data in members.items() if key != "first.log"}, "missing archive member"),
            ("unexpected", {**members, "extra.txt": b"unexpected"}, "unexpected archive member"),
            ("extra-case", {**members, "FIRST.LOG": b"alternate spelling"}, "ambiguous archive member"),
            ("wrong-size", {**members, "first.log": b"too short"}, "size disagrees"),
        ):
            altered = root / f"{title}.zip"
            with zipfile.ZipFile(altered, "w") as output:
                for name, data in contents.items():
                    output.writestr(name, data)
            with redirect_stdout(io.StringIO()) as output:
                code = rc.main(["inspect-bundle", str(altered), "--json"])
            check(code == 1 and expected in json.loads(output.getvalue())["error"], f"bundle inspection identifies {title}")
        failed_report = json.loads(members[rc.RUN_REPORT])
        failed_report["scenes"][0]["status"] = "failed"
        members[rc.RUN_REPORT] = json.dumps(failed_report).encode("utf-8")
        archive_path = root / "failed.zip"
        with zipfile.ZipFile(archive_path, "w") as output:
            for name, data in members.items():
                output.writestr(name, data)
        for options, expected in (([], 0), (["--require-passed"], 1)):
            with redirect_stdout(io.StringIO()) as output:
                code = rc.main(["inspect-bundle", str(archive_path), "--json", *options])
            result = json.loads(output.getvalue())
            check(code == expected and result["scenes"][0]["status"] == "failed",
                  "archive integrity and scene outcomes are both available to the caller")


def run_plans():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        config = root / "scenes.json"
        config.write_text(json.dumps({
            "root": {"frames": 2400, "script": ["100 shot root"]},
            "middle": {"frames": 15, "after": "root", "timeout": 6},
            "chosen": {"frames": 25, "after": "middle", "script": ["17 end"]},
            "other": {"frames": 10},
        }), encoding="utf-8")
        out = root / "unused output"
        plan_args = ["run", "--scenes", str(config), "--game", sys.executable, "--game-dir", str(root), "--out",
                     str(out), "--only", "chosen", "--times", "2", "--dry-run", "--json"]
        with patch.object(rc, "run_scene") as launch, redirect_stdout(io.StringIO()) as output:
            code = rc.main(plan_args + ["--with-dependencies"])
        plan = json.loads(output.getvalue())
        entries = plan["scenes"]
        check(code == 0 and [entry["name"] for entry in entries] == ["root", "middle", "chosen"]
              and [entry["requested"] for entry in entries] == [False, False, True]
              and [entry["source_kind"] for entry in entries] == ["empty", "current_run", "current_run"]
              and not out.exists() and not launch.called, "dry-run expands transitive prerequisites without touching the output")
        check(entries[0]["timeout_seconds"] == 240 and entries[1]["timeout_seconds"] == 6
              and entries[-1]["latest_frame"] == 17 and plan["repeats"] == 2,
              "run plans use the actual timeout rules and earliest fixed script end")
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(plan_args)
        plan = json.loads(output.getvalue())
        check(code == 1 and "missing prerequisite" in plan["problems"][0] and not out.exists(),
              "dry-run detects when a reused dependency is missing")
        (out / "middle.save").mkdir(parents=True)
        baseline = root / "baseline"
        baseline.mkdir()
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(plan_args + ["--expected", str(baseline), "--timeout", "9"])
        plan = json.loads(output.getvalue())
        check(code == 1 and plan["scenes"][0]["source_kind"] == "existing_output"
              and plan["scenes"][0]["timeout_seconds"] == 9 and "chosen.txt" in plan["problems"][0],
              "dry-run reports the reused save and identifies missing expected files")
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(["list", "--scenes", str(config), "--only", "chosen", "--with-dependencies", "--json"])
        check(code == 0 and [entry["name"] for entry in json.loads(output.getvalue())["scenes"]]
              == ["root", "middle", "chosen"], "scene lists can show the dependency-expanded execution order")


def compare_json():
    with tempfile.TemporaryDirectory() as tmp:
        a, b = Path(tmp) / "left", Path(tmp) / "right"
        a.mkdir()
        b.mkdir()
        (a / "intro.txt").write_text(line(1, 1) + "\n" + line(2, 2), encoding="utf-8")
        (b / "intro.txt").write_text(line(1, 1) + "\n" + line(2, 3), encoding="utf-8")
        (a / "missing.txt").write_text(line(1, 1), encoding="utf-8")
        output = io.StringIO()
        with redirect_stdout(output):
            code = rc.main(["compare", str(a), str(b), "--json"])
        report = json.loads(output.getvalue())
        by_name = {item["name"]: item for item in report["comparisons"]}
        check(code == 1 and not report["equal"] and by_name["missing"]["missing"] == "right",
              "a JSON comparison identifies scenes missing on either side")
        check(by_name["intro"]["first_different_frame"] == 2 and by_name["intro"]["different_lines"] == 2,
              "a JSON comparison keeps the mismatch numbers as integers")
        output = io.StringIO()
        with redirect_stdout(output):
            code = rc.main(["compare", str(a / "intro.txt"), str(b), "--json", "--frames", "1"])
        report = json.loads(output.getvalue())
        check(code == 0 and report["equal"] and report["comparisons"][0]["left_frames"] == 1,
              "JSON comparisons keep frame filters and exit codes")
        output = io.StringIO()
        with redirect_stdout(output):
            code = rc.main(["compare", str(a), str(b), "--json", "--frames", "4-1"])
        check(code == 1 and "bad range" in json.loads(output.getvalue())["error"],
              "invalid frame filters are reported as JSON in machine-readable mode")
        left, right = a / "detail.txt", b / "detail.txt"
        left.write_text("\n".join([line(1, 1), line(2, 2), line(4, 4), line(5, 5), line(9, 9)]), encoding="utf-8")
        right.write_text("\n".join([line(1, 1), line(3, 3), line(4, 44),
                                   line(5, 5, 8).replace("8x4", "16x9"), line(9, 9).split(" colors")[0]]),
                         encoding="utf-8")
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(["compare", str(left), str(right), "--details", "3", "--json"])
        compared = json.loads(output.getvalue())["comparisons"][0]
        check(code == 1 and compared["matching_frames"] == 1 and compared["changed_frames"] == 3
              and compared["missing_from_left"] == 1 and compared["missing_from_right"] == 1,
              "picture diffs count matches, changed frames and gaps on each side")
        check([compared[key] for key in ("hash_changes", "size_changes", "color_count_changes")] == [1, 1, 2],
              "picture diffs identify hash, size and color-count changes including unavailable metadata")
        records = compared["differences"]
        check([record["frame"] for record in records] == [2, 3, 4]
              and records[0]["right"] is None and records[1]["left"] is None
              and records[2]["right"]["hash"] == "000000000000002C",
              "limited details include the first changed frames in numeric order")
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(["compare", str(left), str(right), "--details", "1"])
        check(code == 1 and "(missing)" in output.getvalue() and "frame 3:" not in output.getvalue(),
              "text comparison details include the requested number of frames")


def line(frame, h, colors=3):
    return f"{frame:08d} picture {h:016X} 8x4 colors {colors}"


def requirements():
    lines = [line(f, f, 1 if f == 2 else 3) for f in range(1, 11)]
    check(rc.check_requirements(lines, {"frames": 10, "varied": [3], "changes": True}) == [], "a run that's all there")
    p = rc.check_requirements(lines, {"frames": 11, "varied": [2, 12]})
    check(p == ["10 frames shown, 11 wanted", "frame 2's picture is one colour", "no picture at frame 12"], "what it lacks")
    check(rc.check_requirements([lines[-1]], {"frames": 10}) == ["1 frame shown, 10 wanted"],
          "reaching the last frame does not count uncaptured pictures")
    still = [line(f, 7) for f in range(1, 4)]
    check(rc.check_requirements(still, {"changes": True}) == ["every picture is the same"], "a still screen")


def timing_reports():
    with tempfile.TemporaryDirectory() as tmp:
        baseline, candidate = Path(tmp) / "baseline.csv", Path(tmp) / "candidate.csv"
        baseline.write_text("frame,wall_ms,game_ms,gpu_ms,submits,syncs\n1,0,0,2,20,12\n2,5,12,3,2,0\n3,8,14,4,4,1\n",
                            encoding="utf-8")
        candidate.write_text("frame,wall_ms,game_ms,gpu_ms,submits\n1,0,0,1,21\n2,6,11,2,3\n3,11,10,3,5\n",
                             encoding="utf-8")
        with redirect_stdout(io.StringIO()) as report:
            code = rc.main(["timing", str(baseline), "--frames", "2-3", "--json"])
        summary = json.loads(report.getvalue())["captures"][0]
        check(code == 0 and summary["metrics"]["wall_ms"]["p95"] == 8 and summary["first_frame"] == 2,
              "a saved timing CSV can be summarized without launching a game")
        check(summary["counts"] == {"submits": {"mean": 3, "total": 6, "max": 4},
                                    "syncs": {"mean": 0.5, "total": 1, "max": 1}},
              "timing counters summarize the selected frames and keep zero-count frames")
        check(summary["metrics"]["frame_time_change_ms"] == {"samples": 1, "mean": 3, "max": 3, "p50": 3, "p95": 3, "p99": 3},
              "timing reports measure changes between successive selected frame intervals")
        args = ["timing", str(baseline), str(candidate), "--json", "--max-p95-regression-ms"]
        for budget, status in (("3", 0), ("2", 1)):
            with redirect_stdout(io.StringIO()) as report:
                code = rc.main(args + [budget])
            result = json.loads(report.getvalue())
            check(code == status and result["changes_ms"]["wall_ms"]["p95"] == 3 and
                  result["changes_ms"]["gpu_ms"]["p95"] == -1, f"a timing comparison checks the {budget} ms budget")
        check(result["same_frames"] and result["count_changes"]["submits"] == {"mean": 1, "max": 1, "total": 3},
              "saved timing comparisons report command count changes separately from milliseconds")
        args_custom = ["timing", str(baseline), str(candidate), "--json"]
        with redirect_stdout(io.StringIO()) as report:
            code = rc.main(args_custom + ["--limit-ms", "wall_ms.max=11", "--limit-ms", "gpu_ms.p99=3",
                                          "--regression-ms", "wall_ms.mean=2",
                                          "--regression-ms", "frame_time_change_ms.max=2",
                                          "--regression-count", "submits.total=3"])
        check(code == 0 and json.loads(report.getvalue())["passed"],
              "absolute and comparative budgets support multiple measurements and accept exact limits")
        with redirect_stdout(io.StringIO()) as report:
            code = rc.main(args_custom + ["--limit-ms", "wall_ms.max=10",
                                          "--regression-ms", "wall_ms.mean=1",
                                          "--regression-count", "submits.total=2",
                                          "--regression-count", "syncs.max=0"])
        problems = json.loads(report.getvalue())["problems"]
        check(code == 1 and len(problems) == 4 and "wall_ms.max" in problems[0]
              and "wall_ms.mean" in problems[1] and "submits.total" in problems[2]
              and "need syncs" in problems[3],
              "budget failures identify each exceeded or unavailable measurement")
        with redirect_stdout(io.StringIO()) as report:
            code = rc.main(["timing", str(baseline), "--json", "--limit-ms", "wall_ms.max=8"])
        check(code == 0 and json.loads(report.getvalue())["passed"],
              "absolute timing budgets work without a baseline")
        for options in (["--limit-ms", "wall_ms.max=NaN"], ["--limit-ms", "submits.max=4"],
                        ["--regression-ms", "wall_ms.p95=3"]):
            with redirect_stdout(io.StringIO()) as report:
                code = rc.main(["timing", str(baseline), "--json"] + options)
            check(code == 1 and "error" in json.loads(report.getvalue()),
                  f"invalid timing budget is rejected: {options}")
        candidate.write_text('frame,wall_ms,gpu_ms\n1,"unexpected,3\n', encoding="utf-8")
        with redirect_stdout(io.StringIO()) as report:
            code = rc.main(args + ["3"])
        check(code == 1 and str(candidate) in json.loads(report.getvalue())["error"], "timing errors identify the faulty capture")
        for row in ("1,2,3", "1,2,3,-1", "1,2,3,2.5", "0_1,2,3,1"):
            candidate.write_text(f"frame,wall_ms,gpu_ms,submits\n{row}\n", encoding="utf-8")
            with redirect_stdout(io.StringIO()) as report:
                code = rc.main(["timing", str(candidate), "--json"])
            check(code == 1 and "row 2" in json.loads(report.getvalue())["error"],
                  f"timing rejects malformed frame or counter row {row}")
        candidate.write_text("frame,wall_ms,gpu_ms\n1,6,3\n2,8,3\n3,0,3\n4,14,3\n6,20,3\n7,25,3\n", encoding="utf-8")
        measured = rc.timing_summary(candidate, candidate, rc.parse_frames("1-4,7"))
        check(measured["metrics"]["frame_time_change_ms"]["samples"] == 1
              and measured["metrics"]["frame_time_change_ms"]["max"] == 2,
              "frame-to-frame timing omits pauses, missing frames and gaps in the selector")
        baseline.write_text("frame,wall_ms,gpu_ms\n1,4,3\n2,6,3\n4,7,3\n", encoding="utf-8")
        candidate.write_text("frame,wall_ms,gpu_ms\n1,4,3\n3,6,3\n4,7,3\n", encoding="utf-8")
        args = ["timing", str(baseline), str(candidate), "--json", "--max-p95-regression-ms", "0"]
        with redirect_stdout(io.StringIO()) as report:
            code = rc.main(args)
        result = json.loads(report.getvalue())
        check(code == 1 and not result["same_frames"] and "coverage differs" in result["problems"][0],
              "a timing budget checks exact frame coverage even when frame counts and endpoints agree")
        with redirect_stdout(io.StringIO()) as report:
            code = rc.main(args + ["--frames", "1,4"])
        result = json.loads(report.getvalue())
        check(code == 0 and result["same_frames"] and result["captures"][0]["frame_ranges"] == [[1, 1], [4, 4]],
              "a timing budget can compare the same nonconsecutive selected frames")
        baseline.write_text("frame,wall_ms,gpu_ms\n1,5,0\n2,6,3\n3,9,3\n4,12,4\n", encoding="utf-8")
        candidate.write_text("frame,wall_ms,gpu_ms\n1,7,4\n2,6,3\n3,11,3\n4,11,4\n", encoding="utf-8")
        paired = ["timing", str(baseline), str(candidate), "--frame-metric", "wall_ms", "--frame-details", "1", "--json"]
        with redirect_stdout(io.StringIO()) as report:
            code = rc.main(paired + ["--frame-regression-ms", "wall_ms=2"])
        info = json.loads(report.getvalue())
        pairing = info["frame_comparisons"]["wall_ms"]
        check(code == 0 and pairing["matched"] == 4 and pairing["mean_delta_ms"] == .75
              and pairing["largest_increases"] == [{"frame": 1, "baseline_ms": 5, "candidate_ms": 7, "delta_ms": 2}],
              "individual frame comparisons pair exact frame numbers and break ties chronologically")
        check(info["captures"][1]["slowest_frames"]["wall_ms"] == [{"frame": 3, "ms": 11}],
              "the slow frame summary respects its detail limit and keeps the first equal worst time")
        with redirect_stdout(io.StringIO()) as report:
            code = rc.main(paired + ["--frame-regression-ms", "wall_ms=1", "--frame-regression-ms", "gpu_ms=0"])
        info = json.loads(report.getvalue())
        check(code == 1 and "at frame 1" in info["problems"][0] and "different frames" in info["problems"][1]
              and info["frame_comparisons"]["gpu_ms"]["missing_from_baseline"] == 1,
              "frame budgets report spikes and distinguish unavailable timing samples from zero")


def audio_reports():
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "levels.wav"
        for channels in (2, 6):
            with wave.open(str(path), "wb") as wav:
                wav.setparams((channels, 2, 48000, 0, "NONE", ""))
                frames = struct.pack("<" + "h" * channels, -32768, *([0] * (channels - 1)))
                frames += struct.pack("<" + "h" * channels, 32767, *([30] * (channels - 1)))
                wav.writeframes(frames)
            with redirect_stdout(io.StringIO()) as report:
                code = rc.main(["audio", str(path), "--require-signal", "--json"])
            info = json.loads(report.getvalue())
            levels = info["audio"]["levels"]
            check(code == 0 and not info["silent"] and info["duration_seconds"] == 2 / 48000
                  and len(levels) == channels and levels[0] == {"peak": 32768, "nonzero_samples": 2, "rail_samples": 2}
                  and levels[-1] == {"peak": 30, "nonzero_samples": 1, "rail_samples": 0},
                  f"an audio report describes levels independently across {channels} channels")
            stats = info["audio"]["signal"]
            check(stats[0]["mean_sample"] == -0.5 and 32767 < stats[0]["rms_sample"] < 32768
                  and stats[-1]["first_active_frame"] == 2 and stats[-1]["last_active_frame"] == 2
                  and stats[-1]["leading_silent_frames"] == 1 and stats[-1]["trailing_silent_frames"] == 0,
                  f"the report measures activity, average and RMS on {channels} channels")
            with redirect_stdout(io.StringIO()) as report:
                code = rc.main(["audio", str(path), "--signal-floor", "31", "--min-active-channels", "2", "--json"])
            activity = json.loads(report.getvalue())
            check(code == 1 and activity["active_channels"] == 1 and activity["audio"]["signal"][-1]["active_frames"] == 0
                  and "1 active channels" in activity["problem"], "quiet channels can be below the configured signal floor")
        for payload, problem in ((bytes(8), "only silence"), (b"\x01" + bytes(6), "partial audio frame")):
            with wave.open(str(path), "wb") as wav:
                wav.setparams((2, 2, 48000, 0, "NONE", ""))
                wav.writeframes(payload)
            with redirect_stdout(io.StringIO()) as report:
                code = rc.main(["audio", str(path), "--require-signal", "--json"])
            info = json.loads(report.getvalue())
            check(code == 1 and problem in (info.get("error") or info["problem"]), f"audio reports {problem}")
        with wave.open(str(path), "wb") as wav:
            wav.setparams((2, 2, 48000, 0, "NONE", ""))
            wav.writeframes(struct.pack("<10h", -32768, 0, 0, 0, 5, 0, 0, 30, 32767, 0))
        with redirect_stdout(io.StringIO()) as report:
            code = rc.main(["audio", str(path), "--signal-floor", "10", "--max-gap-frames", "2",
                            "--max-rail-samples", "1", "--json"])
        info = json.loads(report.getvalue())
        check(code == 1 and len(info["problems"]) == 2 and info["audio"]["signal"][0]["interior_gaps"] == 1
              and info["audio"]["signal"][0]["longest_interior_silent_frames"] == 3
              and info["audio"]["signal"][1]["longest_interior_silent_frames"] == 0,
              "audio budgets distinguish between interior dropouts, leading silence and rail samples")


def aligned_audio():
    with tempfile.TemporaryDirectory() as root:
        left, right = Path(root) / "a.wav", Path(root) / "b.wav"
        for path, frames in ((left, [10, 11, 20, 21, 30, 31, 40, 41]),
                             (right, [0, 0, 10, 11, 20, 70, 38, 33, 40, 41, 0, 0])):
            with wave.open(str(path), "wb") as wav:
                wav.setparams((2, 2, 48000, 0, "NONE", ""))
                wav.writeframes(struct.pack("<" + "h" * len(frames), *frames))
        args = ["compare", str(left), str(right), "--audio", "--json", "--audio-window", "1", "2", "4"]
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(args + ["--details", "1"])
        report, = json.loads(output.getvalue())["comparisons"]
        check(code == 1 and report["audio_window"] == {"left_start": 1, "right_start": 2, "frames": 4}
              and report["first_different_audio_frame"] == 2 and report["first_different_right_audio_frame"] == 3
              and report["changed_frames"] == 2 and report["changed_samples"] == 3 and report["peak_delta"] == 49
              and report["omitted_audio_differences"] == 1 and report["audio_differences"][0]["right_frame"] == 3,
              "aligned audio reports frame positions, channel differences, total changes and bounded details")
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main(args + ["--audio-tolerance", "8", "--max-audio-changes", "1"])
        report, = json.loads(output.getvalue())["comparisons"]
        check(code == 0 and report["changed_frames"] == 1 and report["unmatched_frames"] == 0,
              "aligned audio applies PCM16 tolerance before the changed-frame budget")
        with redirect_stdout(io.StringIO()) as output:
            code = rc.main([*args[:-1], "5"])
        report, = json.loads(output.getvalue())["comparisons"]
        check(code == 1 and "does not fit" in report["message"], "aligned audio cannot silently clip a window at the end of a file")


def bless_reports():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        original = root / "out"
        original.mkdir()
        baseline = root / "expected"
        config = root / "scenes.json"
        config.write_text(json.dumps({"first": {"frames": 9, "check": "every:3", "require": {"varied": [6]}}}),
                          encoding="utf-8")
        file = original / "first.txt"
        hashes = [f"{frame:08d} picture {frame:016X} 32x32 colors 2" for frame in (3, 6, 9)]
        file.write_text("\n".join(hashes) + "\n", encoding="utf-8")
        args = ["bless", str(original), str(baseline), "--scenes", str(config), "--json"]
        with redirect_stdout(io.StringIO()) as report:
            code = rc.main(args + ["--dry-run"])
        preview = json.loads(report.getvalue())
        check(code == 0 and preview["dry_run"] and not preview["published"] and preview["scenes"][0]["hashes"] == 3
              and not baseline.exists(), "a baseline preview validates the plan without creating the destination")
        with redirect_stdout(io.StringIO()) as report:
            code = rc.main(args)
        old_baseline = (baseline / "first.txt").read_bytes()
        check(code == 0 and json.loads(report.getvalue())["published"], "baseline approval reports publication")
        csv_path = original / "first.timing.csv"
        csv_bytes = b"frame,wall_ms,gpu_ms\n3,12,3\n6,12,3\n9,12,3\n"
        csv_path.write_bytes(csv_bytes)
        with redirect_stdout(io.StringIO()) as report:
            code = rc.main(args + ["--timing", "--dry-run"])
        approved_timing = baseline / csv_path.name
        check(code == 0 and json.loads(report.getvalue())["scenes"][0]["timing_file"] == str(approved_timing)
              and not approved_timing.exists(), "timing approval previews the CSV destination without writing")
        with redirect_stdout(io.StringIO()) as report:
            code = rc.main(args + ["--timing"])
        check(code == 0 and approved_timing.read_bytes() == csv_bytes, "approval publishes the original timing CSV")
        csv_path.write_bytes(b"frame,wall_ms,gpu_ms\n3,12,3\n9,12,3\n")
        with redirect_stdout(io.StringIO()) as report:
            code = rc.main(args + ["--timing"])
        check(code == 1 and "missing presented frame 6" in json.loads(report.getvalue())["problems"][0]
              and approved_timing.read_bytes() == csv_bytes and (baseline / "first.txt").read_bytes() == old_baseline,
              "incomplete timing cannot replace either of the approved files")
        approved_timing.unlink()
        os.link(csv_path, approved_timing)
        with redirect_stdout(io.StringIO()) as report:
            code = rc.main(args + ["--timing"])
        check(code == 1 and "expected timing file aliases the run output" in json.loads(report.getvalue())["problems"][0],
              "approval rejects a timing destination hard-linked to its source")
        file.write_text("\n".join(hashes[::2]) + "\n", encoding="utf-8")
        with redirect_stdout(io.StringIO()) as report:
            code = rc.main(args)
        invalid = json.loads(report.getvalue())
        check(code == 1 and not invalid["published"] and "no hash for checked frame 6" in invalid["problems"][0]
              and (baseline / "first.txt").read_bytes() == old_baseline,
              "a partial periodic selection cannot replace the previous baseline")
        file.write_text("\n".join(line.replace("colors 2", "colors 1") for line in hashes) + "\n", encoding="utf-8")
        with redirect_stdout(io.StringIO()) as report:
            code = rc.main(args)
        check(code == 1 and "frame 6's picture is one colour" in json.loads(report.getvalue())["problems"][0],
              "baseline approval checks picture requirements against the capture")
        large = rc.parse_frames("3-18446744073709551615")
        check(rc.missing_selected_frame(hashes[:1], large, rc.MAX_FRAME) == 4 and large.at_or_after(rc.MAX_FRAME + 1) is None,
              "finding a missing selected frame does not expand a large range")


def scenes():
    real = rc.load_scenes()
    check(rc.lint_scenes(real) == [], "the scenes file")
    for m in ("boot_first_frame", "title_screen", "file_select", "first_level_start"):
        check(m in real, f"a scene for {m}")
    bad = {"a": {"frames": 0, "script": ["1 Q"], "check": "3-1", "bogus": 1}, "b": {"frames": 5, "after": "c"}}
    problems = rc.lint_scenes(bad)
    check(len(problems) == 5, "a bad scenes file's problems: " + "; ".join(problems))
    invalid = {
        "bad/name": {"frames": True, "script": [7], "timeout": float("inf"), "after": [],
                     "require": {"varied": "10", "changes": "false"}, "env": {"toad_save_dir": "x"}},
        "scalar": 3,
    }
    problems = rc.lint_scenes(invalid)
    check(len(problems) == 9, "malformed fields and reserved output paths are rejected")
    problems = rc.lint_scenes({"intro": {"frames": 1}, "Intro": {"frames": 1}})
    check(len(problems) == 1 and "same output name" in problems[0], "case-insensitive output collisions are reported")
    check("reserved for a Windows device" in rc.lint_scenes({"NUL": {"frames": 1}})[0],
          "device names cannot become output file names")
    simulated_process = Mock()
    simulated_process.wait.return_value = 0
    check(rc.wait_for_run(simulated_process, 10**100) == 0 and
          simulated_process.wait.call_args.kwargs["timeout"] <= 30,
          "a large timeout never exceeds the platform wait interval")
    with tempfile.TemporaryDirectory() as tmp:
        config = Path(tmp) / "scenes.json"
        config.write_text('{"intro":{"frames":1}}', encoding="utf-8-sig")
        check(rc.load_scenes(config) == {"intro": {"frames": 1}}, "a scenes file with a UTF-8 BOM loads")
        config.write_text('{"intro":{"frames":1,"frames":10}}', encoding="utf-8")
        try:
            rc.load_scenes(config)
            check(False, "duplicate JSON keys are reported")
        except ValueError as exc:
            check("duplicate scenes file key 'frames'" in str(exc), "duplicate JSON keys are reported")
        config.write_text(json.dumps({
            "base": {"frames": 10},
            "extra": {"frames": 15, "after": "base", "milestone": "Entry"},
        }), encoding="utf-8")
        with redirect_stdout(io.StringIO()) as report:
            code = rc.main(["list", "--scenes", str(config), "--only", "extra", "--json"])
        check(code == 0 and json.loads(report.getvalue()) == {
            "scenes": [{"name": "extra", "frames": 15, "milestone": "Entry", "after": "base"}],
        }, "JSON lists the requested scene and its dependency from the chosen config")
        config.write_text(json.dumps({"extra": {"frames": 15, "require": {"frames": 16, "varied": [1, 17]}}}),
                          encoding="utf-8")
        with redirect_stdout(io.StringIO()) as report:
            code = rc.main(["lint", "--scenes", str(config), "--json"])
        result = json.loads(report.getvalue())
        check(code == 1 and not result["passed"] and result["scene_count"] == 1 and
              "end frame" in result["problems"][0] and "17" in result["problems"][1],
              "JSON lint reports picture requirements beyond the configured end")
        check(rc.lint_scenes({}) == ["the scenes file contains no scenes"], "an empty replay suite is refused")
    impossible = rc.lint_scenes({
        "before": {"frames": 30, "check": "0,2"},
        "past": {"frames": 30, "check": "1-31"},
        "never": {"frames": 30, "check": "every:31"},
    })
    check(len(impossible) == 3 and "frame 0" in impossible[0] and "past the scene" in impossible[1]
          and "selects no pictures" in impossible[2], "scene lint identifies unreachable picture frame selectors")
    env = rc.scene_env({"frames": 9, "env": {"TOAD_LANGUAGE": "fr"}}, Path("s"), Path("x.txt"), Path("h"), Path("p"))
    check(env["TOAD_REPLAY"] == "x.txt" and env["TOAD_REPLAY_FRAMES"] == "9" and env["TOAD_HEADLESS"] == "1" and
          env["TOAD_SHOTS"] == "p" and env["TOAD_LANGUAGE"] == "fr" and env["TOAD_SAVE_DIR"] == "s", "a scene's environment")


FAKE = textwrap.dedent("""\
    # A stand-in for captaintoad: a picture a frame, hashed as the program hashes them, in no particular order.
    import os, struct, sys, wave, zlib
    from pathlib import Path
    n = int(os.environ["TOAD_REPLAY_FRAMES"])
    save = Path(os.environ["TOAD_SAVE_DIR"])
    runs = int((save / "runs").read_text()) if (save / "runs").exists() else 0
    (save / "runs").write_text(str(runs + 1))
    script = Path(os.environ["TOAD_REPLAY"]).read_text()
    if screenshots := os.environ.get("TOAD_SHOTS"):
        def chunk(kind, data):
            return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
        width = 640 if os.environ.get("FAKE_SHOTS_WRONG_SIZE") else 1280
        header = struct.pack(">IIBBBBB", width, 720, 8, 2, 0, 0, 0)
        png = b"\\x89PNG\\r\\n\\x1a\\n" + chunk(b"IHDR", header)
        if os.environ.get("FAKE_SHOTS_BAD_HEADER"):
            png = png[:-1] + bytes([png[-1] ^ 1])
        if os.environ.get("FAKE_SHOTS_BAD_CHUNK"):
            png += struct.pack(">I4s", 1000000, b"IDAT")
        elif not os.environ.get("FAKE_SHOTS_NO_DATA"):
            rows = bytearray((width * 3 + 1) * 720)
            if os.environ.get("FAKE_SHOTS_BAD_FILTER"):
                rows[width * 3 + 1] = 5
            if os.environ.get("FAKE_SHOTS_SHORT_ROWS"):
                rows.pop()
            if os.environ.get("FAKE_SHOTS_LONG_ROWS"):
                rows.append(0)
            compressed = b"invalid stream" if os.environ.get("FAKE_SHOTS_BAD_ZLIB") else zlib.compress(rows)
            if os.environ.get("FAKE_SHOTS_TRAILING_ZLIB"):
                compressed += b"extra"
            png += chunk(b"IDAT", compressed[:10])
            if os.environ.get("FAKE_SHOTS_SPLIT_DATA"):
                png += chunk(b"tEXt", b"caption\\0example")
            png += chunk(b"IDAT", compressed[10:])
            if os.environ.get("FAKE_SHOTS_BAD_CRC"):
                png = png[:-1] + bytes([png[-1] ^ 1])
        if not os.environ.get("FAKE_SHOTS_TRUNCATED"):
            png += chunk(b"IEND", b"")
        (Path(screenshots) / "scene.png").write_bytes(png)
        if not os.environ.get("FAKE_SHOTS_SKIP_NAMED"):
            for instruction in script.splitlines():
                words = instruction.split()
                if len(words) == 3 and words[1] == "shot":
                    (Path(screenshots) / (words[2] + ".png")).write_bytes(png)
        if shot_frames := os.environ.get("TOAD_SHOT_FRAMES"):
            (Path(screenshots) / "selector.txt").write_text(shot_frames)
            for item in shot_frames.split(","):
                if item == "all":
                    frames = range(1, n + 1)
                elif item.startswith("every:"):
                    step = int(item.split(":")[1])
                    frames = range(step, n + 1, step)
                elif "-" in item:
                    first, last = map(int, item.split("-"))
                    frames = range(first, min(last, n) + 1)
                else:
                    frame = int(item)
                    frames = [frame] if frame <= n else []
                for frame in frames:
                    if not os.environ.get("FAKE_SHOTS_MISSING") or frame != 2:
                        (Path(screenshots) / f"frame_{frame:08d}.png").write_bytes(png)
    drift = os.environ.get("FAKE_DRIFT")
    if drift and Path(drift).exists():
        bump = 1
    else:
        bump = 0
        if drift:
            Path(drift).write_text("next run differs")
    if not os.environ.get("FAKE_EMPTY"):
        with open(os.environ["TOAD_PICTURE_HASHES"], "w") as f:
            for frame in reversed(range(1, n + 1)):
                h = (frame * 0x9E3779B97F4A7C15 + len(script) + runs * 1000 + (bump if frame > 3 else 0)) & (2**64 - 1)
                f.write(f"{frame:08d} picture {h:016X} 1280x720 colors {1 if frame == 1 else 9}\\n")
    if (output := os.environ.get("TOAD_AUDIO_CAPTURE")) and not os.environ.get("FAKE_SILENT"):
        audio = bytearray(4 * n)
        if os.environ.get("FAKE_SIGNAL"):
            audio[1] = 128
        marker = os.environ.get("FAKE_AUDIO_DRIFT")
        if marker:
            if Path(marker).exists():
                audio[3 * 4 + 3] = 1
            else:
                Path(marker).touch()
        with wave.open(output, "wb") as wav:
            wav.setparams((2, 2, 48000, n, "NONE", ""))
            wav.writeframes(audio)
        if os.environ.get("FAKE_AUDIO_TRUNCATED"):
            path = Path(output)
            path.write_bytes(path.read_bytes()[:-2])
    if timing := os.environ.get("TOAD_GPU_TIMING"):
        with open(timing, "w", encoding="utf-8") as csv:
            csv.write("frame,wall_ms,game_ms,gpu_ms,submits\\n")
            end = n if os.environ.get("FAKE_SHORT_TIMING") else n + 1
            for frame in range(1, end):
                wall = "nan" if os.environ.get("FAKE_BAD_TIMING") else (frame * 2 if frame > 1 else 0)
                csv.write(f"{frame},{wall},{frame},3,{frame}\\n")
    print("ran", sys.argv[1:])
    sys.exit(int(os.environ.get("FAKE_EXIT", "0")))
""")


def runs():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp).resolve()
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
            outside = tmp / "external-input"
            outside.mkdir()
            (outside / "test-script.txt").write_text("1 A\n", encoding="utf-8-sig")
            custom = outside / "custom.json"
            custom.write_text(json.dumps({"custom": {"frames": 2, "script_file": "test-script.txt"}}), encoding="utf-8")
            custom_out = tmp / "custom-out"
            with redirect_stdout(io.StringIO()):
                code = rc.main(args[:-1] + [str(custom_out), "--scenes", str(custom)])
            check(code == 0 and (custom_out / "custom.script.txt").read_text(encoding="utf-8") == "1 A\n",
                  "run loads a custom definition and archives its referenced script without the BOM")
            with redirect_stdout(io.StringIO()):
                code = rc.main(["bless", str(custom_out), str(tmp / "custom-expected"), "--scenes", str(custom)])
            check(code == 0 and (tmp / "custom-expected" / "custom.txt").is_file(),
                  "bless uses the same custom scene names as run")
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
                code = rc.main(args + ["--only", "second, first"])
            check(code == 0 and (out / "second.save" / "runs").read_text() == "2",
                  "selected scenes still run in dependency order")
            report, progress = io.StringIO(), io.StringIO()
            with redirect_stdout(report), redirect_stderr(progress):
                code = rc.main(args + ["--only", "second", "--json"])
            result = json.loads(report.getvalue())
            scenes = result["scenes"]
            check(code == 0 and result["passed"] and len(scenes) == 1 and scenes[0]["name"] == "second" and
                  scenes[0]["status"] == "passed" and scenes[0]["runs"][0]["exit_code"] == 0 and
                  scenes[0]["runs"][0]["log"].endswith("second.log") and "finished in" in progress.getvalue(),
                  "JSON reports a selected scene that uses a previously saved prerequisite")
            fresh = tmp / "fresh prerequisites"
            with redirect_stdout(io.StringIO()) as report, redirect_stderr(io.StringIO()):
                code = rc.main(args[:-1] + [str(fresh), "--only", "second", "--with-dependencies", "--write-report",
                                            "--audio", "--gpu-timing", "--shot-frames", "2", "--json"])
            scenes = json.loads(report.getvalue())["scenes"]
            check(code == 0 and [scene["name"] for scene in scenes] == ["first", "second"]
                  and (fresh / "second.save" / "runs").read_text() == "2",
                  "dependency expansion reruns earlier scenes and passes their new saves to the requested scene")
            relocated = tmp / "relocated captures"
            fresh.rename(relocated)
            inspect_args = ["inspect", str(relocated), "--verify", "--json"]
            with redirect_stdout(io.StringIO()) as report:
                code = rc.main(inspect_args)
            inspected = json.loads(report.getvalue())
            check(code == 0 and inspected["scene_counts"] == {"passed": 2, "failed": 0, "skipped": 0}
                  and not inspected["artifact_problems"], "saved reports and capture validation survive relocation together")
            (relocated / "second.wav").unlink()
            (relocated / "first.log").write_text("different length", encoding="utf-8")
            with redirect_stdout(io.StringIO()) as report:
                code = rc.main(inspect_args)
            problems = json.loads(report.getvalue())["artifact_problems"]
            check(code == 1 and any("second.wav: missing" in issue for issue in problems)
                  and any("first.log: size has changed" in issue for issue in problems),
                  "report verification identifies missing and changed artifacts")
            manifest = relocated / rc.RUN_REPORT
            payload = json.loads(manifest.read_text(encoding="utf-8"))
            payload["scenes"][0]["runs"][0]["artifacts"]["log"]["name"] = "../outside.log"
            manifest.write_text(json.dumps(payload), encoding="utf-8")
            with redirect_stdout(io.StringIO()) as report:
                code = rc.main(inspect_args)
            check(code == 1 and "first: invalid log artifact path" in json.loads(report.getvalue())["artifact_problems"],
                  "report verification refuses artifact paths outside their scene")
            blocked = tmp / "blocked manifest"
            (blocked / rc.RUN_REPORT).mkdir(parents=True)
            with redirect_stdout(io.StringIO()) as report:
                code = rc.main(args[:-1] + [str(blocked), "--write-report", "--json"])
            check(code == 1 and "regular file" in json.loads(report.getvalue())["error"]
                  and not (blocked / "first.txt").exists(), "a blocked report destination is caught before the run")

            audio_out = tmp / "audio"
            named_config = tmp / "named scenes.json"
            named_config.write_text(json.dumps({"named": {"frames": 6, "script": ["3 shot checkpoint"],
                                                         "require": {"shots": ["checkpoint"]}}}), encoding="utf-8")
            named_output = tmp / "named screenshots"
            named_args = args[:-1] + [str(named_output), "--scenes", str(named_config), "--json"]
            with redirect_stdout(io.StringIO()) as report, redirect_stderr(io.StringIO()):
                code = rc.main(named_args)
            named = json.loads(report.getvalue())["scenes"][0]
            check(code == 0 and named["required_shots"] == {"checkpoint": 3} and
                  (named_output / "named.shots" / "checkpoint.png").exists(),
                  "requiring a named screenshot enables capture and validates its scheduled frame")
            with (patch.dict(os.environ, {"FAKE_SHOTS_SKIP_NAMED": "1"}), redirect_stdout(io.StringIO()) as report,
                  redirect_stderr(io.StringIO())):
                code = rc.main(named_args)
            named = json.loads(report.getvalue())["scenes"][0]
            check(code == 1 and "checkpoint.png: missing named screenshot" in named["problems"][0],
                  "other captured PNGs cannot satisfy a named screenshot requirement")
            named_config.write_text(json.dumps({"named": {"frames": 6, "script": ["7 shot checkpoint"],
                                                         "require": {"shots": ["checkpoint"]}}}), encoding="utf-8")
            with redirect_stdout(io.StringIO()) as report:
                code = rc.main(["lint", "--scenes", str(named_config), "--json"])
            check(code == 1 and "no matching shot instruction" in json.loads(report.getvalue())["problems"][0],
                  "scene lint finds missing or unreachable named screenshots")
            audio_args = args[:-1] + [str(audio_out), "--only", "first", "--audio", "--shots", "--json"]
            with redirect_stdout(io.StringIO()) as report, redirect_stderr(io.StringIO()):
                code = rc.main(audio_args + ["--times", "2"])
            runs_reported = json.loads(report.getvalue())["scenes"][0]["runs"]
            check(code == 0 and len(runs_reported) == 2 and
                  runs_reported[0]["audio"] == {"path": str(audio_out / "first.run1.wav"), "channels": 2,
                                                 "rate": 48000, "frames": 10} and
                  (audio_out / "first.wav").read_bytes() == (audio_out / "first.run2.wav").read_bytes(),
                  "repeated audio captures publish a canonical WAV, per-run files, and metadata")
            check(runs_reported[1]["shots"] == str(audio_out / "first.run2.shots") and
                  (audio_out / "first.shots" / "scene.png").is_file(),
                  "repeated runs report screenshot folders and publish a canonical copy")
            signal_args = args[:-1] + [str(tmp / "signal"), "--only", "first", "--require-audio-signal", "--json"]
            for enabled in ("", "1"):
                with (patch.dict(os.environ, {"FAKE_SIGNAL": enabled}), redirect_stdout(io.StringIO()) as report,
                      redirect_stderr(io.StringIO())):
                    code = rc.main(signal_args + ["--times", "2"])
                result = json.loads(report.getvalue())["scenes"][0]
                check(code == (0 if enabled else 1)
                      and result["runs"][0]["audio"]["levels"][0]["peak"] == (32768 if enabled else 0)
                      and (tmp / "signal" / "first.wav").exists(),
                      "the replay signal requirement records, measures and retains each WAV")
            with (patch.dict(os.environ, {"FAKE_AUDIO_DRIFT": str(tmp / "audio-marker")}),
                  redirect_stdout(io.StringIO()) as report, redirect_stderr(io.StringIO())):
                code = rc.main(audio_args + ["--times", "2"])
            result = json.loads(report.getvalue())["scenes"][0]
            check(code == 1 and any("samples differ at audio frame 4" in text for text in result["problems"]),
                  "repeat runs report the first different audio frame even when pictures match")
            with redirect_stdout(io.StringIO()) as report:
                code = rc.main(["compare", str(audio_out / "first.run1.wav"), str(audio_out / "first.run2.wav"),
                                "--audio", "--json"])
            result = json.loads(report.getvalue())["comparisons"][0]
            check(code == 1 and result["first_different_audio_frame"] == 4 and
                  result["right_audio"]["channels"] == 2, "saved WAVs can be compared independently")
            check(result["first_different_audio_channel"] == 2 and
                  result["first_frame_differences"] == [{"channel": 2, "left": 0, "right": 256, "delta": 256}],
                  "WAV differences identify the changed channel and sample values")
            for tolerance, expected in (("255", 1), ("256", 0)):
                with redirect_stdout(io.StringIO()) as report:
                    code = rc.main(["compare", str(audio_out / "first.run1.wav"), str(audio_out / "first.run2.wav"),
                                    "--audio", "--audio-tolerance", tolerance, "--json"])
                comparison = json.loads(report.getvalue())["comparisons"][0]
                check(code == expected and comparison["sample_tolerance"] == int(tolerance),
                      f"saved WAV comparisons apply a per-sample tolerance of {tolerance} amplitude units")
            baseline_audio = tmp / "baseline-audio"
            baseline_audio.mkdir()
            (baseline_audio / "first.wav").write_bytes((audio_out / "first.run1.wav").read_bytes())
            with redirect_stdout(io.StringIO()) as report:
                code = rc.main(["compare", str(audio_out), str(baseline_audio), "--audio", "--json"])
            check(code == 0 and len(json.loads(report.getvalue())["comparisons"]) == 1,
                  "audio folder comparisons use canonical scene recordings")
            approved = tmp / "approved-audio"
            with redirect_stdout(io.StringIO()):
                code = rc.main(["bless", str(audio_out), str(approved), "--audio", "--only", "first"])
            check(code == 0 and (approved / "first.wav").read_bytes() == (audio_out / "first.run1.wav").read_bytes(),
                  "bless can approve picture hashes and valid audio together")
            with redirect_stdout(io.StringIO()) as report, redirect_stderr(io.StringIO()):
                code = rc.main(args + ["--only", "first", "--expected-audio", str(approved), "--shot-frames", "2,4-6", "--json"])
            scene_result = json.loads(report.getvalue())["scenes"][0]
            check(code == 0 and scene_result["expected_audio"]["equal"] and scene_result["runs"][0]["audio"]["rate"] == 48000,
                  "an expected audio file enables recording and compares its samples")
            with wave.open(str(approved / "first.wav"), "wb") as wav:
                wav.setparams((2, 2, 48000, 0, "NONE", ""))
                samples = [0] * 20
                samples[7] = -256
                wav.writeframes(struct.pack("<20h", *samples))
            with (patch.dict(os.environ, {"FAKE_AUDIO_DRIFT": str(tmp / "tolerance-marker")}),
                  redirect_stdout(io.StringIO()) as report, redirect_stderr(io.StringIO())):
                code = rc.main(args + ["--only", "first", "--expected-audio", str(approved), "--times", "2",
                                       "--audio-tolerance", "256", "--json"])
            scene_result = json.loads(report.getvalue())["scenes"][0]
            check(code == 1 and scene_result["runs"][0]["expected_audio"]["equal"]
                  and not scene_result["runs"][1]["expected_audio"]["equal"]
                  and "expected audio for run 2" in scene_result["problems"][0],
                  "every repeat must pass its own audio tolerance against the baseline")
            check((out / "first.shots" / "selector.txt").read_text() == "2,4-6",
                  "explicit screenshot frame selectors enable screenshot output on their own")
            for option, expected_message in (
                ("FAKE_SHOTS_MISSING", "missing screenshot for selected frame 2"),
                ("FAKE_SHOTS_WRONG_SIZE", "expected 1280x720, found 640x720"),
                ("FAKE_SHOTS_TRUNCATED", "missing PNG end marker"),
                ("FAKE_SHOTS_BAD_HEADER", "invalid PNG header checksum"),
                ("FAKE_SHOTS_BAD_CHUNK", "truncated PNG chunk"),
                ("FAKE_SHOTS_NO_DATA", "PNG has no image data"),
                ("FAKE_SHOTS_BAD_CRC", "chunk checksum"),
                ("FAKE_SHOTS_BAD_FILTER", "invalid PNG row filter"),
                ("FAKE_SHOTS_SHORT_ROWS", "PNG image data is incomplete"),
                ("FAKE_SHOTS_LONG_ROWS", "PNG image data exceeds the declared dimensions"),
                ("FAKE_SHOTS_BAD_ZLIB", "invalid compressed PNG image data"),
                ("FAKE_SHOTS_TRAILING_ZLIB", "trailing bytes in PNG image data"),
                ("FAKE_SHOTS_SPLIT_DATA", "nonconsecutive PNG image data chunks"),
            ):
                with patch.dict(os.environ, {option: "1"}), redirect_stdout(io.StringIO()) as report, redirect_stderr(io.StringIO()):
                    code = rc.main(args + ["--only", "first", "--shot-frames", "2", "--json"])
                result = json.loads(report.getvalue())["scenes"][0]
                check(code == 1 and result["runs"][0]["shot_count"] is None
                      and any(expected_message in message for message in result["problems"]),
                      f"screenshot validation reports {expected_message}")
            profile = tmp / "profile"
            profile_args = args[:-1] + [str(profile), "--only", "first", "--timing-frames", "2-6", "--json"]
            with redirect_stdout(io.StringIO()) as report, redirect_stderr(io.StringIO()):
                code = rc.main(profile_args + ["--wall-p95-ms", "12", "--times", "2"])
            scene_result = json.loads(report.getvalue())["scenes"][0]
            timing = scene_result["runs"][0]["timing"]
            check(code == 0 and timing["frames"] == 5 and timing["first_frame"] == 2 and timing["last_frame"] == 6 and
                  timing["metrics"]["wall_ms"] == {"samples": 5, "mean": 8.0, "max": 12.0,
                                                    "p50": 8.0, "p95": 12.0, "p99": 12.0} and
                  (profile / "first.timing.csv").read_text() == (profile / "first.run1.timing.csv").read_text(),
                  "timings keep the raw CSV and summarize the selected frames, with a canonical run")
            with redirect_stdout(io.StringIO()) as report, redirect_stderr(io.StringIO()):
                code = rc.main(profile_args + ["--wall-p95-ms", "8"])
            scene_result = json.loads(report.getvalue())["scenes"][0]
            check(code == 1 and "wall-time p95 12.00 ms exceeds 8 ms" in scene_result["problems"][0],
                  "a wall-time budget fails an over-budget run")
            expected_timing = tmp / "expected timing"
            expected_timing.mkdir()
            baseline = expected_timing / "first.timing.csv"
            baseline.write_text(
                "frame,wall_ms,game_ms,gpu_ms,submits\n" +
                "".join(f"{frame},{frame},{frame},3,0\n" for frame in range(1, 11)),
                encoding="utf-8",
            )
            compare_profile = profile_args + ["--expected-timing", str(expected_timing), "--times", "2"]
            with redirect_stdout(io.StringIO()) as report, redirect_stderr(io.StringIO()):
                code = rc.main(compare_profile + ["--limit-ms", "gpu_ms.max=3",
                                                  "--regression-ms", "wall_ms.p95=6",
                                                  "--regression-count", "submits.total=20"])
            scene_result = json.loads(report.getvalue())["scenes"][0]
            check(code == 0 and scene_result["expected_timing"]["path"] == str(baseline)
                  and all(run["timing_comparison"]["same_frames"] and
                          run["timing_comparison"]["count_changes"]["submits"]["total"] == 20
                          for run in scene_result["runs"]),
                  "each repeated live run compares selected timings and counters with its scene baseline")
            with redirect_stdout(io.StringIO()) as report, redirect_stderr(io.StringIO()):
                code = rc.main(compare_profile + ["--limit-ms", "gpu_ms.max=2",
                                                  "--regression-ms", "wall_ms.p95=5",
                                                  "--regression-count", "submits.total=19"])
            problems = json.loads(report.getvalue())["scenes"][0]["problems"]
            check(code == 1 and len(problems) == 6 and "run 1: gpu_ms.max" in problems[0]
                  and "run 2: submits.total" in problems[-1], "live budgets report every violation by run")
            baseline.unlink()
            with redirect_stdout(io.StringIO()) as report, redirect_stderr(io.StringIO()):
                code = rc.main(compare_profile)
            scene_result = json.loads(report.getvalue())["scenes"][0]
            check(code == 1 and scene_result["expected_timing"] is None and
                  str(baseline) in scene_result["problems"][0] and len(scene_result["runs"]) == 2,
                  "missing expected timings fail the scene while retaining new captures for diagnosis")
            os.link(profile / "first.run2.timing.csv", baseline)
            with redirect_stdout(io.StringIO()) as report, redirect_stderr(io.StringIO()):
                code = rc.main(compare_profile)
            check(code == 1 and "expected timing file aliases a run output" in json.loads(report.getvalue())["error"],
                  "a scene timing baseline cannot alias any per-run output")
            baseline.unlink()
            with (patch.dict(os.environ, {"FAKE_BAD_TIMING": "1"}), redirect_stdout(io.StringIO()) as report,
                  redirect_stderr(io.StringIO())):
                code = rc.main(profile_args)
            scene_result = json.loads(report.getvalue())["scenes"][0]
            check(code == 1 and scene_result["runs"][0]["timing"] is None and
                  "invalid timing row 2" in scene_result["problems"][0],
                  "malformed timing samples fail the capture and remain available in the raw CSV")
            with (patch.dict(os.environ, {"FAKE_SHORT_TIMING": "1"}), redirect_stdout(io.StringIO()) as report,
                  redirect_stderr(io.StringIO())):
                code = rc.main(profile_args)
            scene_result = json.loads(report.getvalue())["scenes"][0]
            check(code == 1 and "missing presented frame 10" in scene_result["problems"][0],
                  "a truncated timing capture is refused even when it covers all the selected summary frames")
            with (patch.dict(os.environ, {"FAKE_AUDIO_DRIFT": str(tmp / "audio-marker")}),
                  redirect_stdout(io.StringIO()) as report, redirect_stderr(io.StringIO())):
                code = rc.main(args + ["--only", "first", "--expected-audio", str(approved), "--json"])
            scene_result = json.loads(report.getvalue())["scenes"][0]
            check(code == 1 and scene_result["expected_audio"]["first_different_audio_frame"] == 4,
                  "audio baseline differences fail a replay and include the first different frame")
            for flag, problem in (("FAKE_SILENT", "no WAV recording"), ("FAKE_AUDIO_TRUNCATED", "before its declared length")):
                with (patch.dict(os.environ, {flag: "1"}), redirect_stdout(io.StringIO()) as report,
                      redirect_stderr(io.StringIO())):
                    code = rc.main(audio_args)
                result = json.loads(report.getvalue())["scenes"][0]
                check(code == 1 and result["runs"][0]["audio"] is None and
                      any(problem in text for text in result["problems"]), f"requested audio reports {problem}")
                if flag == "FAKE_SILENT":
                    check(not (audio_out / "first.wav").exists(), "a failed capture cannot leave an older WAV to approve")

            buf = io.StringIO()
            with redirect_stderr(buf):
                code = rc.main(args + ["--only", "first", "--save", str(out / "first.save")])
            check(code == 1 and "overlaps" in buf.getvalue() and (out / "first.save" / "runs").read_text() == "1",
                  "a replay cannot delete the data folder it starts from")
            with redirect_stderr(io.StringIO()):
                code = rc.main(args + ["--expected", str(out)])
            check(code == 1, "a run cannot compare against its own overwritten files")
            alias = tmp / "alias"
            alias.mkdir()
            os.link(out / "first.txt", alias / "first.txt")
            previous = (alias / "first.txt").read_bytes()
            buf = io.StringIO()
            with redirect_stderr(buf):
                code = rc.main(args + ["--only", "first", "--expected", str(alias)])
            check(code == 1 and "aliases" in buf.getvalue() and (alias / "first.txt").read_bytes() == previous,
                  "a hard link cannot make the baseline point to a run output")
            with redirect_stderr(io.StringIO()):
                code = rc.main(["bless", str(out), str(alias), "--only", "first"])
            check(code == 1 and (alias / "first.txt").read_bytes() == previous, "blessing refuses an aliased baseline")

            protected = tmp / "protected"
            protected.write_text("unrelated contents", encoding="utf-8")
            log = out / "first.log"
            log.unlink()
            os.link(protected, log)
            with redirect_stdout(io.StringIO()):
                code = rc.main(args + ["--only", "first"])
            check(code == 0 and protected.read_text(encoding="utf-8") == "unrelated contents" and
                  "ran" in log.read_text(encoding="utf-8"), "publishing a log never truncates another file via a hard link")
            before_log = log.read_bytes()
            before_hashes = (out / "first.txt").read_bytes()
            (out / "first.save" / "prior-run").write_text("preserve", encoding="utf-8")
            with patch.object(rc.subprocess, "Popen", side_effect=OSError("launcher failed")), redirect_stderr(io.StringIO()):
                code = rc.main(args + ["--only", "first"])
            check(code == 1 and log.read_bytes() == before_log and not list(out.glob(".toad-replay-*")),
                  "a failed launch preserves the previous log and removes staging files")

            check((out / "first.txt").read_bytes() == before_hashes and (out / "first.save" / "prior-run").is_file(),
                  "a failed launch preserves the prior hashes and save folder")
            replace = Path.replace

            def block_hash_publication(source, destination):
                if source.parent.name.startswith(".toad-replay-") and destination == out / "first.txt":
                    raise PermissionError("the previous hashes are in use")
                return replace(source, destination)

            with patch.object(Path, "replace", block_hash_publication), redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
                code = rc.main(args + ["--only", "first"])
            check(code == 1 and log.read_bytes() == before_log and (out / "first.txt").read_bytes() == before_hashes and
                  (out / "first.save" / "prior-run").is_file(),
                  "if output publication fails, the current log, hashes and saves remain together")

            os.environ["FAKE_EXIT"] = "3"
            buf = io.StringIO()
            with redirect_stdout(buf):
                code = rc.main(args)
            del os.environ["FAKE_EXIT"]
            check(code == 1 and "skipped because first failed" in buf.getvalue(), "failed prerequisites skip dependent runs")
            with patch.dict(os.environ, {"FAKE_EXIT": "3"}), redirect_stdout(io.StringIO()) as report, redirect_stderr(io.StringIO()):
                code = rc.main(args[:-1] + [str(tmp / "failed-report"), "--json"])
            result = json.loads(report.getvalue())
            check(code == 1 and not result["passed"] and
                  [scene["status"] for scene in result["scenes"]] == ["failed", "skipped"] and
                  result["scenes"][0]["runs"][0]["exit_code"] == 3 and not result["scenes"][1]["runs"],
                  "JSON distinguishes a failed game from a skipped dependent scene")
            with redirect_stdout(io.StringIO()) as report:
                code = rc.main(args + ["--times", "0", "--json"])
            result = json.loads(report.getvalue())
            check(code == 1 and not result["passed"] and "--times" in result["error"], "JSON identifies an invalid run option")
            with_independent = {**rc.validated_scenes(), "independent": {"frames": 3, "script": []}}

            def blocked_scene(command, name, *rest, **kw):
                if name == "first":
                    raise PermissionError("fixture cannot launch this scene")
                return run_scene(command, name, *rest, **kw)

            with (patch.object(rc, "validated_scenes", return_value=with_independent), patch.object(rc, "run_scene", blocked_scene),
                  redirect_stdout(io.StringIO()) as report, redirect_stderr(io.StringIO())):
                code = rc.main(args[:-1] + [str(tmp / "isolated-report"), "--json"])
            result = json.loads(report.getvalue())
            check(code == 1 and [scene["status"] for scene in result["scenes"]] == ["failed", "skipped", "passed"] and
                  "fixture cannot launch" in result["scenes"][0]["runs"][0]["error"],
                  "a scene launch error still allows independent scenes to run")

            with redirect_stdout(io.StringIO()):
                rc.main(["bless", str(out), str(tmp / "expected")])
            check(len(rc.read_hashes(tmp / "expected" / "first.txt")) == 2, "blessed: the checked frames only")
            obstructed = tmp / "obstructed"
            (obstructed / "second.txt").mkdir(parents=True)
            (obstructed / "first.txt").write_text("keep this", encoding="utf-8")
            with redirect_stdout(io.StringIO()):
                code = rc.main(["bless", str(out), str(obstructed)])
            check(code == 1 and (obstructed / "first.txt").read_text(encoding="utf-8") == "keep this",
                  "a blocked later baseline destination leaves earlier baselines intact")
            expected = tmp / "expected"
            previous_baselines = {name: (expected / name).read_bytes() for name in ("first.txt", "second.txt")}

            def block_second_baseline(source, destination):
                if source.parent.name.startswith(".toad-replay-") and destination == expected / "second.txt":
                    raise PermissionError("the previous baseline is in use")
                return replace(source, destination)

            with patch.object(Path, "replace", block_second_baseline), redirect_stderr(io.StringIO()):
                code = rc.main(["bless", str(out), str(expected)])
            check(code == 1 and all((expected / name).read_bytes() == old for name, old in previous_baselines.items()),
                  "failure publishing a later baseline restores earlier baselines")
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
            incomplete = tmp / "incomplete"
            incomplete.mkdir()
            (incomplete / "first.txt").write_bytes((out / "first.txt").read_bytes())
            buf = io.StringIO()
            with redirect_stdout(buf):
                code = rc.main(["compare", str(out), str(incomplete)])
            check(code == 1 and "second: missing from" in buf.getvalue() and "first: identical" in buf.getvalue(),
                  "folder comparisons report missing scenes and still compare matching scenes")
            (incomplete / "first.txt").write_text("bad picture log", encoding="utf-8")
            (incomplete / "second.txt").write_bytes((out / "second.txt").read_bytes())
            buf = io.StringIO()
            with redirect_stdout(buf):
                code = rc.main(["compare", str(out), str(incomplete)])
            check(code == 1 and "invalid picture hash" in buf.getvalue() and "second: identical" in buf.getvalue(),
                  "a malformed scene cannot hide the comparisons for other scenes")

            scenes_file.write_text(json.dumps({
                "first": {"frames": 10, "script": ["9 A for 2"], "check": "5,10", "require": {"varied": [1]}},
            }))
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

            os.environ["FAKE_EMPTY"] = "1"
            buf = io.StringIO()
            with redirect_stdout(buf):
                code = rc.main(args)
            del os.environ["FAKE_EMPTY"]
            check(code == 1 and "no picture hashes" in buf.getvalue(), "an empty capture fails")
            with redirect_stdout(io.StringIO()):
                code = rc.main(["bless", str(out), str(tmp / "expected")])
            check(code == 1 and len(rc.read_hashes(tmp / "expected" / "first.txt")) == 2,
                  "an empty capture cannot replace the baseline")

            process = Mock()
            process.wait.side_effect = [KeyboardInterrupt, 0]
            with patch.object(rc.subprocess, "Popen", return_value=process), redirect_stderr(io.StringIO()):
                code = rc.main(args)
            check(code == 130 and process.kill.call_count == 1 and process.wait.call_count == 2,
                  "interrupting a run stops and reaps its game process")
        finally:
            rc.SCENES = old_scenes
            rc.run_scene = real_run_scene


def main():
    parallel_repeats()
    junit_results()
    replay_log_diagnostics()
    report_differences()
    isolated_profiles()
    portable_bundles()
    aligned_audio()
    corpus()
    frames_and_hashes()
    compare_json()
    timelines()
    screenshot_diffs()
    run_plans()
    requirements()
    timing_reports()
    audio_reports()
    bless_reports()
    scenes()
    runs()
    print(f"{len(failures)} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
