#!/usr/bin/env python3
"""Build credential-free release images for the dual-chip firmware.

    python3 scripts/build_release.py            (from the repository root)

Builds, in separate build directories (your normal .pio builds are left
alone) and with -DTRONBYT_NO_SECRETS so esp32/src/secrets.h is never
compiled in:

  releases/<version>/tronbyt-m4-esp32-<version>.bin        ESP32 merged image, write at offset 0
                                                           (first install; erases saved settings)
  releases/<version>/tronbyt-m4-esp32-app-<version>.bin    ESP32 application with the SAMD51 firmware
                                                           inside: the over-the-air update file for
                                                           both chips (boards on 0.5.0+)
  releases/<version>/tronbyt-m4-samd51-<version>.uf2       SAMD51 display firmware with the built-in
                                                           ESP32 bridge (drag onto MATRIXBOOT)
  releases/<version>/tronbyt-m4-passthrough-<version>.uf2  standalone USB <-> ESP32 bridge (fallback)
  releases/<version>/SHA256SUMS

--build N overrides FW_BUILD and writes to releases/<version>-build<N>/, to
test an over-the-air update without changing the version. With --crash-test
as well, the ESP32 crashes 10 s after booting the update, to test that the
board goes back to its previous version (never publish that one).

UF2: family 0x55114460 (SAMD51), base address 0x4000 (after the UF2
bootloader), the same as `uf2conv.py -f 0x55114460 -b 0x4000`. If uf2conv.py
is found ($UF2CONV, or ../arduino/uf2conv.py) it is used and cross-checked
against the built-in converter; otherwise the built-in one is used.

Finally every image is searched for the values defined in the local secrets
files (esp32/src/secrets.h and anything it #includes). Values are compared
whole and never printed; the script fails if any is found.
"""

import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
UF2_FAMILY = 0x55114460
UF2_BASE = 0x4000
MIN_CHECK_LEN = 6  # shorter values (e.g. a 2-letter device id) match by chance


def run(cmd, env=None, cwd=ROOT):
    print("+ " + " ".join(cmd), flush=True)
    result = subprocess.run(cmd, cwd=cwd, env=env, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True)
    if result.returncode != 0:
        sys.stdout.write(result.stdout)
        sys.exit("build failed: " + " ".join(cmd))
    for line in result.stdout.splitlines():
        if line.startswith(("RAM:", "Flash:")) or "merge_bin: wrote" in line:
            print("    " + line)
    return result.stdout


def firmware_version():
    with open(os.path.join(ROOT, "common", "tbl_link", "src", "fw_version.h")) as handle:
        match = re.search(r'#define\s+FW_VERSION\s+"([^"+]+)"', handle.read())
    if not match:
        sys.exit("FW_VERSION not found in common/tbl_link/src/fw_version.h")
    return match.group(1)


def uf2_builtin(data, base=UF2_BASE, family=UF2_FAMILY):
    """Same output as uf2conv.py's convert_to_uf2()."""
    blocks = []
    count = (len(data) + 255) // 256
    for n in range(count):
        chunk = data[n * 256:(n + 1) * 256].ljust(256, b"\x00")
        header = struct.pack("<IIIIIIII", 0x0A324655, 0x9E5D5157, 0x2000,
                             base + n * 256, 256, n, count, family)
        block = header + chunk + b"\x00" * (512 - 32 - 256 - 4) + struct.pack("<I", 0x0AB16F30)
        assert len(block) == 512
        blocks.append(block)
    return b"".join(blocks)


def uf2_payload(uf2):
    out = bytearray()
    for off in range(0, len(uf2), 512):
        size = struct.unpack_from("<I", uf2, off + 16)[0]
        out += uf2[off + 32:off + 32 + size]
    return bytes(out)


def find_uf2conv():
    for path in (os.environ.get("UF2CONV"),
                 os.path.join(os.path.dirname(ROOT), "arduino", "uf2conv.py")):
        if path and os.path.isfile(path):
            return path
    return None


def make_uf2(bin_path, out_path, uf2conv):
    with open(bin_path, "rb") as handle:
        data = handle.read()
    builtin = uf2_builtin(data)
    if uf2conv:
        run([sys.executable, uf2conv, "-c", "-f", hex(UF2_FAMILY), "-b", hex(UF2_BASE),
             "-o", out_path, bin_path])
        with open(out_path, "rb") as handle:
            if handle.read() != builtin:
                sys.exit("uf2conv.py output differs from the built-in converter: " + out_path)
    else:
        with open(out_path, "wb") as handle:
            handle.write(builtin)
    print("    wrote %s (%d bytes)" % (os.path.relpath(out_path, ROOT), len(builtin)))


def secret_values():
    """(name, value) for every quoted #define in the local secrets files,
    commented-out ones included."""
    start = os.path.join(ROOT, "esp32", "src", "secrets.h")
    pending, seen, values = [start], set(), []
    while pending:
        path = os.path.normpath(pending.pop())
        if path in seen or not os.path.isfile(path):
            continue
        seen.add(path)
        with open(path, errors="replace") as handle:
            text = handle.read()
        for inc in re.findall(r'#include\s+"([^"]+)"', text):
            pending.append(os.path.join(os.path.dirname(path), inc))
        for name, value in re.findall(r'#define\s+(\w+)\s+"([^"]*)"', text):
            values.append((name, value))
    return sorted(seen), values


