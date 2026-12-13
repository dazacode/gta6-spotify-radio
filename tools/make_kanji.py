"""Packs kanji readings from the Unicode Han Database (Unihan_Readings.txt) into assets/kanji.txt for the radio
wheel's Latin text (src/romanize.cpp). Unihan is (c) Unicode, Inc., under the Unicode License (see THIRD_PARTY.md).

    python tools/make_kanji.py path/to/Unihan_Readings.txt

One line per character: hex code point, TAB, Japanese on reading (hiragana, the first), TAB, Japanese kun readings
(hiragana, up to four, space separated, in Unihan's order), TAB, Mandarin (pinyin without tone marks).
"""
import sys
import unicodedata
from pathlib import Path


def kata_to_hira(s):
    return "".join(chr(ord(c) - 0x60) if 0x30A1 <= ord(c) <= 0x30F6 else c for c in s)


def strip_tones(p):
    out = []
    for ch in unicodedata.normalize("NFD", p):
        if unicodedata.category(ch) == "Mn":
            if ch == "̈":  # ü -> v, as pinyin input does
                if out and out[-1] == "u":
                    out[-1] = "v"
            continue
        out.append(ch)
    return "".join(out)


def main():
    src = Path(sys.argv[1])
    rows = {}
    for line in src.read_text(encoding="utf-8").splitlines():
        if not line.startswith("U+"):
            continue
        cp, field, value = line.split("\t", 2)
        cp = int(cp[2:], 16)
        if not (0x3400 <= cp <= 0x9FFF or 0xF900 <= cp <= 0xFAFF):
            continue
        r = rows.setdefault(cp, {"on": "", "kun": [], "py": ""})
        if field == "kJapanese":
            parts = value.split()
            ons = [p for p in parts if any(0x30A0 <= ord(c) <= 0x30FF for c in p)]
            kuns = [p for p in parts if all(0x3040 <= ord(c) <= 0x309F for c in p)]
            if ons:
                r["on"] = kata_to_hira(ons[0])
            r["kun"] = kuns[:4]
        elif field == "kMandarin":
            r["py"] = strip_tones(value.split()[0])
    out = Path(__file__).resolve().parent.parent / "assets" / "kanji.txt"
    lines = []
    for cp in sorted(rows):
        r = rows[cp]
        if not (r["on"] or r["kun"] or r["py"]):
            continue
        lines.append(f"{cp:x}\t{r['on']}\t{' '.join(r['kun'])}\t{r['py']}")
    out.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    print(f"{len(lines)} characters, {out.stat().st_size} bytes -> {out}")


if __name__ == "__main__":
    main()
