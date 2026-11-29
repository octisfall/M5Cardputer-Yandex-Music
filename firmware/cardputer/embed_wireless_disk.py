"""Embed the local file manager as a compressed HTTP response."""

import gzip
from pathlib import Path

Import("env")

project = Path(env.subst("$PROJECT_DIR"))
build = Path(env.subst("$BUILD_DIR"))
source = project / "assets" / "wireless_disk.html"
target = build / "wireless_disk_page.h"

compressed = gzip.compress(source.read_bytes(), compresslevel=9, mtime=0)
rows = (compressed[start:start + 16] for start in range(0, len(compressed), 16))
data = "\n".join("    " + "".join(f"0x{byte:02x}, " for byte in row).rstrip() for row in rows)
header = f"#pragma once\n\nconstexpr unsigned char WirelessDiskPage[] = {{\n{data}\n}};\n"

build.mkdir(parents=True, exist_ok=True)
if not target.exists() or target.read_text() != header:
    target.write_text(header)
env.Append(CPPPATH=[str(build)])
