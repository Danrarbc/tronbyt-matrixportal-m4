# PlatformIO post-build step: combine bootloader, partition table, boot_app0
# and the application into one image that is written at flash offset 0, the
# same layout as Adafruit's NINA_ADAFRUIT-esp32-*.bin releases. Pure Python;
# it does not call esptool.
Import("env")  # noqa: F821  (provided by SCons)

import os


def _offset(value):
    return int(value, 0) if isinstance(value, str) else int(value)


def merge_bin(source, target, env):
    images = []
    for offset, path in env.get("FLASH_EXTRA_IMAGES", []):
        images.append((_offset(offset), env.subst(path)))
    app_offset = _offset(env.get("ESP32_APP_OFFSET", "0x10000"))
    images.append((app_offset, target[0].get_abspath()))
    images.sort()

    end = 0
    blobs = []
    for offset, path in images:
        if not os.path.isfile(path):
            print("merge_bin: missing %s, skipping merged image" % path)
            return
        with open(path, "rb") as handle:
            data = handle.read()
        blobs.append((offset, data))
        end = max(end, offset + len(data))

    merged = bytearray(b"\xff" * end)
    for offset, data in blobs:
        merged[offset:offset + len(data)] = data

    out = os.path.join(env.subst("$BUILD_DIR"), "tronbyt-airlift-merged.bin")
    with open(out, "wb") as handle:
        handle.write(merged)
    print("merge_bin: wrote %s (%d bytes)" % (out, len(merged)))
    for offset, path in images:
        print("  0x%06x  %s" % (offset, os.path.basename(path)))


env.AddPostAction("$BUILD_DIR/${PROGNAME}.bin", merge_bin)  # noqa: F821
