#!/usr/bin/env python3
"""Exercise the runtime and replay checker with two synthetic modules and six rendered frames."""

import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
import zipfile
import zlib


ROOT = Path(__file__).resolve().parents[2]


# What the game's RomFS holds: without them it isn't started (game_layout.cpp:romfs_problem).
ROMFS_FOLDERS = ("EffectData", "FontData", "LayoutData", "LocalizedData", "ObjectData", "ShaderData", "SoundData", "StageData",
                 "SystemData")


def make_game(folder: Path) -> None:
    (folder / "exe").mkdir(parents=True)
    for name in ROMFS_FOLDERS:
        (folder / "rom" / name).mkdir(parents=True)
        (folder / "rom" / name / "file").touch()
    (folder / "layout.txt").write_text("exefs=exe\nromfs=rom\n", encoding="utf-8")
    image = bytearray(0x260)
    image[:4] = b"NSO0"
    struct.pack_into("<III", image, 0x10, 0x100, 0, 0x140)
    struct.pack_into("<III", image, 0x20, 0x240, 0x1000, 0x10)
    struct.pack_into("<IIII", image, 0x30, 0x250, 0x2000, 0x10, 0xff0)
    struct.pack_into("<I", image, 0x100, 0xD65F03C0)  # RET
    for module in ("main", "sdk"):
        (folder / "exe" / module).write_bytes(image)


PATIENCE = 4  # a computer busy with something else takes that much longer: only a program that hangs is cut off


def run(command, env, timeout=15, cwd=None):
    return subprocess.run(command, env=env, capture_output=True, text=True, encoding="utf-8",
                          errors="replace", timeout=timeout * PATIENCE, cwd=cwd)


def check_layout(exe, env, game):
    base = [exe, "--check-layout", str(game), "--check-modules"]
    valid = run(base, env)
    assert valid.returncode == 0 and "module headers and ranges verified" in valid.stdout, valid
    structured = run([*base, "--json"], env)
    report = json.loads(structured.stdout)
    assert structured.returncode == 0 and report["ok"] and report["checked_modules"] and report["errors"] == [], report
    assert Path(report["game"]) == game and Path(report["exefs"]) == game / "exe" and Path(report["romfs"]) == game / "rom", report
    assert not report["shader_pack"]["required"] and not report["shader_pack"]["available"], report
    assert {item["name"]: item["valid"] for item in report["modules"]} == {"main": True, "sdk": True}, report
    resource = "demo/fixture \u4fdd.bin"
    rom = game / "rom"
    (rom / "demo").mkdir()
    (rom / resource).write_bytes(b"12345")
    (rom / "demo" / "empty.txt").touch()
    outside = game / "outside folder"
    outside.mkdir()
    (outside / "other.bin").write_bytes(b"outside")
    redirected = False
    try:
        (rom / "shortcut").symlink_to(outside, target_is_directory=True)
        redirected = True
    except OSError:
        pass
    scanned = run([*base, "--inventory", "--require-resource", resource, f"--require-resource={resource}", "--json"], env)
    report = json.loads(scanned.stdout)
    assert scanned.returncode == 0 and report["resources"] == [{"path": resource, "bytes": 5, "problem": None}], report
    counts = {entry["name"]: entry for entry in report["inventory"]}
    assert counts["romfs"] == {
        "name": "romfs", "files": 2 + len(ROMFS_FOLDERS), "folders": 1 + len(ROMFS_FOLDERS), "bytes": 5, "empty_files": 1 + len(ROMFS_FOLDERS),
        "redirects": int(redirected), "other": 0, "complete": True,
    }, counts
    refused = ["missing.png", "../outside folder/other.bin"]
    if redirected:
        refused.append("shortcut/other.bin")
    for candidate in refused:
        checked = run([*base, "--require-resource", candidate, "--json"], env)
        report = json.loads(checked.stdout)
        assert checked.returncode == 2 and report["resources"][0]["path"] == candidate and report["resources"][0]["problem"], report
    sdk = game / "exe" / "sdk"
    original = sdk.read_bytes()
    try:
        sdk.write_bytes(original[:-1])
        truncated = run(base, env)
        assert truncated.returncode == 2 and "past the end of the file" in truncated.stderr, truncated
        structured = run([*base, "--json", "--require-shaders"], env)
        report = json.loads(structured.stdout)
        assert structured.returncode == 2 and not report["ok"] and report["shader_pack"]["required"], report
        assert len(report["errors"]) == 2 and any("past the end of the file" in error for error in report["errors"]), report
        items = {item["name"]: item for item in report["modules"]}
        assert items["main"]["valid"] and items["sdk"]["valid"] is False and items["sdk"]["problem"], report
    finally:
        sdk.write_bytes(original)
    misplaced = '--bad="a\\b"'
    invalid = run([exe, "--check-layout", game, misplaced, "--json"], env)
    report = json.loads(invalid.stdout)
    assert invalid.returncode == 2 and not report["ok"] and misplaced in report["errors"][0], report
    layout = game / "layout.txt"
    original_layout = layout.read_text(encoding="utf-8")
    (game / "extra").mkdir()
    try:
        layout.write_text(original_layout + "aoc.01009BF0072D5001=extra\naoc.01009BF0072D5002=missing\n", encoding="utf-8")
        unchecked = run([exe, "--check-layout", game, "--json"], env)
        report = json.loads(unchecked.stdout)
        assert unchecked.returncode == 0 and all(item["valid"] is None for item in report["add_ons"]), report
        checked = run([exe, "--check-layout", game, "--json", "--check-add-ons"], env)
        report = json.loads(checked.stdout)
        items = {item["title_id"]: item for item in report["add_ons"]}
        assert checked.returncode == 2 and items["01009bf0072d5001"]["valid"], report
        assert items["01009bf0072d5002"]["valid"] is False and "missing" in items["01009bf0072d5002"]["problem"], report
        counted = run([exe, "--check-layout", game, "--json", "--inventory"], env)
        report = json.loads(counted.stdout)
        inventory = {item["name"]: item for item in report["inventory"]}
        assert counted.returncode == 2 and inventory["aoc.01009bf0072d5001"]["complete"] and not inventory["aoc.01009bf0072d5002"]["complete"]
    finally:
        layout.write_text(original_layout, encoding="utf-8")


def check_startup_options(exe, env, game, folder):
    args = [exe, "--game", game]
    data = folder / "data"
    no_data = dict(env, TOAD_SAVE_DIR=str(data))
    for flag, value, expected in (
        ("--replay-frames", "bad", "replay: --replay-frames"),
        ("--shot-frames", "5", "--shot-frames needs --shots"),
        ("--shot-index", "on", "--shot-index"),
        ("--window-size", "64x0", "--window-size needs"),
        ("--gpu-timing", "--headless", "--gpu-timing needs"),
        ("--data-dir", "--headless", "--data-dir needs"),
        ("--screenshot-dir", "--headless", "--screenshot-dir needs"),
    ):
        refused = run([*args, flag, value], no_data)
        assert refused.returncode == 2 and expected in refused.stderr and not data.exists(), refused
    lock = data / "captaintoad.lock"
    lock.mkdir(parents=True)
    hashes = folder / "untouched.txt"
    locked = run([*args, "--picture-hashes", hashes], no_data, timeout=8)
    assert locked.returncode == 3 and "is in the way at" in locked.stderr and not hashes.exists(), locked


