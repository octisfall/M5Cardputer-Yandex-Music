"""Run from firmware/cardputer after pio run -e music."""

import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from tools.compact_fonts import compact, read_font


def glyphs(font):
    # Traverse each lookup block independently, as M5GFX does for Unicode.
    result = {}
    pos = 23
    while font[pos + 1]:
        code, size = font[pos:pos + 2]
        result[code] = font[pos:pos + size]
        pos += size
    table = 23 + int.from_bytes(font[21:23], "big")
    block = table
    last = 255
    while last != 0xFFFF:
        step, end = struct.unpack_from(">HH", font, table)
        table += 4
        block += step
        pos = block
        while font[pos:pos + 2] != b"\0\0":
            code, size = struct.unpack_from(">HB", font, pos)
            if code > end:
                break
            assert last < code <= end and size >= 3
            result[code] = font[pos:pos + size]
            last = code
            pos += size
        assert last == end or end == 0xFFFF
        last = end
    assert pos == len(font) - 2
    return result


ui = {ord(c) for path in Path("src").glob("*.cpp") for c in path.read_text() if ord(c) >= 32}
image = Path(".pio/build/music/firmware.bin").read_bytes()
sources = Path(".pio/libdeps/music").glob("M5GFX*/src/lgfx/Fonts/efont/lgfx_efont_ja.c")
source = next(p for p in sources if "version=0.3.0" in (p.parents[4] / "library.properties").read_text())
pixels = 12
original = read_font(source.read_bytes(), pixels)
font = compact(original)
assert font in image and original not in image
assert original[1:23] == font[1:23]
expected = {c: g for c, g in glyphs(original).items() if not 0x3400 <= c <= 0x9FFF}
assert glyphs(font) == expected
assert ui <= expected.keys(), sorted(ui - expected.keys())
print("music", pixels, len(expected), "glyphs,", len(font), "bytes")
