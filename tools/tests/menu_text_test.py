#!/usr/bin/env python3
"""The settings menu's texts against runtime/settings/src/menu_phrases.inc: every text the menu says has its line there,
every line is still said, and a line's languages keep its placeholders and stay within the letters of the menu's font.
`--list` prints the texts without a line, one JSON string each."""
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SETTINGS = ROOT / "runtime/settings/src"
LITERAL = r'"(?:[^"\\]|\\.)*"'
STRING = rf'{LITERAL}(?:\s*{LITERAL})*'
LANGUAGES = 11
OWN_FONT = 6  # the first so many have the letters of the menu's own font
PLACES = re.compile(r"%(?:%|[-+0-9.*]*[a-z])|\{\d\}")


def text_of(literals: str) -> str:
    return "".join(json.loads(part) for part in re.findall(LITERAL, literals))


def said() -> set[str]:
    menu = (SETTINGS / "menu.cpp").read_text(encoding="utf-8")
    found = set()
    for call in ("L", "F", "tr", "filled", "percent", "choice", "tooltip", "select_pad", "button_choice", "explained", "device_choice", "tick_box", "choice_box", "wide_button", "part"):
        found |= {text_of(m) for m in re.findall(rf"\b{call}\(\s*({STRING})", menu)}
    found |= {text_of(m) for m in re.findall(rf"\bdevice_choice\({STRING}, [\w.]+, ({STRING})", menu)}
    # What load_settings found wrong with the file ("  {0}": the lines themselves).
    settings = (SETTINGS / "settings.cpp").read_text(encoding="utf-8")
    found |= {text_of(m) for m in re.findall(rf"problems\.push_back\(\{{({STRING})", settings)}
    # confirmed(L(title), question): the question is its second.
    found |= {text_of(m) for m in re.findall(rf"\bconfirmed\(L\({STRING}\),\s*({STRING})", menu)}
    for names in re.findall(r"std::array<const char\*, \d+> \w+ = \{([^;]*)\};", menu):
        found |= {text_of(m) for m in re.findall(LITERAL, names)}
    found |= {text_of(m) for m in re.findall(rf"constexpr const char\* k(?:Hint|CloseLabel) = ({STRING});", menu)}
    controls = (SETTINGS / "controls.cpp").read_text(encoding="utf-8")
    labels = controls.split("kControlLabels[kControlCount] = {", 1)[1].split("};", 1)[0]
    found |= {text_of(m) for m in re.findall(LITERAL, labels)}
    mouse = controls.split("kMouseNames[] = {", 1)[1].split("};", 1)[0]
    found |= {text_of(m) for m in re.findall(rf"({LITERAL})\}}", mouse)}
    apply = (SETTINGS / "apply.cpp").read_text(encoding="utf-8")
    found |= {text_of(m) for m in re.findall(rf"r\.push_back\(({STRING})\)", apply)}
    # What is said outside the menu: the host loop's banners and screenshots, the question about a save found.
    loop = (ROOT / "runtime/src/host_loop.cpp").read_text(encoding="utf-8")
    ask = (ROOT / "runtime/save/src/ask_sdl.cpp").read_text(encoding="utf-8")
    found_saves = (ROOT / "runtime/save/src/import.cpp").read_text(encoding="utf-8")  # (Found::label's words)
    for text, pattern in ((found_saves, r"\bword\("), (found_saves, r"\bmake_found\("), (loop, r"settings::filled\("), (loop, r"settings::tr\("), (loop, r"report_screenshot\(\{"), (loop, r"\breturn \{"),
                          (ask, r"\bsay\(")):
        found |= {text_of(m) for m in re.findall(rf"{pattern}\s*({STRING})", text)}
    # What the game's own calls tell the player (player_notices.hpp).
    for name in ("hle_fs", "hle_system"):
        text = (ROOT / f"runtime/src/{name}.cpp").read_text(encoding="utf-8")
        found |= {text_of(m) for m in re.findall(rf"\btell_player\(({STRING})", text)}
    found.add("The computer's language")  # the only one of kLanguages that isn't a language's own name
    return found


def table() -> list[list[str]]:
    text = (SETTINGS / "menu_phrases.inc").read_text(encoding="utf-8")
    text = re.sub(r"^\s*//.*$", "", text, flags=re.M)
    rows = []
    for row in re.findall(rf"\{{({STRING}(?:\s*,\s*{STRING})*)\}},", text):
        rows.append([text_of(m) for m in re.findall(STRING, row)])
    return rows


def main() -> int:
    everything, rows = said(), table()
    # Button letters, sizes and marks are the same everywhere.
    wanted = {t for t in everything if re.search(r"[A-Za-z]{3}", PLACES.sub("", t))}
    known = [row[0] for row in rows]
    missing = sorted(wanted - set(known))
    if "--list" in sys.argv:
        for text in missing:
            print(json.dumps(text, ensure_ascii=False))
        return 0
    wrong = [f"no line for {text!r}" for text in missing]
    wrong += [f"nobody says {text!r}" for text in sorted(set(known) - everything)]
    wrong += [f"two lines for {text!r}" for text in sorted({t for t in known if known.count(t) > 1})]
    for row in rows:
        if len(row) != 1 + LANGUAGES or not all(row):
            wrong.append(f"{row[0]!r}: {len(row) - 1} languages")
        for at, text in enumerate(row):
            places = PLACES.findall(text)
            if (places if "{" not in row[0] else sorted(places)) != PLACES.findall(row[0]):
                wrong.append(f"{text!r}: other placeholders than {row[0]!r}")
            if at <= OWN_FONT and any(ord(ch) > 0xFF for ch in text):
                wrong.append(f"{text!r}: a letter the menu's font lacks")
            if "##" in text:
                wrong.append(f"{text!r}: ## is ImGui's")
    for line in wrong:
        print(line)
    print(f"{len(rows)} texts in {LANGUAGES} languages")
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