def check_save_commands(exe, env, folder):
    previous = folder / "previous"
    previous.mkdir()
    file = previous / "GameData.bin"
    padded = folder / "padded.bin"
    changed = folder / "changed.bin"

    def save(value):
        data = struct.pack("<II", 7, 13) + bytes([value])
        return struct.pack("<I", zlib.crc32(data)) + data

    file.write_bytes(save(11))
    padded.write_bytes(save(11) + bytes(64))
    changed.write_bytes(save(12))
    metadata = run([exe, "--check-save", previous], env)
    assert metadata.returncode == 0 and "Version: 7" in metadata.stdout and "Declared size: 13 bytes" in metadata.stdout, metadata
    metadata = run([exe, f"--check-save={previous}", "--json"], env)
    report = json.loads(metadata.stdout)
    assert metadata.returncode == 0 and report == {"ok": True, "path": str(file), "version": 7,
                                                   "data_size": 13, "stored_size": 13}, report
    missing = run([exe, "--check-save", "--json", folder / "missing.bin"], env)
    problem = json.loads(missing.stdout)
    assert missing.returncode == 2 and "missing.bin" in problem["error"] and problem["reason"] == "missing", missing
    broken = folder / "broken.bin"
    broken.write_bytes(save(12)[:-1] + b"x")
    checked = run([exe, "--check-save", broken, "--json"], env)
    report = json.loads(checked.stdout)
    assert checked.returncode == 2 and report["reason"] == "checksum_mismatch" and report["version"] == 7, report
    assert report["stored_size"] == report["data_size"] == 13, report
    checked = run([exe, "--compare-saves", file, broken, "--json"], env)
    report = json.loads(checked.stdout)
    assert checked.returncode == 2 and report["side"] == "right" and report["reason"] == "checksum_mismatch", report
    equivalent = run([exe, "--compare-saves", previous, padded], env)
    assert equivalent.returncode == 0 and "padding differs" in equivalent.stdout, equivalent
    different = run([exe, "--compare-saves", previous, changed], env)
    assert different.returncode == 1 and "byte offset 0xc" in different.stdout, different
    encoded = run([exe, "--compare-saves", "--json", previous, changed], env)
    report = json.loads(encoded.stdout)
    assert encoded.returncode == 1 and report["ok"] and not report["same_data"] and report["first_difference"] == 12, report
    encoded = run([exe, "--compare-saves", previous, padded, "--json"], env)
    report = json.loads(encoded.stdout)
    assert encoded.returncode == 0 and report["same_data"] and not report["same_storage"] and report["first_difference"] is None, report
    assert report["left_info"]["padding"] == 0 and report["right_info"]["padding"] == 64, report
    left_file, right_file = folder / "range left.bin", folder / "range right.bin"
    for path, version, payload in ((left_file, 7, b"abcdefg"), (right_file, 8, b"ABcdeFg!")):
        block = struct.pack("<II", version, 12 + len(payload)) + payload
        path.write_bytes(struct.pack("<I", zlib.crc32(block)) + block)
    encoded = run([exe, "--compare-saves", left_file, right_file, "--details", "2", "--json"], env)
    report = json.loads(encoded.stdout)
    assert encoded.returncode == 1 and report["changed_bytes"] == 6 and report["header_changes"] == 2, report
    assert report["changed_ranges"] == 5 and report["ranges"] == [{"offset": 4, "length": 1},
                                                                 {"offset": 8, "length": 1}], report
    tail = run([exe, "--compare-saves", left_file, right_file, "--details=8", "--json"], env)
    assert json.loads(tail.stdout)["ranges"][-1] == {"offset": 19, "length": 1}, tail

    data = folder / "local data"
    queue = [exe, "--save-queue-status", "--data-dir", data, "--json"]
    backups = [exe, "--list-save-backups", "--json", f"--data-dir={data}"]
    empty = run(queue, env)
    assert empty.returncode == 0 and json.loads(empty.stdout)["state"] == "empty" and not data.exists(), empty
    empty = run(backups, env)
    assert empty.returncode == 0 and json.loads(empty.stdout)["backups"] == [] and not data.exists(), empty
    (data / "save-import.incoming").mkdir(parents=True)
    incomplete = run(queue, env)
    assert incomplete.returncode == 0 and json.loads(incomplete.stdout)["state"] == "incomplete", incomplete
    (data / "save-import").mkdir()
    (data / "save-import" / "GameData.bin").write_bytes(save(11))
    ready = run(queue, env)
    assert ready.returncode == 0 and json.loads(ready.stdout)["state"] == "ready", ready
    details = run([*queue, "--details"], env)
    report = json.loads(details.stdout)
    assert report["selected"] == str(data / "save-import"), report
    assert [(row["role"], row["entry"], row["save"]) for row in report["candidates"]] == [
        ("queued", "directory", "valid"), ("previous", "missing", None), ("incoming", "directory", "missing"),
    ], report
    interrupted = folder / "interrupted queue"
    interrupted.mkdir()
    (interrupted / "save-import").write_text("blocked", encoding="utf-8")
    last_queue = interrupted / "save-import.previous"
    last_queue.mkdir()
    (last_queue / "GameData.bin").write_bytes(save(11))
    details = run([exe, "--save-queue-status", "--data-dir", interrupted, "--details", "--json"], env)
    report = json.loads(details.stdout)
    assert details.returncode == 0 and report["state"] == "ready" and report["selected"] == str(last_queue), report
    assert report["candidates"][0]["entry"] == "obstructed" and report["candidates"][1]["save"] == "valid", report
    (last_queue / "GameData.bin").write_bytes(b"bad")
    incoming = interrupted / "save-import.incoming"
    incoming.mkdir()
    (incoming / "GameData.bin").write_bytes(save(12))
    details = run([exe, "--save-queue-status", "--data-dir", interrupted, "--details", "--json"], env)
    report = json.loads(details.stdout)
    assert report["state"] == "incomplete" and report["selected"] is None and report["candidates"][2]["save"] == "valid", report
    assert (interrupted / "save-import").read_text(encoding="utf-8") == "blocked" and not (interrupted / "captaintoad.lock").exists()
    for name, contents in (("save-backup-valid", save(11)), ("save-backup-invalid", b"bad")):
        path = data / name
        path.mkdir()
        (path / "GameData.bin").write_bytes(contents)
    inventory = run(backups, env)
    statuses = {Path(item["path"]).parent.name: item["valid"] for item in json.loads(inventory.stdout)["backups"]}
    assert inventory.returncode == 0 and statuses == {"save-backup-valid": True, "save-backup-invalid": False}, inventory
    assert [item["reason"] for item in json.loads(inventory.stdout)["backups"] if not item["valid"]] == ["short_header"]
    (data / "save").mkdir()
    committed = data / "save" / "GameData.bin"
    committed.write_bytes(save(13))
    label = "Before \u5192\u967a"
    backup = [exe, "--backup-save", "--data-dir", data, "--label", label]
    for _ in range(2):
        result = run(backup, env)
        assert result.returncode == 0 and label in result.stdout, result
    copies = [path for path in data.iterdir() if label in path.name]
    assert len(copies) == 2 and all((path / "GameData.bin").read_bytes() == save(13) for path in copies)
    named_inventory = run(backups, env)
    assert named_inventory.returncode == 0 and sum(item["label"] == label for item in
        json.loads(named_inventory.stdout)["backups"]) == 2, named_inventory
    unsafe = run([*backup[:-2], "--label=../escape"], env)
    assert unsafe.returncode == 2 and "backup label" in unsafe.stderr, unsafe
    assert committed.read_bytes() == save(13) and (data / "save-import" / "GameData.bin").read_bytes() == save(11)
    export = folder / "Portable \u5192\u967a.bin"
    exported = run([exe, "--export-save", export, "--data-dir", data], env)
    assert exported.returncode == 0 and export.read_bytes() == save(13), exported
    existing = run([exe, f"--export-save={export}", f"--data-dir={data}"], env)
    assert existing.returncode == 2 and "already exists" in existing.stderr and export.read_bytes() == save(13), existing
    portable = folder / "portable json.bin"
    exported_json = run([exe, f"--export-save={portable}", "--json", "--data-dir", data], env)
    assert exported_json.returncode == 0 and json.loads(exported_json.stdout)["path"] == str(portable), exported_json
    backed_up = run([*backup, "--json"], env)
    report = json.loads(backed_up.stdout)
    assert backed_up.returncode == 0 and (Path(report["path"]) / "GameData.bin").read_bytes() == save(13), report
    refused_save = run([exe, f"--queue-save={changed}", "--if-empty", "--json", f"--data-dir={data}"], env)
    assert refused_save.returncode == 3 and "ready" in json.loads(refused_save.stdout)["error"], refused_save
    assert (data / "save-import" / "GameData.bin").read_bytes() == save(11)
    refused_bad = run([exe, "--queue-save", broken, "--data-dir", data, "--json"], env)
    assert refused_bad.returncode == 2 and "checksum" in json.loads(refused_bad.stdout)["error"], refused_bad
    assert (data / "save-import" / "GameData.bin").read_bytes() == save(11)
    invalid_profile = folder / "invalid save"
    (invalid_profile / "save").mkdir(parents=True)
    (invalid_profile / "save" / "GameData.bin").write_bytes(broken.read_bytes())
    invalid_export = folder / "invalid export.bin"
    refused_export = run([exe, "--export-save", invalid_export, "--data-dir", invalid_profile, "--json"], env)
    assert refused_export.returncode == 2 and "checksum" in json.loads(refused_export.stdout)["error"], refused_export
    assert not invalid_export.exists()
    cancelled = run([exe, "--cancel-queued-save", "--json", f"--data-dir={data}"], env)
    assert cancelled.returncode == 0 and json.loads(cancelled.stdout)["ok"], cancelled
    queued = run([exe, "--queue-save", changed, "--if-empty", "--data-dir", data, "--json"], env)
    assert queued.returncode == 0 and json.loads(queued.stdout)["path"] == str(data), queued
    assert (data / "save-import" / "GameData.bin").read_bytes() == save(12)
    unfinished = folder / "incomplete"
    (unfinished / "save-import.incoming").mkdir(parents=True)
    refused_save = run([exe, "--queue-save", changed, "--if-empty", "--data-dir", unfinished, "--json"], env)
    assert refused_save.returncode == 3 and "incomplete" in json.loads(refused_save.stdout)["error"], refused_save
    assert not (unfinished / "save-import").exists() and (unfinished / "save-import.incoming").is_dir()
    locked = folder / "locked save commands"
    (locked / "captaintoad.lock").mkdir(parents=True)
    blocked = run([exe, "--queue-save", changed, "--data-dir", locked, "--json"], env)
    assert blocked.returncode == 3 and "could not lock" in json.loads(blocked.stdout)["error"], blocked
    restore = [exe, "--restore-save-backup"]
    flags = ["--data-dir", data, "--json"]
    unavailable = run([*restore, "save-backup-invalid", *flags], env)
    assert unavailable.returncode == 2 and "damaged" in json.loads(unavailable.stdout)["error"], unavailable
    ambiguous = run([*restore, label, *flags], env)
    assert ambiguous.returncode == 2 and "share that label" in json.loads(ambiguous.stdout)["error"], ambiguous
    preserved = run([*restore, "save-backup-valid", *flags, "--if-empty"], env)
    assert preserved.returncode == 3 and "ready" in json.loads(preserved.stdout)["error"], preserved
    assert (data / "save-import" / "GameData.bin").read_bytes() == save(12)
    restored = run([*restore, "save-backup-valid", *flags], env)
    assert restored.returncode == 0 and Path(json.loads(restored.stdout)["path"]).name == "save-backup-valid", restored
    assert (data / "save-import" / "GameData.bin").read_bytes() == save(11) and committed.read_bytes() == save(13)
    valid_copies = run(backups, env)
    latest_name = next(item["name"] for item in json.loads(valid_copies.stdout)["backups"] if item["valid"])
    latest = run([exe, "--restore-save-backup=latest", *flags], env)
    assert latest.returncode == 0 and Path(json.loads(latest.stdout)["path"]).name == latest_name, latest
    unique = run([exe, "--backup-save", *flags, "--label", "One portable copy"], env)
    unique_path = Path(json.loads(unique.stdout)["path"])
    by_label = run([*restore, "One portable copy", *flags], env)
    assert by_label.returncode == 0 and Path(json.loads(by_label.stdout)["path"]) == unique_path, by_label
    other_data = folder / "other data"
    (other_data / "save").mkdir(parents=True)
    (other_data / "save" / "GameData.bin").write_bytes(save(14))
    shared = folder / "concurrent.bin"
    with (subprocess.Popen([exe, "--export-save", shared, "--data-dir", data], env=env,
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE) as left,
          subprocess.Popen([exe, "--export-save", shared, "--data-dir", other_data], env=env,
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE) as right):
        try:
            left.communicate(timeout=8 * PATIENCE)
            right.communicate(timeout=8 * PATIENCE)
            assert sorted((left.returncode, right.returncode)) == [0, 2] and shared.read_bytes() in (save(13), save(14))
        finally:
            for process in (left, right):
                if process.poll() is None:
                    process.kill()
                    process.communicate()


