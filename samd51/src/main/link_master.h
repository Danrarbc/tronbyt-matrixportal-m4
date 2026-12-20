// SAMD51 side (SPI master) of the TL link to the ESP32. See ../../PROTOCOL.md.
#pragma once

#include <Arduino.h>

#include "config.h"
#include "tbl_link.h"

enum LinkResult : uint8_t {
  LINK_OK = 0,
  LINK_TIMEOUT,      // READY never went high
  LINK_BAD_FRAME,    // magic/length/CRC failed: corruption on the wire
  LINK_MISMATCH,     // valid frame, but not the answer to our request
  LINK_REMOTE_ERROR, // ESP32 answered with a non-OK status (see lastStatus)
};

class LinkMaster {
 public:
  void begin();

  // Hold the ESP32 in reset, then let it boot the application (GPIO0 high).
  void resetEsp32();

  // The ESP32 is about to restart (or stall) on purpose: until `ms` from
  // now, failures count as plannedErrors instead of errors.
  void expectRestart(uint32_t ms);
  void restartDone() { graceMs_ = 0; }
  bool restartExpected() const;

  // One request -> response round trip (two transactions), with retries.
  // On LINK_OK the response payload is copied into `resp` (up to respMax
  // bytes) and *respLen is set.
  LinkResult command(uint8_t type, const void *req, uint16_t reqLen,
                     void *resp, uint16_t respMax, uint16_t *respLen);

  // Download `count` frames of `animId` into `dest[i]` (TL_FRAME_BYTES each),
  // pipelining the request for frame i+1 with the response for frame i.
  LinkResult downloadFrames(uint32_t animId, uint16_t count,
                            uint8_t (*dest)[TL_FRAME_BYTES],
                            uint16_t *durations);

  uint8_t lastStatus = TL_OK;  // status byte of the last LINK_REMOTE_ERROR
  uint32_t errors = 0;         // failed exchanges since boot
  uint32_t plannedErrors = 0;  // failed exchanges while a restart was expected
  uint32_t missedLow = 0;      // times READY's low pulse was not seen

 private:
  // One TL_XFER_BYTES transaction: txBuf_ out, rxBuf_ in. Waits at most
  // readyTimeoutMs for READY first.
  bool transfer(uint32_t readyTimeoutMs = LINK_READY_TIMEOUT_MS);
  uint16_t buildRequest(uint8_t type, const void *payload, uint16_t len);
  LinkResult checkResponse(uint16_t seq, uint8_t type, const uint8_t **payload,
                           uint16_t *len);

  void noteError();

  uint32_t graceSinceMs_ = 0;
  uint32_t graceMs_ = 0;
  uint16_t seq_ = 0;
  // Word-aligned for the SAMD51 DMA.
  alignas(4) uint8_t txBuf_[TL_XFER_BYTES];
  alignas(4) uint8_t rxBuf_[TL_XFER_BYTES];
};

// Called from every bounded wait (feeds the hardware watchdog etc.).
void linkIdleHook();
