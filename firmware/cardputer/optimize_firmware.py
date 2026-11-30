"""Fit the firmware in the Cardputer's 0x190000-byte Hermes slot."""

from pathlib import Path

Import("env")

# Arduino's ESP32 build disables LTO at link time by default.
env.ProcessUnFlags("-fno-lto")
env.Append(LINKFLAGS=["-flto=4", "-fuse-linker-plugin", "-Os"])
ar = env.subst("$AR")
if ar.endswith("-ar"):
    env.Replace(AR=ar[:-2] + "gcc-ar", RANLIB=ar[:-2] + "gcc-ranlib")


def check_slot_size(target, source, env):
    used = Path(str(target[0])).stat().st_size
    # The default slot is the Cardputer's 0x190000-byte Hermes slot; an env may
    # declare its own with custom_slot_size.
    slot = int(env.GetProjectOption("custom_slot_size", "0x190000"), 16)
    if used > slot:
        print(f"Image is {used - slot} bytes over the {slot}-byte slot.")
        return 1
    print(f"Image: {used} bytes, {slot - used} bytes free in slot.")
    return 0


env.AddPostAction("$BUILD_DIR/${PROGNAME}.bin", check_slot_size)