def check_replay_script(exe, env, folder):
    script = folder / "instructions \u4fdd.txt"
    script.write_text("1 A\n2 shot second\n3 end\n", encoding="utf-8")
    valid = run([exe, "--check-replay", "--json", script], env)
    report = json.loads(valid.stdout)
    assert valid.returncode == 0 and report == {"ok": True, "path": str(script), "instructions": 3}, report
    script.write_text("1 A\n2 nonsense\n", encoding="utf-8")
    invalid = run([exe, f"--check-replay={script}", "--json"], env)
    assert invalid.returncode == 2 and "line 2" in json.loads(invalid.stdout)["error"], invalid


def check_shader_pack(exe, env, folder):
    path = folder / "shader fixture \u4fdd.pack"
    records = []
    for stage in (4, 5):
        record = [0] * 21
        record[0], record[2], record[3], record[4], record[20] = stage, 1, 1, 1, 5
        records.append(struct.pack("<26I", *record, 0x07230203, 0, 0, 1, 0))
    start, length = 24, len(records[0])
    header = struct.pack("<8sIIQ", b"TOADSPV1", 1, len(records), start + length * len(records))
    index = b"".join(struct.pack("<16sQII", bytes([i + 1]) * 16, start + length * i, length, 0)
                     for i in range(len(records)))
    content = header + b"".join(records) + index
    path.write_bytes(content)
    basic = run([exe, "--check-shader-pack", path, "--json"], env)
    report = json.loads(basic.stdout)
    assert basic.returncode == 0 and report == {"ok": True, "path": str(path), "entries": 2, "records": None}, report
    args = [exe, f"--check-shader-pack={path}", "--records", "--json"]
    detailed = run(args, env)
    audit = json.loads(detailed.stdout)["records"]
    assert detailed.returncode == 0 and audit["valid"] == 2 and audit["invalid"] == 0, audit
    assert audit["stages"]["fragment"] == audit["stages"]["compute"] == 1 and audit["spirv_bytes"] == 40, audit
    damaged = bytearray(content)
    damaged[start + length + 21 * 4] = 0
    path.write_bytes(damaged)
    bad = run(args, env)
    audit = json.loads(bad.stdout)["records"]
    assert bad.returncode == 2 and audit["valid"] == 1 and audit["invalid"] == 1 and audit["bad_offsets"] == [128], audit
    path.write_bytes(content)
    return path


def check_pipeline_manifests(exe, env, folder, shader_pack):
    first, second, output = (folder / suffix for suffix in ("first.manifest", "second.manifest", "combined \u4fdd.manifest"))
    fragment = "01" * 16
    first.write_text(f"toad-pipelines 1\np - - - - {fragment}\np - - - - {fragment}\ns\ns\nd 0 0\nd 1 1\n",
                     encoding="utf-8")
    second.write_text(f"toad-pipelines 1\np - - - - {fragment}\ns t=1\nd 0 0\n", encoding="utf-8")
    checked = run([exe, "--check-pipeline-manifest", first, "--shader-pack", shader_pack, "--json"], env)
    report = json.loads(checked.stdout)
    assert checked.returncode == 0 and report["checked_pack"] and report["shader_references"] == 2, report
    assert report["duplicate_programs"] == report["duplicate_states"] == report["duplicate_draws"] == 1, report
    merged = run([exe, f"--merge-pipeline-manifests={output}", first, second, "--json"], env)
    report = json.loads(merged.stdout)
    assert merged.returncode == 0 and (report["programs"], report["states"], report["draws"]) == (1, 2, 2), report
    text = output.read_text(encoding="utf-8")
    assert "\nd 0 0\nd 0 1\n" in text, text
    existing = run([exe, "--merge-pipeline-manifests", output, second, "--json"], env)
    assert existing.returncode == 2 and output.read_text(encoding="utf-8") == text, existing
    failing = folder / "missing-stage.manifest"
    failing.write_text(f"toad-pipelines 1\np {'AA' * 16} - - - {'02' * 16}\ns\nd 0 0\n", encoding="utf-8")
    checked = run([exe, "--check-pipeline-manifest", failing, f"--shader-pack={shader_pack}", "--json"], env)
    report = json.loads(checked.stdout)
    assert checked.returncode == 2 and report["incomplete_programs"] == report["missing_shaders"] == report["mismatched_stages"] == 1, report
    failing.write_text("toad-pipelines 1\nd 0 0\n", encoding="utf-8")
    new = folder / "should not publish.manifest"
    rejected = run([exe, "--merge-pipeline-manifests", new, first, failing, "--json"], env)
    assert rejected.returncode == 2 and "line 2" in json.loads(rejected.stdout)["error"] and not new.exists(), rejected


