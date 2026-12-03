#!/usr/bin/env python3
"""
Generate a compact fixed-size 16x16 Korean (Hangul) + Jamo bitmap font binary
for Prodigy Sticky SD card sideloading (/prodigy/fonts/hangul_16.bin).

Binary format ("PSF1" header, 16 bytes):
  0..3   : Magic "PSF1"
  4..5   : uint16 width  (16)
  6..7   : uint16 height (16)
  8..11  : uint32 jamo_start (0x3131)  count=94  (0x3131..0x318E)
  12..15 : uint32 syl_start  (0xAC00)  count=11172 (0xAC00..0xD7A3)
Payload:
  - 94 glyphs * 32 bytes (16x16 1-bit MSB-first)
  - 11172 glyphs * 32 bytes (16x16 1-bit MSB-first)
Total file size: ~360 KB (trivial on 16GB microSD, instant O(1) seek or PSRAM load!)

Usage:
  python3 tools/gen_korean_font.py [path/to/Korean.ttf] [output.bin]
"""

import os
import struct
import sys
from PIL import Image, ImageDraw, ImageFont

DEFAULT_FONTS = [
    "/System/Library/Fonts/AppleSDGothicNeo.ttc",
    "/System/Library/Fonts/Supplemental/AppleGothic.ttf",
    "/Library/Fonts/NanumGothic.ttf",
    "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
]

JAMO_START = 0x3131
JAMO_COUNT = 94      # 0x3131 .. 0x318E
SYL_START = 0xAC00
SYL_COUNT = 11172    # 0xAC00 .. 0xD7A3


def find_font(arg: str | None) -> str:
    if arg and os.path.exists(arg):
        return arg
    for path in DEFAULT_FONTS:
        if os.path.exists(path):
            return path
    raise SystemExit("No Korean TTF/TTC font found. Pass font path as arg 1.")


def render_glyph_16x16(font: ImageFont.FreeTypeFont, ch: str) -> bytes:
    img = Image.new("L", (16, 16), 255)
    draw = ImageDraw.Draw(img)
    bbox = draw.textbbox((0, 0), ch, font=font)
    w = bbox[2] - bbox[0]
    h = bbox[3] - bbox[1]
    x = (16 - w) // 2 - bbox[0]
    y = (16 - h) // 2 - bbox[1]
    draw.text((x, y), ch, fill=0, font=font)
    out = bytearray(32)
    px = img.load()
    for row in range(16):
        b0 = 0
        b1 = 0
        for col in range(8):
            if px[col, row] < 160:
                b0 |= (0x80 >> col)
        for col in range(8):
            if px[col + 8, row] < 160:
                b1 |= (0x80 >> col)
        out[row * 2] = b0
        out[row * 2 + 1] = b1
    return bytes(out)


def main():
    font_path = find_font(sys.argv[1] if len(sys.argv) > 1 else None)
    out_path = sys.argv[2] if len(sys.argv) > 2 else "hangul_16.bin"
    print(f"Font: {font_path}")
    font = ImageFont.truetype(font_path, 14)

    with open(out_path, "wb") as f:
        f.write(struct.pack("<4sHHII", b"PSF1", 16, 16, JAMO_START, SYL_START))
        for cp in range(JAMO_START, JAMO_START + JAMO_COUNT):
            f.write(render_glyph_16x16(font, chr(cp)))
        for cp in range(SYL_START, SYL_START + SYL_COUNT):
            f.write(render_glyph_16x16(font, chr(cp)))

    size = os.path.getsize(out_path)
    print(f"Wrote {out_path} ({size:,} bytes, {JAMO_COUNT + SYL_COUNT} glyphs)")


if __name__ == "__main__":
    main()
