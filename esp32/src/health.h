// Unattended health endpoint: GET http://<board-ip>/status -> one JSON line.
// Counters are since ESP32 boot. Written from loop() and the link task;
// read only here, so plain volatile words are enough (no torn 32-bit reads).
#pragma once

#include <stdint.h>

struct HealthStats {
  volatile uint32_t imagesReceived;  // WebP bodies received (WS binary / /next 200)
  volatile uint32_t imagesReady;     // decoded and published READY
  volatile uint32_t imagesShown;     // pulled by the SAMD51 (TL_RELEASE)
  volatile uint32_t decodeErrors;    // images rejected by the integrity pass
  volatile uint32_t frameDecodeErrors; // GET_FRAME decodes that failed (TL_ERR_DECODE)
  volatile uint32_t sourceTooLarge;  // sources over 64x32, skipped from the header
  volatile uint32_t decoderNoMemory; // decodes (check pass or GET_FRAME) that hit libwebp OOM
  volatile uint32_t tooSlowSkips;    // images rejected: GET_FRAME would be too slow
  volatile uint32_t oversizeSkips;   // bodies over MAX_WEBP_BYTES, not stored
  volatile uint32_t noMemorySkips;   // bodies whose buffer could not be allocated
  volatile uint32_t lastReadyMs;     // millis() of the last READY (0 = never)
  volatile uint32_t lastShownMs;     // millis() of the last SAMD51 pull
  volatile uint32_t samdTelemetryMs; // millis() of the last TL_STATUS telemetry
  volatile bool wsConnected;
  volatile uint32_t wsConnects;      // successful upgrades
  volatile uint32_t wsDisconnects;   // drops after a successful upgrade
};

extern HealthStats gHealth;

#define HEALTH_INC(field) (gHealth.field = gHealth.field + 1)

// "nvs", "compiled" or "mixed": where the settings came from (no values).
void healthSetConfigSource(const char *source);

// Call every loop(). Starts the server once WiFi is up, then answers at most
// one request per call (bounded to HEALTH_REQUEST_TIMEOUT_MS).
void healthService(bool wifiUp);