def check_settings_commands(exe, env, folder):
    profile = folder / "settings \u4fdd"
    profile.mkdir()
    source = profile / "captaintoad.ini"
    legacy = '[display]\nsmaa = true\nmonitor = "Desk #2"\n[sound]\nvolume = 27\n'.encode("utf-16")
    source.write_bytes(legacy)
    checked = run([exe, "--check-settings", profile, "--json"], env)
    report = json.loads(checked.stdout)
    assert checked.returncode == 0 and report["version"] == 1 and report["path"] == str(source), report
    assert list(profile.iterdir()) == [source] and source.read_bytes() == legacy
    current = profile / "normalized \u4fdd.ini"
    normalized = run([exe, "--normalize-settings", source, current, "--json"], env)
    report = json.loads(normalized.stdout)
    assert normalized.returncode == 0 and report["output"] == str(current) and not report["errors"], report
    ini = current.read_text(encoding="utf-8")
    assert 'monitor = "Desk #2"' in ini and "anti_aliasing = smaa" in ini and "volume = 27" in ini, ini
    assert source.read_bytes() == legacy
    existing = run([exe, "--normalize-settings", source, current, "--json"], env)
    assert existing.returncode == 2 and json.loads(existing.stdout)["errors"], existing
    assert current.read_text(encoding="utf-8") == ini
    match = run([exe, "--compare-settings", source, current, "--json"], env)
    report = json.loads(match.stdout)
    assert match.returncode == 0 and report["same_settings"] and report["left_version"] == 1, report
    edited = profile / "edited.ini"
    edited.write_text(ini.replace("volume = 27", "volume = 46").replace("pause_unfocused = false", "pause_unfocused = true"),
                      encoding="utf-8")
    compare = run([exe, "--compare-settings", source, edited, "--json"], env)
    changes = json.loads(compare.stdout)["differences"]
    assert compare.returncode == 1 and changes == [
        {"section": "display", "key": "pause_unfocused", "left": "false", "right": "true"},
        {"section": "sound", "key": "volume", "left": "27", "right": "46"},
    ], changes
    subset = run([exe, "--compare-settings", source, edited, "--section=controls", "--section", "sound", "--json"], env)
    assert subset.returncode == 1 and json.loads(subset.stdout)["differences"] == changes[1:], subset
    bad = profile / "damaged.ini"
    damaged = b"[display]\nanti_aliasing = impossible\n[sound]\nvolume = 34\n"
    bad.write_bytes(damaged)
    bad_report = run([exe, f"--check-settings={bad}", "--json"], env)
    assert bad_report.returncode == 2 and "line 2" in json.loads(bad_report.stdout)["errors"][0], bad_report
    recovered = profile / "recovered.ini"
    strict = run([exe, "--normalize-settings", bad, recovered, "--json"], env)
    assert strict.returncode == 2 and not recovered.exists(), strict
    recovery = run([exe, "--normalize-settings", bad, recovered, "--recover", "--json"], env)
    report = json.loads(recovery.stdout)
    assert recovery.returncode == 0 and report["errors"] and "defaults" in report["notes"][-1], report
    assert "volume = 34" in recovered.read_text(encoding="utf-8") and bad.read_bytes() == damaged
    future = profile / "newer.ini"
    future.write_text("version = 99\n[display]\nupcoming = true\n", encoding="utf-8")
    refused = run([exe, "--normalize-settings", future, edited, "--recover", "--json"], env)
    report = json.loads(refused.stdout)
    assert refused.returncode == 2 and report["newer_format"] and report["notes"], report
    absent = run([exe, "--check-settings", profile / "absent.ini", "--json"], env)
    assert absent.returncode == 2 and json.loads(absent.stdout)["version"] is None, absent
    plan = [exe, "--show-settings", "--settings", profile, "--section", "sound", "--changed", "--json"]
    active = run([*plan, "--", "--volume=55", "--sound-latency", "48"], dict(env, TOAD_VOLUME="44"))
    report = json.loads(active.stdout)
    assert active.returncode == 0 and report["source"] == str(source), report
    changed = {item["key"]: item for item in report["settings"]}
    assert changed["volume"] == {"section": "sound", "key": "volume", "value": "55", "base": "27", "override": "--volume=55"}, report
    assert changed["sound_latency"]["value"] == "48", report
    active = run(plan, dict(env, TOAD_VOLUME="44"))
    report = json.loads(active.stdout)
    assert active.returncode == 0 and report["settings"][0]["override"] == "TOAD_VOLUME=44", report
    isolated = run([*plan, "--no-env"], dict(env, TOAD_VOLUME="44"))
    report = json.loads(isolated.stdout)
    assert isolated.returncode == 0 and not report["environment"] and not report["settings"], report
    malformed = run([*plan, "--", "--volume=bad"], env)
    assert malformed.returncode == 2 and json.loads(malformed.stdout)["issues"], malformed
    emitted = run([exe, "--show-settings", "--settings", source, "--no-env", "--ini", "--", "--volume", "38"], env)
    assert emitted.returncode == 0 and "volume = 38" in emitted.stdout and source.read_bytes() == legacy, emitted
    preview = profile / "preview.ini"
    preview.write_text(emitted.stdout, encoding="utf-8")
    validated = run([exe, "--check-settings", preview, "--json"], env)
    assert validated.returncode == 0 and json.loads(validated.stdout)["ok"], validated
    patch_one = profile / "overlay \u4fdd.ini"
    patch_one.write_text("[sound]\nvolume = 11\n[controls]\na =\ncontroller1 = Test Controller\n", encoding="utf-8")
    patch_two = profile / "second overlay.ini"
    patch_two.write_bytes("[sound]\nvolume = 61\n".encode("utf-16"))
    merged = profile / "merged \u4fdd.ini"
    merge = [exe, "--merge-settings", source, merged, "--patch", patch_one, f"--patch={patch_two}", "--json"]
    plan = run([*merge, "--dry-run"], env)
    report = json.loads(plan.stdout)
    assert plan.returncode == 0 and not report["published"] and report["patches"] == [str(patch_one), str(patch_two)], report
    assert report["changed"] == ["controls.a", "controls.controller1", "sound.volume"] and not merged.exists(), report
    result = run(merge, env)
    report = json.loads(result.stdout)
    assert result.returncode == 0 and report["published"], result
    text = merged.read_text(encoding="utf-8")
    assert "volume = 61" in text and "\na =\n" in text and 'monitor = "Desk #2"' in text and "anti_aliasing = smaa" in text
    refused = run(merge, env)
    assert refused.returncode == 2 and merged.read_text(encoding="utf-8") == text and source.read_bytes() == legacy, refused
    conflict = profile / "conflict.ini"
    patch_two.write_text("[controls]\ncontroller2 = Test Controller\n", encoding="utf-8")
    checked = run([exe, "--merge-settings", source, conflict, "--patch", patch_one, "--patch", patch_two, "--json"], env)
    assert checked.returncode == 2 and "same controller" in json.loads(checked.stdout)["errors"][0] and not conflict.exists(), checked


