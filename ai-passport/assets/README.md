<p align="right">
  <a href="README.zh_CN.md">简体中文</a> · <strong>English</strong>
</p>

# Assets

This directory stores reusable fonts, images, music, and sound effects, organized by asset type.

Keep each asset in the matching subdirectory and document its destination, naming, integration method, and source/license. Do not mix binary assets with Markdown documentation.

## Fonts

Store reusable font files and generated font sources in `fonts/`.

- Use descriptive names that include the family, weight, size, and format when relevant.
- Document the source, license, character range, conversion command, and expected destination.
- Check Flash and internal-RAM impact before adding a font; the ESP32-C3 has no PSRAM.
- Do not commit fonts whose license does not permit redistribution.

| File | Content | Source/license and conversion |
| --- | --- | --- |
| [`fonts/NotoSansCJKsc-Regular.otf`](fonts/NotoSansCJKsc-Regular.otf) | Noto Sans CJK SC Regular, full OTF (16.4 MB) | Google `noto-cjk` project, SIL Open Font License 1.1. Source: `https://cdn.jsdelivr.net/gh/googlefonts/noto-cjk@main/Sans/OTF/SimplifiedChinese/NotoSansCJKsc-Regular.otf` |
| [`fonts/app_font_sc_16.c`](fonts/app_font_sc_16.c) | LVGL 9 font, 16 px, bpp 4, uncompressed, 3870 glyphs; built-in fallback `lv_font_montserrat_14`; used by the child-companion UI (`main/companion_ui.c`) | Generated with `lv_font_conv` (npx): `lv_font_conv --font assets/fonts/NotoSansCJKsc-Regular.otf --size 16 --bpp 4 --format lvgl --no-compress --lv-include lvgl.h --lv-font-name app_font_sc_16 --lv-fallback lv_font_montserrat_14 --symbols <charset> -o assets/fonts/app_font_sc_16.c` |
| [`fonts/app_font_sc_16.charset.txt`](fonts/app_font_sc_16.charset.txt) | Character inventory for the conversion above: ASCII 0x20–0x7F + GB2312 level-1 (3755 chars) + every CJK character used in `main/companion_*.c` + common CJK punctuation | One character per line; `tests/test_font_charset.py` asserts UI source text stays covered |

## Images

Store reusable source images and generated display assets in `images/`.

| File | Dimensions and format | Use and source |
| --- | --- | --- |
| [`images/home.jpg`](images/home.jpg) | 3840 × 2160, JPEG | Product hero image embedded in both project README files to foreground AI Passport and its open, maker-oriented identity. |
| [`images/readme-hardware-specs.png`](images/readme-hardware-specs.png) | 2172 × 724, PNG RGBA | Optional technical infographic retained as a reference asset; it is no longer used as the homepage hero. Generated for this repository with the built-in image generation tool on 2026-09-17; the six labels and values were checked against the documented hardware contract. |
| [`images/logo-wordmark.png`](images/logo-wordmark.png) | 1648 × 336, PNG RGBA | Transparent black wordmark extracted from the repository's original `images/logo.png`; embedded in both project README files for light backgrounds. |
| [`images/logo-wordmark-dark.png`](images/logo-wordmark-dark.png) | 1648 × 336, PNG RGBA | White version of the extracted wordmark, used by the README `<picture>` element when GitHub is in dark mode. |

- Use descriptive names and document dimensions, pixel format, conversion steps, and destination.
- Prefer formats suitable for the 240 × 320 RGB565 display and account for Flash and internal RAM.
- Preserve editable sources where licensing permits, and record the source and license.
- Never commit device QR secrets, credentials, or personal data in images.

## Music and sound effects

Store reusable music and sound-effect sources in `music/`.

- Document the source, license, sample rate, bit depth, channels, conversion command, and destination.
- Prefer 16 kHz, 16-bit mono PCM when it matches the current BSP audio path.
- Check Flash and internal-RAM cost before embedding audio; stream or chunk long recordings.
- Do not commit media without redistribution permission.
