"""Wait for SD programming to finish after an SPI multi-block write."""

from pathlib import Path

Import("env")


def patch_sd_spi(build_env, node):
    source = Path(node.srcnode().get_abspath())
    original = source.read_text()
    stop = "                sdStop(pdrv);\n"
    deselect = "                sdDeselectCard(pdrv);\n"
    sequence = stop + deselect
    if original.count(sequence) != 1:
        raise RuntimeError("Review the SD SPI multi-block write sequence in this Arduino SDK")
    wait = (
        "                // Clock the response delay before checking post-stop busy.\n"
        "                card->spi->transfer(0xFF);\n"
        "                if (!sdWait(pdrv, 500)) {\n"
        "                    sdDeselectCard(pdrv);\n"
        "                    return false;\n"
        "                }\n"
    )
    patched = original.replace(sequence, stop + wait + deselect)
    target = Path(build_env.subst("$BUILD_DIR")) / "patched" / source.name
    target.parent.mkdir(parents=True, exist_ok=True)
    if not target.exists() or target.read_text() != patched:
        target.write_text(patched)
    return build_env.File(str(target))


env.AddBuildMiddleware(patch_sd_spi, "*/SD/src/sd_diskio.cpp")