def check_profile_status(exe, env, folder):
    profile = folder / "profile check \u4fdd"
    command = [exe, f"--profile-status={profile}", "--json"]
    absent = run(command, env)
    assert absent.returncode == 2 and not profile.exists(), absent
    profile.mkdir()
    empty = run(command, env)
    report = json.loads(empty.stdout)
    assert empty.returncode == 0 and report["settings"]["state"] == report["save"]["state"] == "missing", report
    assert report["import_queue"] == "empty" and report["backups"] == {"total": 0, "invalid": 0}, report
    assert not list(profile.iterdir())
    (profile / "captaintoad.ini").write_text("[sound]\nvolume = bad\n", encoding="utf-8")
    pending = profile / "save-import.incoming"
    pending.mkdir()
    save = profile / "save" / "GameData.bin"
    save.parent.mkdir()
    save.write_bytes(b"damaged")
    problem = run(command, env)
    report = json.loads(problem.stdout)
    assert problem.returncode == 2 and report["settings"]["state"] == report["save"]["state"] == "invalid", report
    assert report["save"]["reason"] == "short_header", report
    assert report["import_queue"] == "incomplete" and len(report["issues"]) == 3, report
    assert save.read_bytes() == b"damaged" and pending.is_dir() and not (profile / "captaintoad.lock").exists()
    (profile / "captaintoad.ini").write_text("version = 4\n[sound]\nvolume = 34\n", encoding="utf-8")
    pending.rename(profile / "save-import")
    payload = struct.pack("<II", 7, 13) + b"f"
    content = struct.pack("<I", zlib.crc32(payload)) + payload
    save.write_bytes(content)
    (profile / "save-import" / "GameData.bin").write_bytes(content)
    for name, data in (("valid", content), ("invalid", b"bad")):
        backup = profile / f"save-backup-{name}"
        backup.mkdir()
        (backup / "GameData.bin").write_bytes(data)
    ready = run(command, env)
    report = json.loads(ready.stdout)
    assert ready.returncode == 0 and report["settings"]["state"] == report["save"]["state"] == "valid", report
    assert report["save"]["version"] == 7 and report["save"]["data_size"] == 13, report
    assert report["import_queue"] == "ready" and report["backups"] == {"total": 2, "invalid": 1}, report
    assert (profile / "save-import" / "GameData.bin").read_bytes() == content
    future = profile / "save.new"
    future.mkdir()
    (future / "GameData.bin").write_bytes(content)
    (profile / "save.tmp").mkdir()
    preview = run(command, env)
    report = json.loads(preview.stdout)
    assert preview.returncode == 0 and report["save_recovery"] == {
        "action": "promote_next", "source": str(future), "temporary_copy": True, "previous_copy": False,
    }, report
    assert future.is_dir() and (profile / "save.tmp").is_dir() and not (profile / "captaintoad.lock").exists()


def check_data_folder(exe, env, folder):
    toad = folder / "toad profile \u4fdd"
    launcher = folder / "launcher profile"
    option = folder / "selected \u4fdd"
    assigned = dict(env, TOAD_SAVE_DIR=str(toad), QILIN_SAVE_DIR=str(launcher))
    command = [exe, "--print-data-folder", "--json"]
    explicit = run([*command, "--data-dir", option.name], assigned, cwd=folder)
    view = json.loads(explicit.stdout)
    assert explicit.returncode == 0 and view["path"] == str(option) and view["source"] == "--data-dir", view
    assert not view["exists"] and view["files"]["save"] == str(option / "save" / "GameData.bin"), view
    implicit = run(command, assigned, cwd=folder)
    view = json.loads(implicit.stdout)
    assert implicit.returncode == 0 and view["path"] == str(toad) and view["source"] == "TOAD_SAVE_DIR", view
    inherited = run(command, dict(env, QILIN_SAVE_DIR=launcher.name), cwd=folder)
    view = json.loads(inherited.stdout)
    assert inherited.returncode == 0 and view["path"] == str(launcher) and view["source"] == "QILIN_SAVE_DIR", view
    assert not toad.exists() and not option.exists() and not launcher.exists()
    home = folder / "default app data"
    automatic = run(command, dict(env, LOCALAPPDATA=str(home), HOME=str(home), XDG_DATA_HOME=str(home)), cwd=folder)
    view = json.loads(automatic.stdout)
    assert automatic.returncode == 0 and view["source"] == "platform_default" and not home.exists(), view
    assert view["path"].endswith(os.path.join("qilin", "captaintoad")), view
    option.write_bytes(b"conflict")
    blocked = run([*command, f"--data-dir={option}"], env)
    view = json.loads(blocked.stdout)
    assert blocked.returncode == 2 and view["exists"] and not view["directory"] and option.read_bytes() == b"conflict", view


def check_controls(exe, env, folder):
    defaults = run([exe, "--list-controls", "--json", "--require", "plus", "--require=a"], env)
    report = json.loads(defaults.stdout)
    rows = {row["name"]: row for row in report["controls"]}
    assert defaults.returncode == 0 and report["source"] is None and not report["issues"], report
    assert rows["a"]["bound"] and {entry["kind"] for entry in rows["a"]["inputs"]} == {"pad", "key"}, rows["a"]
    source = folder / "custom controls \u4fdd.ini"
    source.write_text("[controls]\na =\nb = key:No Such SDL Key\n", encoding="utf-8")
    listed = run([exe, "--list-controls", "--settings", source, "--unbound", "--require=a",
                  "--require", "b", "--require", "a", "--json"], env)
    report = json.loads(listed.stdout)
    rows = {row["name"]: row for row in report["controls"]}
    assert listed.returncode == 1 and report["source"] == str(source), report
    assert not rows["a"]["inputs"] and rows["b"]["inputs"] == [
        {"value": "key:No Such SDL Key", "kind": "key", "usable": False},
    ], rows
    assert all(not row["bound"] for row in rows.values()) and len(report["issues"]) == 2, report
    assert source.read_text(encoding="utf-8") == "[controls]\na =\nb = key:No Such SDL Key\n"
    bad = run([exe, "--list-controls", "--require", "made-up-control", "--json"], env)
    assert bad.returncode == 2 and "unknown control" in json.loads(bad.stdout)["error"], bad
    source.write_text("[controls]\na =\nb = key:Home\n[sound]\nvolume = 27\n", encoding="utf-8")
    export = folder / "portable controls \u4fdd.ini"
    copied = run([exe, "--export-bindings", source, export, "--json"], env)
    assert copied.returncode == 0 and json.loads(copied.stdout)["output"] == str(export), copied
    text = export.read_text(encoding="utf-8")
    assert "b = key:Home" in text and "\na =\n" in text and "[sound]" not in text and "\nvolume = " not in text, text
    checked = run([exe, "--compare-settings", source, export, "--section", "controls", "--json"], env)
    assert checked.returncode == 0 and json.loads(checked.stdout)["same_settings"], checked
    source.write_text("[controls]\na = key:F7, pad:Guide\nb = key:f7, pad:Guide\n", encoding="utf-8")
    base = [exe, "--list-controls", "--settings", source, "--json"]
    key = run([*base, "--kind", "key", "--input", "key:f7", "--shared"], env)
    report = json.loads(key.stdout)
    assert key.returncode == 0 and [row["name"] for row in report["controls"]] == ["a", "b"], report
    assert all(all(entry["kind"] == "key" for entry in row["inputs"]) for row in report["controls"]), report
    assert {"input": "key:F7", "controls": ["a", "b"]} in report["shared"], report
    pad = run([*base, "--kind=pad", "--input=pad:guide", "--reject-shared"], env)
    report = json.loads(pad.stdout)
    assert pad.returncode == 1 and not report["ok"] and report["issues"], report
    assert {"input": "pad:Guide", "controls": ["a", "b"]} in report["shared"], report
    search = run([*base, "--search", "CAMERA left"], env)
    report = json.loads(search.stdout)
    assert search.returncode == 0 and [row["name"] for row in report["controls"]] == ["camera_left"], report


