// Tronbyt `GET /{device_id}/next` client (port of relay/src/upstream.rs).
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "anim.h"
#include "tbl_link.h"

struct TronbytImage {
  uint8_t *webp;       // = animWebpBuffer(); do not free
  size_t length;
  uint32_t dwellMs;    // Tronbyt-Dwell-Secs clamped to 1..60 s, default 15 s
  uint8_t brightness;  // Tronbyt-Brightness clamped to 0..100, default 100
};

// Latest SAMD51 telemetry, forwarded as X-M4-* headers (like the relay saw).
extern TlStatusReq gSamdTelemetry;
extern volatile bool gSamdTelemetryValid;
// FW_BUILD the SAMD51 reported with TL_FW_INFO (every 30 s); 0 = not yet.
extern volatile uint32_t gSamdBuild;

extern int16_t gLastHttpStatus;

// Call once from setup() with the effective settings (settings.h).
void tronbytConfigure(const char *baseUrl, const char *deviceId, const char *apiKey);

// Call with the slot in BUILDING (animBeginBuild()): writes the body into
// the shared WebP buffer.
AnimError tronbytFetch(TronbytImage *out);
