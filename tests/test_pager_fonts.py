#!/usr/bin/env python3
"""Glyph coverage of the committed Alma Pager fonts (compiling is not proof).

Checks, against the generated assets/fonts/pager_font_*.c glyph tables:
- the body font covers ASCII, the full GB2312 set, the required CJK/full-width
  punctuation and every character of every on-screen static string;
- the heading font covers every on-screen static string;
- a known-absent code point is really absent (negative control);
- every main/ file that sets LVGL label text is part of the scanned UI sources;
- LVGL is configured for UTF-8 with visible placeholders for missing glyphs.
"""

from __future__ import annotations

import importlib.util
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("pager_fonts", ROOT / "tools" / "pager_fonts.py")
pager_fonts = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(pager_fonts)


class PagerFontCoverageTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.glyphs = {
            name: pager_fonts.glyphs_in(ROOT / "assets" / "fonts" / f"{name}.c")
            for name in pager_fonts.FONTS
        }

    def test_gb2312_is_complete_in_body_font(self) -> None:
        gb = pager_fonts.gb2312_chars()
        self.assertEqual(len(gb), 7445)
        missing = gb - self.glyphs["pager_font_16"]
        self.assertFalse(missing, f"GB2312 code points missing: {pager_fonts.fmt(missing)}")

    def test_ascii_and_required_punctuation(self) -> None:
        body = self.glyphs["pager_font_16"]
        for ch in pager_fonts.ascii_chars() | set(pager_fonts.REQUIRED_PUNCT):
            self.assertIn(ch, body, f"U+{ord(ch):04X} missing from body font")
        # The punctuation list named in the product requirements, verbatim.
        for ch in "，。！？：；“”‘’（）【】《》、…—·":
            self.assertIn(ch, body)

    def test_static_ui_strings_are_covered_by_both_fonts(self) -> None:
        static = pager_fonts.static_ui_chars()
        # Sanity: the extractor really sees the UI strings (guards against a vacuous pass).
        for sample in ("允许一次", "按住", "在 Mac 弹窗中输入此配对码", "未配对", "等待连接",
                       "Alma 离线", "忘记配对", "拒绝回答", "已发送到"):
            for ch in sample:
                self.assertIn(ch, static)
        for name in ("pager_font_16", "pager_font_24"):
            missing = static - self.glyphs[name]
            self.assertFalse(missing, f"{name} lacks static UI chars: {pager_fonts.fmt(missing)}")

    def test_negative_control(self) -> None:
        self.assertNotIn(chr(pager_fonts.KNOWN_MISSING), self.glyphs["pager_font_16"])
        self.assertNotIn("中", self.glyphs["pager_font_num_44"])

    def test_extractor_ignores_comments_and_char_literals(self) -> None:
        src = '/* "注释" */ // "也是注释"\nchar c = \'"\'; const char *s = "真\\"的\\n";'
        self.assertEqual(pager_fonts.string_literals(src), ['真"的\n'])

    def test_all_label_writers_are_scanned(self) -> None:
        for rel in pager_fonts.lvgl_text_sources():
            self.assertIn(rel, pager_fonts.UI_SOURCES)

    def test_lvgl_text_config(self) -> None:
        defaults = (ROOT / "sdkconfig.defaults").read_text(encoding="utf-8")
        for line in (
            "CONFIG_LV_TXT_ENC_UTF8=y",
            "CONFIG_LV_USE_FONT_PLACEHOLDER=y",
            "CONFIG_LV_FONT_MONTSERRAT_16=y",
        ):
            self.assertIn(line, defaults.splitlines())

    def test_check_command_passes(self) -> None:
        self.assertEqual(pager_fonts.check(verbose=False), 0)


if __name__ == "__main__":
    unittest.main()