def check_replay(exe, env, game, folder):
    devices = run([exe, "--list-devices=gpu", "--json"], env)
    inventory = json.loads(devices.stdout)
    if devices.returncode == 70 and any(message in inventory["error"] for message in (
        "no Vulkan loader", "Vulkan loader is older", "no GPU here", "VK_ERROR_INCOMPATIBLE_DRIVER",
    )):
        print(f"Native replay skipped. {inventory['error']}")
        return 77
    assert devices.returncode == 0 and inventory["ok"] and inventory["devices"], devices
    assert inventory["automatic"]["name"] in inventory["devices"], inventory
    assert tuple(map(int, inventory["automatic"]["api_version"].split("."))) >= (1, 3), inventory
    scene_file = folder / "scenes.json"
    scene_file.write_text(json.dumps({"synthetic": {
        "frames": 6, "script": ["2 shot second", "4 shot fourth", "6 end"],
        "require": {"frames": 6, "varied": [2, 4], "changes": True, "shots": ["second", "fourth"]},
        "env": {"TOAD_REPLAY_THREADS": "free", "TOAD_WINDOW": "800x800"},
    }}), encoding="utf-8")
    output = folder / "replays"
    checker = ROOT / "tools/check/replay_check.py"
    junit_path = folder / "run report.xml"
    capture = run([sys.executable, checker, "run", "--game", exe, "--game-dir", game, "--out", output,
                   "--scenes", scene_file, "--times", "2", "--shot-frames", "2,4,6", "--window-size", "96x64",
                   "--timing-frames", "2-6", "--timeout", "60", "--write-report", "--shot-index", "--junit", junit_path,
                   "--require-clean-log", "--json"], env, timeout=40)
    if capture.returncode:
        for log in sorted(output.glob("*.log")):
            print(log.read_text(encoding="utf-8", errors="replace")[-4000:], file=sys.stderr)
        raise AssertionError(f"{capture.stdout}\n{capture.stderr}")
    scene, = json.loads(capture.stdout)["scenes"]
    assert scene["status"] == "passed", scene
    junit = ET.parse(junit_path).getroot()
    assert junit.get("tests") == "1" and junit.get("failures") == "0" and junit.find(".//testcase").get("name") == "synthetic"
    for result in scene["runs"]:
        assert result["shot_count"] == 5 and result["timing"]["frames"] == 5, result
        assert result["timing"]["counts"]["submits"]["total"] >= 5, result
        assert result["diagnostics"]["end_frame"] == 6 and not result["diagnostics"]["readback_failures"], result
        index = Path(result["shot_index"]).read_text(encoding="utf-8").splitlines()
        assert len(index) == 6 and index[0] == "frame,file,width,height,hash,kind,bytes,crc32", index
        content = (Path(result["shots"]) / "second.png").read_bytes()
        assert index[1].startswith("2,second.png,96,64,") and index[1].endswith(f",named,{len(content)},{zlib.crc32(content):08X}"), index
    report = run([sys.executable, checker, "inspect", output, "--verify", "--json"], env)
    inspected = json.loads(report.stdout)
    assert report.returncode == 0 and inspected["verified"] and inspected["scene_counts"]["passed"] == 1, inspected
    assert {name for name in inspected["scenes"][0]["runs"][0]["artifacts"]} == {"hashes", "log", "shots", "timing"}, inspected
    first_repeat = Path(scene["runs"][0]["shots"])
    moved_picture = first_repeat / "second.png"
    original_picture = moved_picture.read_bytes()
    try:
        moved_picture.write_bytes((first_repeat / "fourth.png").read_bytes())
        verification_xml = folder / "verification.xml"
        report = run([sys.executable, checker, "inspect", output, "--verify", "--json", "--junit", verification_xml], env)
        inspected = json.loads(report.stdout)
        assert report.returncode == 1 and any("bytes do not match the index" in problem
                                               for problem in inspected["artifact_problems"]), inspected
        junit = ET.parse(verification_xml).getroot()
        verification = junit.find(".//testcase[@classname='replay.artifacts']/failure")
        assert junit.get("tests") == "2" and junit.get("failures") == "1" and "bytes do not match" in verification.text
        refused = run([sys.executable, checker, "inspect", output, "--junit", verification_xml, "--json"], env)
        assert refused.returncode == 1 and "new JUnit" in json.loads(refused.stdout)["error"]
    finally:
        moved_picture.write_bytes(original_picture)
    saved_report = output / "replay-report.json"
    text = saved_report.read_text(encoding="utf-8")
    try:
        report_data = json.loads(text)
        report_data["scenes"][0]["runs"][1]["artifacts"]["shots"]["name"] = "synthetic.run1.shots"
        saved_report.write_text(json.dumps(report_data), encoding="utf-8")
        crossed = run([sys.executable, checker, "inspect", output, "--verify", "--json"], env)
        assert crossed.returncode == 1 and "invalid shots artifact path" in json.loads(crossed.stdout)["artifact_problems"][0]
    finally:
        saved_report.write_text(text, encoding="utf-8")
    pictures = (output / "synthetic.txt").read_text(encoding="utf-8").splitlines()
    assert len(pictures) == 6 and all(" 96x64 " in line for line in pictures), pictures
    shots = output / "synthetic.shots"
    for frame, name in ((2, "second"), (4, "fourth")):
        assert (shots / f"frame_{frame:08d}.png").read_bytes() == (shots / f"{name}.png").read_bytes()
    screenshots = run([sys.executable, checker, "compare-shots", shots / "second.png",
                       shots / "fourth.png", "--crop", "0", "0", "96", "64", "--json"], env)
    pixels = json.loads(screenshots.stdout)
    assert pixels["total_pixels"] == 96 * 64 and pixels["changed_pixels"] > 0 and screenshots.returncode == 1, pixels
    paired = run([sys.executable, checker, "compare-shots", scene["runs"][0]["shots"],
                  scene["runs"][1]["shots"], "--json"], env)
    comparison = json.loads(paired.stdout)
    assert paired.returncode == 0 and comparison["compared"] == 5 and comparison["changed_pixels"] == 0, comparison
    sheet_path = folder / "capture sheet.png"
    sheet = run([sys.executable, checker, "screenshot-sheet", shots, sheet_path, "--columns", "3",
                 "--tile", "48", "32", "--order", "capture", "--json"], env)
    layout = json.loads(sheet.stdout)
    assert sheet.returncode == 0 and layout["rows"] == 2 and len(layout["images"]) == 5 and sheet_path.is_file(), layout
    assert [entry["file"] for entry in layout["images"]][:2] == ["second.png", "frame_00000002.png"], layout
    approved_dir = folder / "timing baseline"
    (shots / "unrelated.txt").write_text("not a capture", encoding="utf-8")
    preview = run([sys.executable, checker, "bless", output, approved_dir, "--scenes", scene_file,
                   "--shots", "--dry-run", "--json"], env)
    assert preview.returncode == 0 and json.loads(preview.stdout)["scenes"][0]["shot_count"] == 5, preview
    assert not approved_dir.exists()
    approved = run([sys.executable, checker, "bless", output, approved_dir,
                    "--scenes", scene_file, "--timing", "--shots", "--json"], env)
    assert approved.returncode == 0 and json.loads(approved.stdout)["published"], approved
    approved_shots = approved_dir / shots.name
    assert {path.name for path in approved_shots.iterdir()} == {
        "second.png", "fourth.png", "frame_00000002.png", "frame_00000004.png", "frame_00000006.png", "shots.csv",
    }
    shot_arguments = [sys.executable, checker, "run", "--game", exe, "--game-dir", game, "--scenes", scene_file,
                      "--window-size", "96x64", "--shot-frames", "2,4,6", "--expected-shots", approved_dir,
                      "--times", "2", "--jobs", "2", "--write-report", "--json"]
    matched_path = folder / "matched shots"
    matched = run([*shot_arguments, "--out", matched_path], env, timeout=30)
    matched_report = json.loads(matched.stdout)
    matched_runs = matched_report["scenes"][0]["runs"]
    assert matched.returncode == 0 and len(matched_runs) == 2
    assert matched_report["jobs"] == 2 and [Path(result["shots"]).name for result in matched_runs] == [
        "synthetic.run1.shots", "synthetic.run2.shots",
    ], matched_report
    assert all(result.get("expected_shots", {}).get("compared") == 5 for result in matched_runs), matched.stdout
    compared = run([sys.executable, checker, "compare-reports", output, matched_path, "--verify", "--hashes", "--json"], env)
    comparison, = json.loads(compared.stdout)["scenes"]
    assert compared.returncode == 0 and [item["matching_frames"] for item in comparison["picture_hashes"]] == [6, 6], comparison
    bundle = folder / "native capture.zip"
    bundled = run([sys.executable, checker, "bundle", output, bundle, "--json"], env)
    assert bundled.returncode == 0 and json.loads(bundled.stdout)["published"], bundled
    verified_archive = run([sys.executable, checker, "inspect-bundle", bundle, "--verify", "--require-passed", "--json"], env)
    assert verified_archive.returncode == 0 and json.loads(verified_archive.stdout)["verified"], verified_archive
    with zipfile.ZipFile(bundle) as archive:
        assert "synthetic.run1.shots/shots.csv" in archive.namelist()
        assert all(".save" not in path and path != "unrelated.txt" for path in archive.namelist())
        extracted = folder / "restored capture"
        archive.extractall(extracted)
        mismatched_bundle = folder / "mismatched capture.zip"
        with zipfile.ZipFile(mismatched_bundle, "w") as altered:
            for name in archive.namelist():
                member = "synthetic.run1.shots/fourth.png" if name == "synthetic.run1.shots/second.png" else name
                altered.writestr(name, archive.read(member))
    mismatched = run([sys.executable, checker, "inspect-bundle", mismatched_bundle, "--verify", "--json"], env)
    assert mismatched.returncode == 1 and "bytes do not match" in json.loads(mismatched.stdout)["problems"][0], mismatched
    verified = run([sys.executable, checker, "inspect", extracted, "--verify", "--json"], env)
    assert verified.returncode == 0 and json.loads(verified.stdout)["verified"], verified
    swapped_hashes = matched_path / "synthetic.run2.txt"
    original = swapped_hashes.read_text(encoding="utf-8")
    lines = original.splitlines()
    lines[0] = lines[0][:17] + "0123456789ABCDEF" + lines[0][33:]
    swapped_hashes.write_text("\n".join(lines) + "\n", encoding="utf-8")
    compared = run([sys.executable, checker, "compare-reports", output, matched_path, "--hashes", "--details", "1", "--json"], env)
    comparison, = json.loads(compared.stdout)["scenes"]
    assert compared.returncode == 1 and comparison["picture_hashes"][1]["differences"][0]["frame"] == 1, comparison
    swapped_hashes.write_text(original, encoding="utf-8")
    (approved_shots / "second.png").write_bytes((shots / "fourth.png").read_bytes())
    rejected_path = folder / "rejected shots"
    rejected = run([*shot_arguments, "--out", rejected_path], env, timeout=30)
    rejected_runs = json.loads(rejected.stdout)["scenes"][0]["runs"]
    assert rejected.returncode == 1 and len(rejected_runs) == 2
    assert all(result.get("expected_shots", {}).get("failed") == 1 for result in rejected_runs), rejected.stdout
    assert (rejected_path / shots.name / "second.png").read_bytes() == (shots / "second.png").read_bytes()
    planned = run([*shot_arguments, "--out", folder / "planned shots", "--dry-run"], env)
    planned_scene, = json.loads(planned.stdout)["scenes"]
    assert planned.returncode == 0 and Path(planned_scene["expected_shot_folder"]) == approved_shots
    bounded_path = folder / "bounded shots"
    starting = folder / "seed profile"
    (starting / "save").mkdir(parents=True)
    (starting / "save" / "seed.txt").write_bytes(b"seed")
    (starting / "cached.txt").write_bytes(b"old cache")
    plan_path = folder / "minimal plan"
    planned = run([sys.executable, checker, "run", "--game", exe, "--game-dir", game, "--scenes", scene_file,
                   "--out", plan_path, "--save", starting, "--save-only", "--max-profile-bytes", "4",
                   "--dry-run", "--json"], env)
    plan, = json.loads(planned.stdout)["scenes"]
    assert planned.returncode == 0 and plan["profile_inventory"] == {"files": 1, "folders": 1, "bytes": 4}
    assert not plan_path.exists()
    bounded = run([sys.executable, checker, "run", "--game", exe, "--game-dir", game, "--scenes", scene_file,
                   "--window-size", "96x64", "--shot-limit", "1", "--shot-index", "--out", bounded_path,
                   "--save", starting, "--save-only", "--max-profile-bytes", "4", "--diagnose-log", "--json"], env, timeout=30)
    scene_result, = json.loads(bounded.stdout)["scenes"]
    assert bounded.returncode == 1 and scene_result["status"] == "failed", scene_result
    assert scene_result["runs"][0]["diagnostics"]["capture_limits"] == 1, scene_result
    assert [entry.name for entry in (bounded_path / "synthetic.shots").glob("*.png")] == ["second.png"]
    assert "screenshot count limit reached" in (bounded_path / "synthetic.log").read_text(encoding="utf-8", errors="replace")
    assert len((bounded_path / "synthetic.txt").read_text(encoding="utf-8").splitlines()) == 6
    assert (bounded_path / "synthetic.save" / "save" / "seed.txt").read_bytes() == b"seed"
    assert not (bounded_path / "synthetic.save" / "cached.txt").exists()
    profiled = run([sys.executable, checker, "run", "--game", exe, "--game-dir", game, "--out", folder / "compared",
                    "--scenes", scene_file, "--window-size", "96x64", "--timing-frames", "2-6",
                    "--expected-timing", approved_dir, "--regression-count", "submits.total=0", "--json"], env, timeout=30)
    comparison, = json.loads(profiled.stdout)["scenes"]
    assert profiled.returncode == 0 and comparison["expected_timing"]["frames"] == 5, comparison
    assert comparison["runs"][0]["shot_count"] == 2, comparison
    timing_delta = comparison["runs"][0]["timing_comparison"]
    assert timing_delta["same_frames"] and timing_delta["count_changes"]["submits"]["total"] == 0, timing_delta
    command = [exe, "--game", game, "--headless", "--window-size", "96x64", "--replay", "1", "--replay-frames", "6",
               "--no-vsync", "--pause-unfocused", "--sound-latency", "25"]
    timing = folder / "direct \u4fdd.csv"
    inherited_path = folder / "inherited.csv"
    profile = folder / "profile \u4fdd"
    manual_shots = folder / "manual shots \u4fdd"
    texture_dumps = folder / "texture dumps \u4fdd"
    texture_dumps.mkdir()
    inherited_data = folder / "inherited data"
    env_bindings = folder / "environment bindings \u4fdd.ini"
    cli_bindings = folder / "command bindings \u4fdd.ini"
    env_bindings.write_text("[controls]\na = key:EnvironmentBindingFixture\n", encoding="utf-8")
    cli_bindings.write_text("[controls]\na = key:CommandBindingFixture\n", encoding="utf-8")
    timing_env = dict(env, TOAD_SAVE_DIR=str(inherited_data), QILIN_SAVE_DIR=str(inherited_data),
                      TOAD_GPU_TIMING=str(inherited_path), TOAD_REPLAY_THREADS="free",
                      TOAD_RENDER_DUMP="abc@2,abc@2:0/0,ABC@2:0/0,bad,abc@0,abc@2:0/no",
                      TOAD_RENDER_TRACE_DIR=str(texture_dumps), TOAD_BINDINGS=str(env_bindings))
    recorded = run([*command, f"--gpu-timing={timing}", "--data-dir", profile.name,
                    "--screenshot-dir", manual_shots.name, f"--bindings={cli_bindings}"], timing_env, cwd=folder)
    assert recorded.returncode == 0 and timing.is_file() and not inherited_path.exists(), recorded
    startup = recorded.stdout + recorded.stderr
    assert all(f"settings: this run: {flag}" in startup
               for flag in ("--no-vsync", "--pause-unfocused", "--sound-latency 25")), startup
    assert (profile / "captaintoad.log").is_file() and not inherited_data.exists() and not manual_shots.exists()
    assert "--screenshot-dir: not an option" not in startup
    assert "TOAD_BINDINGS=" in startup and "key:CommandBindingFixture isn't a recognized" in startup, startup
    assert "key:EnvironmentBindingFixture isn't a recognized" not in startup
    journal, = (profile / "pipelines").glob("*.keys")
    cache_read = run([exe, "--check-pipeline-file", journal, "--json"], env)
    journal_info = json.loads(cache_read.stdout)
    assert cache_read.returncode == 0 and journal_info["kind"] == "journal" and journal_info["rejected_records"] == 0, journal_info
    damaged_cache = folder / "bad pipeline file"
    damaged_cache.write_bytes(journal.read_bytes() + b"X")
    refused_cache = run([exe, "--check-pipeline-file", damaged_cache, "--json"], env)
    journal_info = json.loads(refused_cache.stdout)
    assert refused_cache.returncode == 2 and journal_info["kind"] == "journal" and journal_info["rejected_records"] == 1, journal_info
    debug_png = (texture_dumps / "render_abc_2.png").read_bytes()
    explicit = texture_dumps / "render_abc_2_level0_layer0.png"
    assert explicit.read_bytes() == debug_png and startup.count("render_abc_2_level0_layer0: texture") == 1, startup
    assert startup.count("TOAD_RENDER_DUMP rejected entry") == 3, startup
    assert struct.unpack_from(">IIBB", debug_png, 16) == (64, 32, 8, 6), startup
    idat_size, = struct.unpack_from(">I", debug_png, 33)
    rgba = zlib.decompress(debug_png[41:41 + idat_size])
    stride = 64 * 4 + 1
    assert len(rgba) == stride * 32 and rgba[0] == 0 and abs(rgba[4] - 191) <= 1, startup
    assert rgba[8 * stride + 1 + 8 * 4:8 * stride + 5 + 8 * 4] == bytes((255, 255, 0, 255)), startup
    csv = timing.read_text(encoding="utf-8").splitlines()
    assert len(csv) == 7 and csv[0].startswith("frame,wall_ms,"), csv
    disabled = run([*command, "--gpu-timing", "off", f"--data-dir={profile}"], timing_env)
    assert disabled.returncode == 0 and "render timing frames" not in disabled.stderr and not inherited_path.exists(), disabled
    limited_dir = folder / "limited dumps"
    limited_dir.mkdir()
    limited_env = dict(timing_env, TOAD_RENDER_DUMP="abc@2", TOAD_RENDER_DUMP_BYTES="1", TOAD_RENDER_TRACE_DIR=str(limited_dir))
    limited = run([*command, "--gpu-timing", "off", f"--data-dir={profile}"], limited_env)
    assert limited.returncode == 0 and "exceed the per-present byte budget" in limited.stderr and not list(limited_dir.iterdir()), limited
    return 0


