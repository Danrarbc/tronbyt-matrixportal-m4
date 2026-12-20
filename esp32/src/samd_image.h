// The SAMD51 display firmware carried inside this application (0.5.0), so
// one OTA file updates both chips. Only builds made with
// -DTRONBYT_SAMD_IMAGE="<path to firmware.bin>" have one
// (scripts/build_release.py); in ordinary `pio run` builds size is 0.
#pragma once

#include <stddef.h>
#include <stdint.h>

size_t samdImageSize();
const uint8_t *samdImageData();
uint32_t samdImageCrc();  // tl_crc32 of the image, computed on first use
