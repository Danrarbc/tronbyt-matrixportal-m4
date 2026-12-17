#include "tbl_link.h"

#include <string.h>

static uint32_t crcTable[256];
static bool crcTableReady = false;

// Built on first use (1 KB of RAM) rather than stored as a const table, to
// keep this file short; both chips call it once at startup via tl_crc32().
static void buildTable() {
  for (uint32_t i = 0; i < 256; i++) {
    uint32_t c = i;
    for (int k = 0; k < 8; k++) {
      c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
    }
    crcTable[i] = c;
  }
  crcTableReady = true;
}

extern "C" uint32_t tl_crc32(const uint8_t *data, size_t length) {
  if (!crcTableReady) buildTable();
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < length; i++) {
    crc = crcTable[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
  }
  return crc ^ 0xFFFFFFFFu;
}

static void putLe32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static uint32_t getLe32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

extern "C" bool tl_build(uint8_t *xfer, uint8_t type, uint8_t status,
                         uint16_t seq, const void *payload, uint16_t len) {
  if (len > TL_MAX_PAYLOAD) return false;
  TlHeader header;
  header.magic0 = TL_MAGIC0;
  header.magic1 = TL_MAGIC1;
  header.type = type;
  header.status = status;
  header.seq = seq;
  header.len = len;
  memcpy(xfer, &header, TL_HEADER_BYTES);
  // `payload` may already live at xfer + TL_HEADER_BYTES (zero-copy build).
  if (len && payload != xfer + TL_HEADER_BYTES) {
    memmove(xfer + TL_HEADER_BYTES, payload, len);
  }
  size_t crcAt = TL_HEADER_BYTES + len;
  putLe32(xfer + crcAt, tl_crc32(xfer, crcAt));
  memset(xfer + crcAt + TL_CRC_BYTES, 0, TL_XFER_BYTES - crcAt - TL_CRC_BYTES);
  return true;
}

extern "C" uint8_t tl_parse(const uint8_t *xfer, size_t received,
                            TlHeader *header, const uint8_t **payload) {
  if (received < TL_HEADER_BYTES + TL_CRC_BYTES) return TL_ERR_FRAMING;
  memcpy(header, xfer, TL_HEADER_BYTES);
  if (header->magic0 != TL_MAGIC0 || header->magic1 != TL_MAGIC1) {
    return TL_ERR_FRAMING;
  }
  if (header->len > TL_MAX_PAYLOAD ||
      (size_t)TL_HEADER_BYTES + header->len + TL_CRC_BYTES > received) {
    return TL_ERR_FRAMING;
  }
  size_t crcAt = TL_HEADER_BYTES + header->len;
  if (getLe32(xfer + crcAt) != tl_crc32(xfer, crcAt)) return TL_ERR_CRC;
  *payload = xfer + TL_HEADER_BYTES;
  return TL_OK;
}
