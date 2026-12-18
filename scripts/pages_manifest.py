#!/usr/bin/env python3
"""Write firmware/manifest.json for the web installer.

    python3 scripts/pages_manifest.py <firmware-dir> <tag>

<firmware-dir> holds a release's assets: tronbyt-m4-esp32-<v>.bin,
tronbyt-m4-esp32-app-<v>.bin, tronbyt-m4-samd51-<v>.uf2 and SHA256SUMS
(the GitHub Pages workflow downloads them; locally, copy releases/<v>/ into
web/firmware/). Every file is checked against SHA256SUMS, the nvs partition
is read from the merged image's partition table, and the manifest the page
reads is written next to the files.
"""

import hashlib
import json
import os
import re
import struct
import sys


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    folder, tag = sys.argv[1], sys.argv[2]
    sums = {}
    with open(os.path.join(folder, "SHA256SUMS")) as handle:
        for line in handle:
            if line.strip():
                digest, name = line.split(None, 1)
                sums[name.strip().lstrip("*")] = digest.lower()

    files = {}
    patterns = {
        "esp32": r"^tronbyt-m4-esp32-(\d[^/]*)\.bin$",
        "esp32_app": r"^tronbyt-m4-esp32-app-(\d[^/]*)\.bin$",
        "samd51": r"^tronbyt-m4-samd51-(\d[^/]*)\.uf2$",
    }
    versions = set()
    for kind, pattern in patterns.items():
        matches = [n for n in sums if re.match(pattern, n)]
        if len(matches) != 1:
            sys.exit("expected exactly one %s file in SHA256SUMS, found %s" % (kind, matches))
        name = matches[0]
        versions.add(re.match(pattern, name).group(1))
        with open(os.path.join(folder, name), "rb") as handle:
            data = handle.read()
        digest = hashlib.sha256(data).hexdigest()
        if digest != sums[name]:
            sys.exit("%s: SHA-256 %s does not match SHA256SUMS %s" % (name, digest, sums[name]))
        files[kind] = {"name": name, "sha256": digest, "size": len(data)}
        if kind == "esp32":
            merged = data
    if len(versions) != 1:
        sys.exit("files are from different versions: %s" % sorted(versions))

    nvs = None
    table = merged[0x8000:0x8C00]
    for off in range(0, len(table), 32):
        entry = table[off:off + 32]
        if entry[:2] != b"\xaa\x50":
            break
        offset, size = struct.unpack("<II", entry[4:12])
        if entry[12:28].rstrip(b"\0") == b"nvs":
            nvs = {"offset": offset, "size": size}
    if not nvs:
        sys.exit("no nvs partition in the merged image's partition table")

    manifest = {"tag": tag, "version": versions.pop(), "files": files, "nvs": nvs}
    with open(os.path.join(folder, "manifest.json"), "w") as handle:
        json.dump(manifest, handle, indent=1)
    print(json.dumps(manifest, indent=1))


if __name__ == "__main__":
    main()
