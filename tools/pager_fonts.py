#!/usr/bin/env python3
"""Generate and verify the Alma Pager LVGL fonts (reproducible pipeline).

Fonts (all 4 bpp, uncompressed, LVGL format, from Noto Sans SC Regular, SIL OFL 1.1):

  pager_font_16      body text: ASCII + the full GB2312 set (7445 code points)
                     + required CJK/full-width punctuation + best-effort extra
                     symbols + every character used by on-screen static strings.
                     Used for all dynamic text from Alma (titles, questions, replies).
  pager_font_24      headings: ASCII + characters of on-screen static strings only.
  pager_font_num_44  pairing code / big numbers: digits and a few separators.

Usage (from the repository root):

  python3 tools/pager_fonts.py generate   # download source font if needed, convert, check
  python3 tools/pager_fonts.py check      # verify the committed .c files only

`generate` needs Node.js (npx) for the pinned lv_font_conv; `check` only needs Python.
The source OTF is downloaded from a pinned commit and verified by SHA-256; it is
not committed (8 MB), see assets/README.md.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import subprocess
import sys
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FONT_DIR = ROOT / "assets" / "fonts"
SRC_FONT_REL = "assets/fonts/src/NotoSansSC-Regular.otf"
SRC_FONT_URL = (
    "https://raw.githubusercontent.com/notofonts/noto-cjk/"
    "165c01b46ea533872e002e0785ff17e44f6d97d8/Sans/SubsetOTF/SC/NotoSansSC-Regular.otf"
)
SRC_FONT_SHA256 = "faa6c9df652116dde789d351359f3d7e5d2285a2b2a1f04a2d7244df706d5ea9"
LV_FONT_CONV = "lv_font_conv@1.5.3"

# Files whose string literals are drawn on the LCD. Log strings (pager_ble.c,
# pager_audio.c, main.c, ...) never reach the screen, so they are deliberately
# excluded from the on-device subsets.
UI_SOURCES = (
    "main/pager_ui.c",
    "main/pager_app.c",
    "main/pager_proto.c",
)

# Punctuation the product spec requires the body font to cover, beyond GB2312.
# GB2312 maps 0xA1AA to U+2015 and 0xA1A4 to U+30FB in Python's codec, so the
# commonly used U+2014 EM DASH and U+00B7 MIDDLE DOT are listed explicitly.
REQUIRED_PUNCT = "，。！？：；“”‘’（）【】《》、…—·「」『』〈〉〔〕～￥％＃＠＆＊＋－＝"

# Best-effort extras: included when the source font has them, reported otherwise.
EXTRA_RANGES = (
    (0x00A0, 0x00FF),  # Latin-1 supplement (names, ©, ®, °, accented letters)
    (0x2010, 0x2027),  # general punctuation (dashes, quotes, bullet, ellipsis)
    (0x2030, 0x203B),  # per mille, primes, reference mark
    (0x20AC, 0x20AC),  # euro sign
    (0x2122, 0x2122),  # trade mark
    (0x2190, 0x2199),  # arrows
    (0x2460, 0x2473),  # circled numbers
    (0x25A0, 0x25FF),  # geometric shapes
    (0x2605, 0x2606),  # stars
    (0x2713, 0x2718),  # check / ballot marks
    (0x3000, 0x3017),  # CJK symbols and punctuation
    (0xFF01, 0xFF5E),  # full-width ASCII forms
    (0xFFFD, 0xFFFD),  # replacement character (renders as LVGL placeholder if absent)
)

NUMBER_CHARS = "0123456789 :/-"
# A code point deliberately NOT covered: proves the coverage check can fail.
KNOWN_MISSING = 0x9F98  # 龘, outside GB2312

FONTS = {
    "pager_font_16": 16,
    "pager_font_24": 24,
    "pager_font_num_44": 44,
}

GLYPH_RE = re.compile(r"/\* U\+([0-9A-F]{4,6}) ")


def gb2312_chars() -> set[str]:
    chars = set()
    for hi in range(0xA1, 0xF8):
        for lo in range(0xA1, 0xFF):
            try:
                chars.add(bytes([hi, lo]).decode("gb2312"))
            except UnicodeDecodeError:
                continue
    return chars


def ascii_chars() -> set[str]:
    return {chr(c) for c in range(0x20, 0x7F)}


def _decode_c_string(body: str) -> str:
    out = []
    i = 0
    while i < len(body):
        ch = body[i]
        if ch == "\\" and i + 1 < len(body):
            nxt = body[i + 1]
            simple = {"n": "\n", "t": "\t", "r": "\r", "\\": "\\", '"': '"', "'": "'", "0": "\0"}
            if nxt in simple:
                out.append(simple[nxt])
                i += 2
                continue
            if nxt == "x":
                m = re.match(r"[0-9A-Fa-f]{1,2}", body[i + 2:])
                if m:
                    out.append(chr(int(m.group(0), 16)))
                    i += 2 + len(m.group(0))
                    continue
            if nxt in "uU":
                n = 4 if nxt == "u" else 8
                out.append(chr(int(body[i + 2:i + 2 + n], 16)))
                i += 2 + n
                continue
            out.append(nxt)
            i += 2
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def string_literals(source: str) -> list[str]:
    """Return decoded C string literals, ignoring comments and char literals."""
    literals = []
    i = 0
    n = len(source)
    while i < n:
        if source.startswith("//", i):
            j = source.find("\n", i)
            i = n if j < 0 else j
        elif source.startswith("/*", i):
            j = source.find("*/", i + 2)
            i = n if j < 0 else j + 2
        elif source[i] == "'":
            j = i + 1
            while j < n and source[j] != "'":
                j += 2 if source[j] == "\\" else 1
            i = j + 1
        elif source[i] == '"':
            j = i + 1
            while j < n and source[j] != '"':
                j += 2 if source[j] == "\\" else 1
            literals.append(_decode_c_string(source[i + 1:j]))
            i = j + 1
        else:
            i += 1
    return literals


def static_ui_chars() -> set[str]:
    chars = set()
    for rel in UI_SOURCES:
        for lit in string_literals((ROOT / rel).read_text(encoding="utf-8")):
            chars.update(c for c in lit if ord(c) >= 0x20)
    return chars


def lvgl_text_sources() -> list[str]:
    """main/ files that set label text; each must be listed in UI_SOURCES."""
    found = []
    for path in sorted((ROOT / "main").glob("*.c")):
        if "lv_label_set_text" in path.read_text(encoding="utf-8"):
            found.append(path.relative_to(ROOT).as_posix())
    return found


def extra_chars() -> set[str]:
    return {chr(c) for lo, hi in EXTRA_RANGES for c in range(lo, hi + 1)}


def requested_sets() -> dict[str, set[str]]:
    static = static_ui_chars()
    body = ascii_chars() | gb2312_chars() | set(REQUIRED_PUNCT) | static | extra_chars()
    return {
        "pager_font_16": body,
        "pager_font_24": ascii_chars() | static,
        "pager_font_num_44": set(NUMBER_CHARS),
    }


def required_sets() -> dict[str, set[str]]:
    """What each font MUST contain (extras are best effort)."""
    static = static_ui_chars()
    return {
        "pager_font_16": ascii_chars() | gb2312_chars() | set(REQUIRED_PUNCT) | static,
        "pager_font_24": ascii_chars() | static,
        "pager_font_num_44": set(NUMBER_CHARS),
    }


def glyphs_in(c_file: Path) -> set[str]:
    text = c_file.read_text(encoding="utf-8")
    # Only the bitmap section carries one "/* U+XXXX" comment per glyph.
    return {chr(int(cp, 16)) for cp in GLYPH_RE.findall(text)}


def fmt(chars: set[str], limit: int = 20) -> str:
    items = sorted(chars)
    shown = " ".join(f"U+{ord(c):04X}" for c in items[:limit])
    return shown + (" ..." if len(items) > limit else "")


def check(verbose: bool = True) -> int:
    errors = []
    required = required_sets()
    for name in FONTS:
        path = FONT_DIR / f"{name}.c"
        if not path.is_file():
            errors.append(f"{path.relative_to(ROOT)} is missing; run `python3 tools/pager_fonts.py generate`")
            continue
        have = glyphs_in(path)
        missing = required[name] - have
        if missing:
            errors.append(f"{name}: {len(missing)} required code points missing: {fmt(missing)}")
        if verbose:
            print(f"{name}: {len(have)} glyphs, required {len(required[name])}, missing {len(missing)}")
    body = FONT_DIR / "pager_font_16.c"
    if body.is_file():
        have = glyphs_in(body)
        if chr(KNOWN_MISSING) in have:
            errors.append("pager_font_16 unexpectedly contains U+9F98; the negative control is invalid")
        skipped = extra_chars() - have
        if verbose and skipped:
            print(f"pager_font_16: best-effort extras absent from the source font "
                  f"(rendered as LVGL placeholder): {fmt(skipped, 40)}")
    unlisted = [p for p in lvgl_text_sources() if p not in UI_SOURCES]
    if unlisted:
        errors.append(f"files set LVGL label text but are not in UI_SOURCES: {unlisted}")
    for error in errors:
        print(f"ERROR: {error}", file=sys.stderr)
    if not errors and verbose:
        print("Font coverage: PASS")
    return 1 if errors else 0


def ensure_source_font() -> Path:
    path = ROOT / SRC_FONT_REL
    if not path.is_file():
        path.parent.mkdir(parents=True, exist_ok=True)
        print(f"downloading {SRC_FONT_URL}")
        tmp = path.with_suffix(".part")
        urllib.request.urlretrieve(SRC_FONT_URL, tmp)  # noqa: S310 - pinned https URL + hash check
        tmp.replace(path)
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    if digest != SRC_FONT_SHA256:
        raise SystemExit(f"source font hash mismatch: {digest} != {SRC_FONT_SHA256}")
    return path


def generate() -> int:
    ensure_source_font()
    conv = os.environ.get("LV_FONT_CONV")
    base = [conv] if conv else ["npx", "--yes", LV_FONT_CONV]
    for name, chars in requested_sets().items():
        symbols = "".join(sorted(chars))
        (FONT_DIR / f"{name}.txt").write_text(symbols + "\n", encoding="utf-8")
        cmd = base + [
            "--font", SRC_FONT_REL,
            "--symbols", symbols,
            "--size", str(FONTS[name]),
            "--bpp", "4",
            "--format", "lvgl",
            "--no-compress",
            "--lv-font-name", name,
            "--lv-include", "lvgl.h",
            "-o", f"assets/fonts/{name}.c",
        ]
        print(f"generating {name} ({len(chars)} requested code points)")
        subprocess.run(cmd, cwd=ROOT, check=True)
    return check()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=("generate", "check"))
    args = parser.parse_args()
    return generate() if args.command == "generate" else check()


if __name__ == "__main__":
    raise SystemExit(main())
