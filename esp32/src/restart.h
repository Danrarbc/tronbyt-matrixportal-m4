// Planned restarts (0.5.0): tell the SAMD51 first, so it neither counts the
// link failures that follow nor resets an ESP32 that is merely booting.
#pragma once

// Reports TL_WIFI_RESTARTING long enough for the SAMD51's 250 ms status
// poll to see it, then restarts. Call from loop() / the portal only.
[[noreturn]] void plannedRestart(const char *why);
