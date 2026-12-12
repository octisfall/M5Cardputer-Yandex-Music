"""Subset M5GFX's Japanese U8g2 fonts without changing their glyph metrics."""

import codecs
import re
import struct
from pathlib import Path


def compact(font):
    # Keep the header, Latin-1 glyphs and their offsets intact. The first
    # Unicode lookup entry points past the table to the first glyph.
    start = 23 + int.from_bytes(font[21:23], "big")
    pos = start + int.from_bytes(font[start:start + 2], "big")
    glyphs = []
    removed = 0
    while font[pos:pos + 2] != b"\0\0":
        code, size = struct.unpack_from(">HB", font, pos)
        if size < 3 or pos + size > len(font):
            raise ValueError("Invalid U8g2 glyph length")
        if 0x3400 <= code <= 0x9FFF:
            removed += 1
        else:
            glyphs.append((code, font[pos:pos + size]))
        pos += size
    if not removed or not glyphs or pos + 2 != len(font):
        raise ValueError("Unexpected M5GFX font layout")

    # M5GFX adds the relative offsets until the block covers the requested code.
    blocks = [glyphs[i:i + 32] for i in range(0, len(glyphs), 32)]
    offset = 4 * len(blocks)
    result = bytearray(font[:start])
    result[0] = (result[0] - removed) & 255
    for i, block in enumerate(blocks):
        last = block[-1][0] if i + 1 < len(blocks) else 0xFFFF
        result.extend(struct.pack(">HH", offset, last))
        offset = sum(len(data) for _, data in block)
    return bytes(result) + b"".join(data for _, data in glyphs) + b"\0\0"


def read_font(source, pixels):
    pattern = rb'lgfx_efont_ja_%d\[(\d+)\]\s*=\s*((?:"[^"]+"\s*)+);' % pixels
    match = re.search(pattern, source)
    if not match:
        raise ValueError(f"Missing M5GFX efontJA_{pixels}")
    chunks = re.findall(rb'"([^"]+)"', match[2])
    font = codecs.escape_decode(b"".join(chunks))[0] + b"\0"
    if len(font) != int(match[1]):
        raise ValueError(f"Unexpected efontJA_{pixels} encoding")
    return font


def compact_fonts(build_env, node):
    source = Path(node.srcnode().get_abspath())
    original = source.read_bytes()
    lines = ["/* " + source.with_name("COPYRIGHT.txt").read_text() + " */", "#include <stdint.h>"]
    for pixels in (10, 12, 14):
        font = compact(read_font(original, pixels))
        lines.append(f"const uint8_t lgfx_efont_ja_{pixels}[] = {{")
        lines.extend(", ".join(map(str, font[i:i + 24])) + "," for i in range(0, len(font), 24))
        lines.append("};")
    target = Path(build_env.subst("$BUILD_DIR")) / "patched" / source.name
    target.parent.mkdir(parents=True, exist_ok=True)
    data = "\n".join(lines) + "\n"
    if not target.exists() or target.read_text() != data:
        target.write_text(data)
    return build_env.File(str(target))


if "Import" in globals():
    Import("env")
    env.AddBuildMiddleware(compact_fonts, "*/Fonts/efont/lgfx_efont_ja.c")
