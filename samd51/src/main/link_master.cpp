#include "link_master.h"

#include <SPI.h>
#include <string.h>

#include "config.h"

static const SPISettings kLinkSpi(LINK_SPI_HZ, MSBFIRST, LINK_SPI_MODE);

void LinkMaster::begin() {
  pinMode(SPIWIFI_SS, OUTPUT);
  digitalWrite(SPIWIFI_SS, HIGH);
  // READY floats while the ESP32 boots; pulldown reads that as "not ready".
  pinMode(SPIWIFI_ACK, INPUT_PULLDOWN);
  pinMode(ESP32_GPIO0, OUTPUT);
  digitalWrite(ESP32_GPIO0, HIGH);
  pinMode(ESP32_RESETN, OUTPUT);
  digitalWrite(ESP32_RESETN, HIGH);
  SPIWIFI.begin();
}

void LinkMaster::expectRestart(uint32_t ms) {
  graceSinceMs_ = millis();
  graceMs_ = ms;
}

bool LinkMaster::restartExpected() const {
  return graceMs_ != 0 && millis() - graceSinceMs_ < graceMs_;
}

void LinkMaster::noteError() {
  if (restartExpected()) plannedErrors++;
  else errors++;
}

void LinkMaster::resetEsp32() {
  expectRestart(ESP_RESTART_GRACE_MS);
  digitalWrite(SPIWIFI_SS, HIGH);  // CS high at boot (CS low = NINA's BLE mode)
  digitalWrite(ESP32_GPIO0, HIGH); // run the app, not the ROM bootloader
  digitalWrite(ESP32_RESETN, LOW);
  delay(20);
  digitalWrite(ESP32_RESETN, HIGH);
}

bool LinkMaster::transfer(uint32_t readyTimeoutMs) {
  // 1. Wait for the slave to arm a transaction.
  uint32_t start = millis();
  while (digitalRead(SPIWIFI_ACK) == LOW) {
    if (millis() - start > readyTimeoutMs) return false;
    linkIdleHook();
  }

  // 2. Clock exactly TL_XFER_BYTES in each direction.
  SPIWIFI.beginTransaction(kLinkSpi);
  digitalWrite(SPIWIFI_SS, LOW);
  // Byte-at-a-time rather than the core's DMA transfer(tx, rx, n, true):
  // on hardware the DMA variant never signalled completion and blocked
  // until the hardware watchdog fired. A master-mode byte transfer always
  // completes. ~4 KB per transaction, so the cost is a few ms.
  for (uint16_t i = 0; i < TL_XFER_BYTES; i++) {
    rxBuf_[i] = SPIWIFI.transfer(txBuf_[i]);
  }
  digitalWrite(SPIWIFI_SS, HIGH);
  SPIWIFI.endTransaction();

  // 3. Wait for READY to drop (slave saw the end of the transaction), so
  //    step 1 of the next transfer cannot see a stale high. If we miss the
  //    pulse, the next transfer still works or fails CRC/seq checks.
  uint32_t lowStart = micros();
  while (digitalRead(SPIWIFI_ACK) == HIGH) {
    if (micros() - lowStart > LINK_LOW_WAIT_US) {
      missedLow++;
      break;
    }
  }
  return true;
}

uint16_t LinkMaster::buildRequest(uint8_t type, const void *payload,
                                  uint16_t len) {
  seq_++;
  tl_build(txBuf_, type, TL_OK, seq_, payload, len);
  return seq_;
}

LinkResult LinkMaster::checkResponse(uint16_t seq, uint8_t type,
                                     const uint8_t **payload, uint16_t *len) {
  TlHeader h;
  if (tl_parse(rxBuf_, TL_XFER_BYTES, &h, payload) != TL_OK) {
    return LINK_BAD_FRAME;
  }
  if (h.seq != seq || h.type != (uint8_t)(type | TL_RESPONSE_BIT)) {
    return LINK_MISMATCH;
  }
  if (h.status != TL_OK) {
    lastStatus = h.status;
    return LINK_REMOTE_ERROR;
  }
  *len = h.len;
  return LINK_OK;
}

