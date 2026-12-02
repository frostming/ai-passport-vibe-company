<p align="right">
  <a href="README.zh_CN.md">简体中文</a> · <strong>English</strong>
</p>

# Assets

This directory stores reusable fonts, images, music, sound effects, and battery profiles, organized by asset type.

Keep each asset in the matching subdirectory and document its destination, naming, integration method, and source/license. Do not mix binary assets with Markdown documentation.

## Fonts

Store reusable font files and generated font sources in `fonts/`.

- Use descriptive names that include the family, weight, size, and format when relevant.
- Document the source, license, character range, conversion command, and expected destination.
- Check Flash and internal-RAM impact before adding a font; the ESP32-C3 has no PSRAM.
- Do not commit fonts whose license does not permit redistribution.

### Alma Pager fonts

The Alma Pager application compiles three LVGL bitmap fonts (4 bpp, uncompressed,
LVGL 9.5 format) generated from **Noto Sans SC Regular** (Noto CJK, SIL Open Font
License 1.1, see [`fonts/LICENSE-NotoSansCJK-OFL.txt`](fonts/LICENSE-NotoSansCJK-OFL.txt)):

| File | Size | Character set | Use |
| --- | --- | --- | --- |
| [`fonts/pager_font_16.c`](fonts/pager_font_16.c) | 16 px | Printable ASCII, the full GB2312 set (7445 code points), required CJK/full-width punctuation, best-effort extra symbols, and every on-screen static string: 7685 glyphs, about 0.95 MB of Flash | All body text, including dynamic text from Alma |
| [`fonts/pager_font_24.c`](fonts/pager_font_24.c) | 24 px | Printable ASCII and the characters of on-screen static strings (318 glyphs) | Static headings only; falls back to the 16 px font |
| [`fonts/pager_font_num_44.c`](fonts/pager_font_num_44.c) | 44 px | `0-9 :/-` | Pairing code |

The requested character lists are versioned next to each font as
`fonts/pager_font_*.txt`. Generation is reproducible with
`python3 tools/pager_fonts.py generate`: it downloads the source OTF from the pinned
commit `165c01b46ea533872e002e0785ff17e44f6d97d8` of `notofonts/noto-cjk`
(`Sans/SubsetOTF/SC/NotoSansSC-Regular.otf`), verifies SHA-256
`faa6c9df652116dde789d351359f3d7e5d2285a2b2a1f04a2d7244df706d5ea9`, stores it in the
Git-ignored `fonts/src/`, and runs `lv_font_conv@1.5.3` with
`--bpp 4 --format lvgl --no-compress`. The source OTF (8 MB) is not committed.

`python3 tools/pager_fonts.py check` (also run by `tests/test_pager_fonts.py` in the
static gate) verifies the committed glyph tables. Code points not present in the source
font (for example U+FFFD and emoji) render as LVGL's visible placeholder box.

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

## Battery profiles

[`battery/wanli-500mah-profile2-xil40x-20261020.txt`](battery/wanli-500mah-profile2-xil40x-20261020.txt)
contains the supplied CW2017 profile for the Wanli New Energy 500 mAh cell
(profile2, XIL40X, 2026-10-20). It is an unchanged copy of the project-supplied
file, retained at the maintainer's request for this firmware update. Its
original filename is recorded in the paired Chinese document. No separate
license was included in the supplied file.

The format is 80 lines of two hexadecimal digits, one byte per line in register
order. The BSP embeds those bytes in `components/bsp/src/bsp_battery.c`; the
host gate checks the source file and initializer for an exact match. Text-file
SHA-256: `7ea96eba4634f4495a37c25ffacd54c1deaa0693b162c892d671a2ba68460919`.
Decoded 80-byte SHA-256:
`fa7365671093ef449c5bdcfb4adb279e3d275f888109f50b6b2f21e9b96220d5`.
This is a fuel-gauge profile, not a charging configuration or a generic profile
for every 500 mAh cell; see the [hardware guide](../docs/hardware-design/AI_HARDWARE_DEVELOPMENT_GUIDE.md#9-cw2017-fuel-gauge).
