# Fails the build if firmware.bin won't fit a Launcher slot. PlatformIO's own size check counts
# less than the .bin that gets written, so an image it passes can still spill into the next slot.
Import("env")

SLOT = 0x160000


def check(source, target, env):
    import os
    size = os.path.getsize(str(target[0]))
    print(f"firmware.bin is {size} bytes, slot is {SLOT} ({SLOT - size} spare)")
    if size > SLOT:
        raise SystemExit(f"firmware.bin is {size - SLOT} bytes too big for a Launcher slot")


env.AddPostAction("$BUILD_DIR/${PROGNAME}.bin", check)
