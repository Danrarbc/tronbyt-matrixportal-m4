// Over-the-air update of the ESP32 application (0.5.0).
//
// Tronbyt sends {"ota_url":"..."} over the WebSocket (or the
// Tronbyt-OTA-URL header with /next). The file must be this project's ESP32
// application image (tronbyt-m4-esp32-app-<version>.bin), which also carries
// the SAMD51 firmware (samd_image.h).
#pragma once

#include <stddef.h>
#include <stdint.h>

extern volatile uint8_t gOtaPercent;

// Remember a URL; loop() runs the update when it next sees otaRequested().
void otaRequest(const char *url);
bool otaRequested();
// Download, check and write it, then restart. Returns only on failure. The
// caller has closed its connection to the server.
void otaRun();

// A freshly installed application runs on probation: the bootloader goes
// back to the previous one at the next reset unless it is confirmed.
// Confirm it once the SAMD51 and Tronbyt were both reached; after
// OTA_CONFIRM_TIMEOUT_MS without that, go back now.
void otaService(bool serverOk, bool samdOk);
bool otaOnProbation();

// {"slot":...,"state":...,"last":...} for /status.
int otaBuildJson(char *out, size_t cap);
