// Tronbyt WebSocket transport: ws://{base}/{device_id}/ws
#pragma once

// Call once from setup() with the effective settings (settings.h). Copies
// what it needs into the transport's own buffers.
void wsConfigure(const char *baseUrl, const char *deviceId, const char *apiKey);

// Call from loop(). Connects (with backoff), reads server messages, decodes
// received images into the animation slot and sends queued/displaying ACKs.
// Returns quickly (at most ~100 ms of reading, plus one decode when an image
// has just completed). No-op while WiFi is down.
void wsService(bool wifiUp);

// Close the connection and free its buffers; wsService() reconnects later.
void wsClose(const char *why);
