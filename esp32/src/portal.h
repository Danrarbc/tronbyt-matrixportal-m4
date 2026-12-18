// WiFi setup mode: own access point, DNS captive portal and a settings form.
// Only ever started from setup() instead of the normal pipeline, so none of
// its objects exist in normal mode.
#pragma once

#include <stdint.h>

#include "settings.h"

// Runs the portal until the settings are saved (or setup mode is left for
// another reason), then restarts the ESP32. Never returns.
// `reason` is a TlSetupReason. `current` are the effective settings (used to
// prefill the form; passwords and the API key are never sent back).
[[noreturn]] void portalRun(uint8_t reason, const Settings &current);

// Ask for setup mode on the next boot (survives ESP.restart(), not a power
// cycle or an EN reset) and restart now.
[[noreturn]] void portalRestartInto(uint8_t reason);

// Setup reason requested by the previous run (TL_SETUP_REASON_NONE if none).
// Call once at boot; it clears the request.
uint8_t portalTakeBootRequest();