def main():
    exe = Path(sys.argv[1]).resolve()
    mode = sys.argv[2]
    env = {key: val for key, val in os.environ.items() if not key.upper().startswith(("TOAD_", "QILIN_"))}
    env["QILIN_NO_STOP_BOX"] = "1"  # (a box on the desktop would wait for somebody)
    env["SDL_AUDIO_DRIVER"] = "dummy"
    with tempfile.TemporaryDirectory(prefix="qilin-replay-") as tmp:
        folder = Path(tmp).resolve()
        game = folder / "fixture \u4fdd\u5b58"
        make_game(game)
        check_layout(exe, env, game)
        print("Checked both complete and truncated synthetic module layouts.")
        if mode in {"layout", "inspect"}:
            if mode == "layout":
                check_startup_options(exe, env, game, folder)
                print("Checked malformed launch options and a blocked headless data folder.")
            check_save_commands(exe, env, folder)
            check_settings_commands(exe, env, folder)
            check_profile_status(exe, env, folder)
            check_data_folder(exe, env, folder)
            check_controls(exe, env, folder)
            check_replay_script(exe, env, folder)
            check_pipeline_manifests(exe, env, folder, check_shader_pack(exe, env, folder))
            invalid = run([exe, "--list-devices", "bad", "--json"], env)
            assert invalid.returncode == 2 and "usage" in json.loads(invalid.stdout)["error"], invalid
            no_video = run([exe, "--list-devices", "monitor", "--json"], dict(env, SDL_VIDEO_DRIVER="qilin_unknown_backend"))
            assert no_video.returncode == 1 and "could not list displays" in json.loads(no_video.stdout)["error"], no_video
            video = run([exe, "--list-devices", "monitor", "--json"], dict(env, SDL_VIDEO_DRIVER="dummy"))
            displays = json.loads(video.stdout)
            assert video.returncode == 0 and displays["driver"] == "dummy", displays
            assert [display["name"] for display in displays["displays"]] == displays["devices"], displays
            primary, = (display for display in displays["displays"] if display["primary"])
            assert primary["content_scale_percent"] == 100, primary
            assert all(primary[key]["width"] > 0 and primary[key]["height"] > 0
                       for key in ("bounds", "usable_bounds", "desktop", "current")), primary
            display_guard = run([exe, "--list-devices=monitor", "--require", primary["name"], "--require-driver", "dummy", "--json"],
                                dict(env, SDL_VIDEO_DRIVER="dummy"))
            assert display_guard.returncode == 0 and json.loads(display_guard.stdout)["problems"] == [], display_guard
            display_miss = run([exe, "--list-devices", "monitor", "--require", "No Such Display", "--require-driver", "other", "--json"],
                               dict(env, SDL_VIDEO_DRIVER="dummy"))
            assert display_miss.returncode == 1 and len(json.loads(display_miss.stdout)["problems"]) == 2, display_miss
            sound = run([exe, "--list-devices", "sound", "--json"], env)
            listing = json.loads(sound.stdout)
            assert sound.returncode == 0 and listing["driver"] == "dummy", listing
            assert listing["automatic"]["name"] in listing["devices"], listing
            assert [device["name"] for device in listing["formats"]] == listing["devices"], listing
            for device in [listing["automatic"], *listing["formats"]]:
                assert all(device[field] > 0 for field in ("sample_rate", "channels", "period_frames")), listing
            actual = listing["formats"][0]
            sound_guard = [exe, "--list-devices=sound", "--require", actual["name"], "--require-channels", str(actual["channels"]), "--json"]
            matched = run([*sound_guard, "--require-rate", str(actual["sample_rate"])], env)
            assert matched.returncode == 0 and not json.loads(matched.stdout)["problems"], matched
            mismatched = run([*sound_guard, "--require-rate", "123"], env)
            assert mismatched.returncode == 1 and "requested format" in json.loads(mismatched.stdout)["problems"][0], mismatched
            bad_audio = run([exe, "--list-devices=sound", "--json"], dict(env, SDL_AUDIO_DRIVER="qilin_unknown_backend"))
            assert bad_audio.returncode == 1 and "could not list sound devices" in json.loads(bad_audio.stdout)["error"], bad_audio
            pads = run([exe, "--list-devices", "controller", "--json"], dict(env, SDL_VIDEO_DRIVER="qilin_unknown_backend"))
            controller_inventory = json.loads(pads.stdout)
            assert pads.returncode == 0 and controller_inventory["kind"] == "controller", pads
            assert controller_inventory["devices"] == [pad["name"] for pad in controller_inventory["controllers"]], pads
            pad_miss = run([exe, "--list-devices=controller", "--require", "No Such Gamepad", "--require-capability", "rumble", "--json"], env)
            assert pad_miss.returncode == 1 and "required device" in json.loads(pad_miss.stdout)["problems"][0], pad_miss
            mismatched = run([exe, "--list-devices=controller", "--require-capability", "unrecognized", "--json"], env)
            assert mismatched.returncode == 2 and "unknown controller capability" in json.loads(mismatched.stdout)["error"], mismatched
            return 0
        return check_replay(exe, env, game, folder)


if __name__ == "__main__":
    sys.exit(main())
