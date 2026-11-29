#!/usr/bin/env python3
"""Font charset coverage: every CJK/fullwidth character used by companion UI
source strings must exist in the generated font's charset inventory
(assets/fonts/app_font_sc_16.charset.txt). Prevents missing-glyph regressions
when UI text changes."""

from pathlib import Path
import glob
import re
import unittest


ROOT = Path(__file__).resolve().parents[1]
CHARSET = ROOT / "assets" / "fonts" / "app_font_sc_16.charset.txt"

# 与生成脚本同一判定:CJK 统一表意文字、CJK 标点、全角形式、省略号/破折号。
def is_cjk_related(ch: str) -> bool:
    cp = ord(ch)
    return (
        0x3400 <= cp <= 0x9FFF
        or 0x3000 <= cp <= 0x303F
        or 0xFF00 <= cp <= 0xFFEF
        or cp in (0x2026, 0x2014)
    )


def source_chars() -> set[str]:
    """C 源码同时存在原始 UTF-8 字面量与 \\xNN 转义两种写法,先还原转义再过滤。"""
    found: set[str] = set()
    for path in glob.glob(str(ROOT / "main" / "companion_*.c")):
        raw = Path(path).read_bytes()
        data = re.sub(rb"\\x([0-9A-Fa-f]{2})", lambda m: bytes([int(m.group(1), 16)]), raw)
        text = data.decode("utf-8", errors="ignore")
        found |= {ch for ch in text if is_cjk_related(ch)}
    return found


class FontCharsetTest(unittest.TestCase):
    def test_charset_file_covers_all_source_text(self) -> None:
        charset = set(CHARSET.read_text(encoding="utf-8").splitlines())
        self.assertGreater(len(charset), 3000)  # GB2312 一级字库量级
        missing = sorted(ch for ch in source_chars() if ch not in charset)
        self.assertEqual(
            [], [f"U+{ord(ch):04X} {ch}" for ch in missing],
            "UI 源码字符未纳入字体子集,请重新生成 assets/fonts/app_font_sc_16.c",
        )


if __name__ == "__main__":
    unittest.main()
