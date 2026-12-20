// Version of the firmware pair. Both chips are built from the same tree and
// compile this file, and a release carries the SAMD51 image inside the ESP32
// application (see PROTOCOL.md, "Firmware updates").
#pragma once

#define FW_VERSION "0.5.0"

// Monotonic build number: the SAMD51 installs the image the ESP32 carries
// only when that image's build is HIGHER than its own, so flashing a newer
// display firmware over USB is never undone. Raise it for every release.
// Override with -DFW_BUILD=n to test an update.
#ifndef FW_BUILD
#define FW_BUILD 500
#endif
