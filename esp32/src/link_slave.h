// SPI slave side of the TL link. Runs in its own FreeRTOS task.
#pragma once

#include <stdint.h>

// Set by main.cpp so TL_STATUS can report it.
struct LinkStatusSource {
  volatile uint8_t wifiState;
  volatile uint16_t lastError;
  volatile uint32_t fetchOk;
  volatile uint32_t fetchFail;
};
extern LinkStatusSource gLinkStatus;

// Set when the SAMD51 sends TL_SKIP; main.cpp fetches a new image at once.
extern volatile bool gSkipRequested;

// anim_id of the last image the SAMD51 released (= started showing). The WS
// transport turns this into Tronbyt's {"displaying": n} ACK. 0 = none yet.
extern volatile uint32_t gPulledAnimId;

// TL_SETUP (0.4.0). gSetupRequested: the SAMD51 asked for setup mode;
// loop() restarts into it. gSetupReason: TlSetupReason while in setup mode.
extern volatile bool gSetupRequested;
extern volatile uint8_t gSetupReason;

extern volatile uint32_t gLinkTransactions;
extern volatile uint32_t gLinkRxErrors;
// Longest GET_FRAME (on-demand decode) since boot, in microseconds.
extern volatile uint32_t gLinkSlowestFrameUs;

bool linkBegin();
