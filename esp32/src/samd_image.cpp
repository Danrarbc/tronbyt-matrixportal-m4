#include "samd_image.h"

#include "tbl_link.h"

#ifdef TRONBYT_SAMD_IMAGE
__asm__(
    ".section .rodata.samd_image, \"a\"\n"
    ".balign 4\n"
    "samd_image_start:\n"
    ".incbin \"" TRONBYT_SAMD_IMAGE "\"\n"
    "samd_image_end:\n"
    ".balign 4\n"
    ".previous\n");
extern "C" const uint8_t samd_image_start[];
extern "C" const uint8_t samd_image_end[];
size_t samdImageSize() { return (size_t)(samd_image_end - samd_image_start); }
const uint8_t *samdImageData() { return samd_image_start; }
#else
size_t samdImageSize() { return 0; }
const uint8_t *samdImageData() { return nullptr; }
#endif

uint32_t samdImageCrc() {
  static uint32_t crc = 0;
  static bool done = false;
  if (!done && samdImageSize() > 0) {
    crc = tl_crc32(samdImageData(), samdImageSize());
    done = true;
  }
  return crc;
}