def check_no_secrets(images):
    files, values = secret_values()
    if not files:
        print("credential check: no local secrets files found; nothing to compare")
        return
    print("credential check: %d value(s) from %d local file(s)" % (len(values), len(files)))
    blobs = {}
    for path in images:
        with open(path, "rb") as handle:
            data = handle.read()
        blobs[path] = data
        if path.endswith(".uf2"):
            blobs[path + " (payload)"] = uf2_payload(data)
    checked, skipped, leaks = set(), set(), []
    for name, value in values:
        if len(value) < MIN_CHECK_LEN:
            skipped.add(name)
            continue
        checked.add(name)
        needle = value.encode()
        for label, data in blobs.items():
            if needle in data:
                leaks.append((name, os.path.relpath(label, ROOT)))
    print("    compared: %s" % (", ".join(sorted(checked)) or "-"))
    if skipped:
        print("    shorter than %d characters, not compared: %s" % (MIN_CHECK_LEN, ", ".join(sorted(skipped))))
    if leaks:
        for name, label in leaks:
            print("    FOUND the value of %s in %s" % (name, label))
        sys.exit("credential check FAILED: do not publish these files")
    print("    none of them occurs in any image")


def check_update_image(path, samd_bin):
    """The app image must carry the marker ota.cpp looks for at its fixed
    offset, fit an OTA slot, and contain the SAMD51 image unchanged."""
    with open(path, "rb") as handle:
        app = handle.read()
    with open(samd_bin, "rb") as handle:
        samd = handle.read()
    if app[0] != 0xE9 or struct.unpack_from("<H", app, 12)[0] != 0:
        sys.exit("%s is not an ESP32 application image" % path)
    magic, build = struct.unpack_from("<II", app, 288)
    if magic != 0x344D4254:
        sys.exit("image marker missing at offset 288: boards would refuse this update")
    kind, name = (app[at:at + n].split(b"\0")[0].decode() for at, n in ((296, 32), (328, 24)))
    if len(app) > 0x1E0000:
        sys.exit("application is larger than an OTA slot")
    if samd not in app:
        sys.exit("the SAMD51 image is not inside the application")
    print("update image: %s %s build %d, %d bytes (%d%% of a slot), SAMD51 image %d bytes inside"
          % (kind, name, build, len(app), len(app) * 100 // 0x1E0000, len(samd)))


def main():
    version = firmware_version()
    flags = "-DTRONBYT_NO_SECRETS"
    if len(sys.argv) in (3, 4) and sys.argv[1] == "--build" and sys.argv[3:] in ([], ["--crash-test"]):
        build = int(sys.argv[2])
        flags += " -DFW_BUILD=%d" % build
        version += "-build%d" % build
        if sys.argv[3:]:
            flags += " -DOTA_TEST_CRASH"
            version += "-crashtest"
    elif len(sys.argv) != 1:
        sys.exit(__doc__)
    out_dir = os.path.join(ROOT, "releases", version)
    os.makedirs(out_dir, exist_ok=True)
    work = tempfile.mkdtemp(prefix="tronbyt-m4-release-")
    try:
        env = dict(os.environ)
        env["PLATFORMIO_BUILD_FLAGS"] = flags

        # SAMD51 first: its image goes into the ESP32 application.
        env["PLATFORMIO_BUILD_DIR"] = os.path.join(work, "samd51")
        run(["pio", "run", "-d", "samd51", "-e", "matrixportal", "-e", "esp32_passthrough"], env=env)
        samd_bin = os.path.join(work, "samd51", "matrixportal", "firmware.bin")
        env["PLATFORMIO_BUILD_FLAGS"] = flags + " '-DTRONBYT_SAMD_IMAGE=\"%s\"'" % samd_bin
        env["PLATFORMIO_BUILD_DIR"] = os.path.join(work, "esp32")
        run(["pio", "run", "-d", "esp32", "-e", "airlift"], env=env)

        esp = os.path.join(out_dir, "tronbyt-m4-esp32-%s.bin" % version)
        shutil.copyfile(os.path.join(work, "esp32", "airlift", "tronbyt-airlift-merged.bin"), esp)
        print("    wrote %s" % os.path.relpath(esp, ROOT))
        app = os.path.join(out_dir, "tronbyt-m4-esp32-app-%s.bin" % version)
        shutil.copyfile(os.path.join(work, "esp32", "airlift", "firmware.bin"), app)
        print("    wrote %s" % os.path.relpath(app, ROOT))
        check_update_image(app, samd_bin)
        uf2conv = find_uf2conv()
        print("UF2 converter: %s" % (uf2conv or "built-in"))
        samd = os.path.join(out_dir, "tronbyt-m4-samd51-%s.uf2" % version)
        make_uf2(os.path.join(work, "samd51", "matrixportal", "firmware.bin"), samd, uf2conv)
        bridge = os.path.join(out_dir, "tronbyt-m4-passthrough-%s.uf2" % version)
        make_uf2(os.path.join(work, "samd51", "esp32_passthrough", "firmware.bin"), bridge, uf2conv)
    finally:
        shutil.rmtree(work, ignore_errors=True)

    images = [esp, app, samd, bridge]
    check_no_secrets(images)

    sums = os.path.join(out_dir, "SHA256SUMS")
    with open(sums, "w") as handle:
        for path in images:
            with open(path, "rb") as image:
                digest = hashlib.sha256(image.read()).hexdigest()
            handle.write("%s  %s\n" % (digest, os.path.basename(path)))
    print("wrote %s" % os.path.relpath(sums, ROOT))
    with open(sums) as handle:
        sys.stdout.write(handle.read())


if __name__ == "__main__":
    main()