LinkResult LinkMaster::command(uint8_t type, const void *req, uint16_t reqLen,
                               void *resp, uint16_t respMax,
                               uint16_t *respLen) {
  LinkResult result = LINK_TIMEOUT;
  for (uint8_t attempt = 0; attempt < LINK_RETRIES; attempt++) {
    // Transaction 1 carries the request; what comes back answers whatever
    // we sent before, so it is ignored.
    uint16_t seq = buildRequest(type, req, reqLen);
    if (!transfer()) {
      result = LINK_TIMEOUT;
      noteError();
      continue;
    }
    // Transaction 2 carries a NOP and returns the answer to our request.
    buildRequest(TL_NOP, nullptr, 0);
    if (!transfer()) {
      result = LINK_TIMEOUT;
      noteError();
      continue;
    }
    const uint8_t *payload = nullptr;
    uint16_t len = 0;
    result = checkResponse(seq, type, &payload, &len);
    if (result == LINK_OK) {
      uint16_t copy = len < respMax ? len : respMax;
      if (resp && copy) memcpy(resp, payload, copy);
      if (respLen) *respLen = len;
      return LINK_OK;
    }
    if (result == LINK_REMOTE_ERROR && lastStatus != TL_ERR_CRC) {
      return result;  // a real answer ("not ready", "stale"); retrying won't help
    }
    noteError();
  }
  return result;
}

LinkResult LinkMaster::downloadFrames(uint32_t animId, uint16_t count,
                                      uint8_t (*dest)[TL_FRAME_BYTES],
                                      uint16_t *durations) {
  uint16_t index = 0;
  int32_t pendingIndex = -1;  // frame whose request is already on the ESP32
  uint16_t pendingSeq = 0;
  uint8_t failures = 0;

  while (index < count) {
    if (pendingIndex != (int32_t)index) {
      TlFrameReq req = {animId, index, 0};
      pendingSeq = buildRequest(TL_GET_FRAME, &req, sizeof(req));
      if (!transfer(LINK_FRAME_READY_TIMEOUT_MS)) {
        noteError();
        if (++failures > LINK_RETRIES) return LINK_TIMEOUT;
        continue;
      }
      pendingIndex = index;
    }

    // Ask for the next frame (or NOP) while receiving this one.
    int32_t nextIndex = index + 1 < count ? (int32_t)index + 1 : -1;
    uint16_t nextSeq;
    if (nextIndex >= 0) {
      TlFrameReq req = {animId, (uint16_t)nextIndex, 0};
      nextSeq = buildRequest(TL_GET_FRAME, &req, sizeof(req));
    } else {
      nextSeq = buildRequest(TL_NOP, nullptr, 0);
    }
    if (!transfer(LINK_FRAME_READY_TIMEOUT_MS)) {
      noteError();
      pendingIndex = -1;
      if (++failures > LINK_RETRIES) return LINK_TIMEOUT;
      continue;
    }

    const uint8_t *payload = nullptr;
    uint16_t len = 0;
    LinkResult r = checkResponse(pendingSeq, TL_GET_FRAME, &payload, &len);
    const TlFrameResp *frame = (const TlFrameResp *)payload;
    if (r == LINK_OK &&
        (len != sizeof(TlFrameResp) || frame->anim_id != animId ||
         frame->index != index)) {
      r = LINK_MISMATCH;
    }
    if (r == LINK_OK) {
      memcpy(dest[index], frame->pixels, TL_FRAME_BYTES);
      durations[index] = frame->duration_ms;
      index++;
      failures = 0;
      // The ESP32 already holds the request for `index` (if any).
      pendingIndex = nextIndex;
      pendingSeq = nextSeq;
      continue;
    }

    noteError();
    if (r == LINK_REMOTE_ERROR &&
        (lastStatus == TL_ERR_STALE || lastStatus == TL_ERR_NOT_READY)) {
      return r;  // the image was replaced or dropped; start over later
    }
    // Re-request this frame. The in-flight request for index+1 is answered
    // in the next transaction and ignored there.
    pendingIndex = -1;
    if (++failures > LINK_RETRIES) return r;
  }
  return LINK_OK;
}
