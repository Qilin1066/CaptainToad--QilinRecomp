"""Extract replay milestones and diagnostics from the runtime's text log."""

import re
from heapq import heappush, heapreplace
from pathlib import Path


_FRAME_EVENT = re.compile(r"frame ([0-9]{1,20}): (.*)")
_FINAL = re.compile(r"the end(?: \(([0-9]{1,20}) script lines never started\))?")
_WAIT = re.compile(r"waiting ([0-9]{1,10}) s for its picture")
_GAP = re.compile(r"frames ([0-9]{1,20}) to ([0-9]{1,20}) shown without their pictures taken.*")
_ANNOUNCED_END = re.compile(r"the run ends at frame ([0-9]{1,20})")
_STUB_REPORT = re.compile(r"stub report: ([0-9]{1,20}) names reached a stub")
_STUB_ROW = re.compile(r"stub (\S+)\s+([0-9]{1,20}) (.+)")
_LIMIT = 4096  # Runtime log messages are capped at 2048 bytes.


def log_summary(path: Path, details: int = 10) -> dict:
    if details < 0 or details > 1000:
        raise ValueError("--details takes 0 to 1000")
    if path.is_symlink() or not path.is_file():
        raise ValueError(f"{path}: expected a regular log file")
    result = {"announced_end": None, "end_frame": None, "pending_script_lines": 0, "fatal_count": 0,
              "readback_failures": 0, "skipped_pictures": 0, "picture_waits": 0, "longest_wait_seconds": 0,
              "capture_limits": 0, "long_lines": 0, "issue_events": [], "omitted_events": 0}
    declared_stubs = None
    rows = calls = 0
    top = []
    with path.open("rb") as file:
        line_number = 0
        while raw := file.readline(_LIMIT + 1):
            line_number += 1
            if len(raw) > _LIMIT:
                result["long_lines"] += 1
                while raw and not raw.endswith(b"\n"):
                    raw = file.readline(_LIMIT + 1)
                continue
            line = raw.decode("utf-8", errors="replace").strip().removeprefix("replay: ")
            event = None
            frame = None
            if line.startswith("FATAL:"):
                result["fatal_count"] += 1
                event = "fatal"
            elif announced := _ANNOUNCED_END.fullmatch(line):
                result["announced_end"] = int(announced[1])
            elif gap := _GAP.fullmatch(line):
                first, last = int(gap[1]), int(gap[2])
                if 0 < first <= last:
                    result["skipped_pictures"] += last - first + 1
                    frame, event = first, "picture_gap"
            elif entry := _FRAME_EVENT.fullmatch(line):
                frame, message = int(entry[1]), entry[2]
                if final := _FINAL.fullmatch(message):
                    result["end_frame"] = frame
                    result["pending_script_lines"] = int(final[1] or 0)
                elif wait := _WAIT.fullmatch(message):
                    result["picture_waits"] += 1
                    result["longest_wait_seconds"] = max(result["longest_wait_seconds"], int(wait[1]))
                    event = "picture_wait"
                elif message in ("picture readback failed", "no picture to read back"):
                    result["readback_failures"] += 1
                    event = "readback"
                elif message in ("screenshot count limit reached", "screenshot byte limit reached"):
                    result["capture_limits"] += 1
                    event = "shot_limit"
            elif declared := _STUB_REPORT.fullmatch(line):
                declared_stubs = int(declared[1])
                rows = calls = 0
                top.clear()
            elif declared_stubs is not None and rows < declared_stubs and (stub := _STUB_ROW.fullmatch(line)):
                count = int(stub[2])
                rows += 1
                calls += count
                item = (count, -line_number, stub[1], stub[3])
                if len(top) < details:
                    heappush(top, item)
                elif top and item > top[0]:
                    heapreplace(top, item)
            if event:
                if len(result["issue_events"]) < details:
                    result["issue_events"].append({"line": line_number, "frame": frame, "kind": event, "message": line})
                else:
                    result["omitted_events"] += 1
    result["stubs"] = None if declared_stubs is None else {
        "declared": declared_stubs, "reported": rows, "calls": calls, "complete": rows == declared_stubs,
        "top": [{"kind": kind, "name": name, "calls": count} for count, _, kind, name in sorted(top, reverse=True)],
    }
    return result


def log_completion_problems(summary: dict) -> list[str]:
    problems = []
    end = summary["end_frame"]
    if end is None:
        problems.append("runtime log has no replay completion marker")
    for field, message in (
        ("pending_script_lines", "script lines never started"),
        ("fatal_count", "fatal errors in the runtime log"),
        ("readback_failures", "picture readback failures"),
        ("skipped_pictures", "pictures skipped by the runtime"),
        ("capture_limits", "screenshot limit failures"),
    ):
        if count := summary[field]:
            problems.append(f"{count} {message}")
    return problems
