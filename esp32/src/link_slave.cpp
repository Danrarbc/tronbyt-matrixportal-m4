// ESP32 SPI slave for the TL link (see ../../PROTOCOL.md).
//
// Every transaction is TL_XFER_BYTES long in both directions. The response to
// the request received in transaction N is sent in transaction N+1. READY
// (GPIO33) goes high when a transaction is armed in the SPI peripheral and
// low as soon as it completes, from IRAM interrupt callbacks, so the SAMD51
// never clocks an unarmed slave unless it ignores READY.

#include "link_slave.h"

#include <Arduino.h>
#include <WiFi.h>
#include <driver/spi_slave.h>
#include <esp_heap_caps.h>
#include <esp_rom_sys.h>
#include <esp_timer.h>
#include <soc/gpio_reg.h>
#include <stdio.h>
#include <string.h>

#include "anim.h"
#include "health.h"
#include "config.h"
#include "ota.h"
#include "samd_image.h"
#include "settings.h"
#include "tbl_link.h"
#include "tronbyt.h"

#define LINK_HOST SPI3_HOST  // VSPI; pins go through the GPIO matrix

static_assert(PIN_READY >= 32 && PIN_READY < 40, "READY uses the GPIO32-39 register bank");

LinkStatusSource gLinkStatus;
volatile bool gSkipRequested = false;
volatile uint32_t gPulledAnimId = 0;
volatile bool gSetupRequested = false;
volatile uint8_t gSetupReason = TL_SETUP_REASON_NONE;
volatile uint32_t gLinkTransactions = 0;
volatile uint32_t gLinkRxErrors = 0;
volatile uint32_t gLinkSlowestFrameUs = 0;

static uint8_t *txBuf;
static uint8_t *rxBuf;

static void IRAM_ATTR onArmed(spi_slave_transaction_t *) {
  REG_WRITE(GPIO_OUT1_W1TS_REG, 1u << (PIN_READY - 32));
}

static void IRAM_ATTR onDone(spi_slave_transaction_t *) {
  REG_WRITE(GPIO_OUT1_W1TC_REG, 1u << (PIN_READY - 32));
}

static void respond(uint8_t type, uint8_t status, uint16_t seq,
                    const void *payload, uint16_t len) {
  tl_build(txBuf, type, status, seq, payload, len);
}

static void fillStatus(TlStatusResp *s) {
  memset(s, 0, sizeof(*s));
  s->proto_version = TL_PROTO_VERSION;
  s->wifi_state = gLinkStatus.wifiState;
  s->rssi = (int8_t)(WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0);
  s->anim_state = gAnim.state;
  s->anim_id = gAnim.state == TL_ANIM_READY ? gAnim.id : 0;
  s->ip = (uint32_t)WiFi.localIP();
  s->uptime_s = (uint32_t)(esp_timer_get_time() / 1000000ULL);
  s->free_heap = heap_caps_get_free_size(MALLOC_CAP_8BIT);
  s->min_free_heap = heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT);
  s->largest_block = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  s->fetch_ok = gLinkStatus.fetchOk;
  s->fetch_fail = gLinkStatus.fetchFail;
  s->last_error = gLinkStatus.lastError;
  s->last_http_status = gLastHttpStatus;
  snprintf(s->fw_version, sizeof(s->fw_version), "%s", FIRMWARE_VERSION);
}

static void handleRequest(size_t received) {
  TlHeader h;
  const uint8_t *p = nullptr;
  uint8_t rc = tl_parse(rxBuf, received, &h, &p);
  if (rc == TL_ERR_FRAMING) {
    gLinkRxErrors = gLinkRxErrors + 1;
    respond(TL_IDLE, TL_ERR_FRAMING, 0xFFFF, nullptr, 0);
    return;
  }
  const uint8_t rtype = (uint8_t)(h.type | TL_RESPONSE_BIT);
  if (rc != TL_OK) {
    gLinkRxErrors = gLinkRxErrors + 1;
    respond(rtype, rc, h.seq, nullptr, 0);
    return;
  }

  switch (h.type) {
    case TL_NOP:
      respond(rtype, TL_OK, h.seq, nullptr, 0);
      return;

    case TL_STATUS: {
      if (h.len == sizeof(TlStatusReq)) {
        memcpy((void *)&gSamdTelemetry, p, sizeof(TlStatusReq));
        gSamdTelemetryValid = true;
        gHealth.samdTelemetryMs = millis();
      }
      // Build straight into the TX buffer's payload area (zero copy).
      TlStatusResp *s = (TlStatusResp *)(txBuf + TL_HEADER_BYTES);
      fillStatus(s);
      respond(rtype, TL_OK, h.seq, s, sizeof(*s));
      return;
    }

    case TL_ANIM_INFO: {
      TlAnimInfoResp *info = (TlAnimInfoResp *)(txBuf + TL_HEADER_BYTES);
      uint8_t st = animFillInfo(info);
      if (st != TL_OK) {
        respond(rtype, st, h.seq, nullptr, 0);
        return;
      }
      respond(rtype, TL_OK, h.seq, info, sizeof(*info));
      return;
    }

    case TL_GET_FRAME: {
      if (h.len != sizeof(TlFrameReq)) {
        respond(rtype, TL_ERR_LEN, h.seq, nullptr, 0);
        return;
      }
      TlFrameReq req;
      memcpy(&req, p, sizeof(req));
      // Decoded on demand: this is where the link waits (READY stays low)
      // for libwebp. A failure is answered with TL_ERR_DECODE or
      // TL_ERR_NO_MEMORY, never with
      // pixels.
      TlFrameResp *f = (TlFrameResp *)(txBuf + TL_HEADER_BYTES);
      uint16_t duration = 0;
      int64_t t0 = esp_timer_get_time();
      uint8_t st = animRenderFrame(req.anim_id, req.index, f->pixels, &duration);
      uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
      if (us > gLinkSlowestFrameUs) gLinkSlowestFrameUs = us;
      if (st != TL_OK) {
        if (st == TL_ERR_DECODE) HEALTH_INC(frameDecodeErrors);
        if (st == TL_ERR_NO_MEMORY) HEALTH_INC(decoderNoMemory);
        respond(rtype, st, h.seq, nullptr, 0);
        return;
      }
      f->anim_id = req.anim_id;
      f->index = req.index;
      f->duration_ms = duration;
      respond(rtype, TL_OK, h.seq, f, sizeof(*f));
      return;
    }

    case TL_RELEASE: {
      if (h.len != sizeof(TlReleaseReq)) {
        respond(rtype, TL_ERR_LEN, h.seq, nullptr, 0);
        return;
      }
      TlReleaseReq req;
      memcpy(&req, p, sizeof(req));
      // Releasing an id that is already gone is fine (a retried RELEASE).
      // The SAMD51 sends RELEASE right after pulling an image, as it starts
      // showing it: record that for the WS "displaying" ACK.
      if (animRelease(req.anim_id)) {
        gPulledAnimId = req.anim_id;
        HEALTH_INC(imagesShown);
        gHealth.lastShownMs = millis();
      }
      respond(rtype, TL_OK, h.seq, nullptr, 0);
      return;
    }

    case TL_SKIP:
      gSkipRequested = true;
      respond(rtype, TL_OK, h.seq, nullptr, 0);
      return;

    case TL_SETUP: {
      if (h.len != sizeof(TlSetupReq)) {
        respond(rtype, TL_ERR_LEN, h.seq, nullptr, 0);
        return;
      }
      TlSetupReq req;
      memcpy(&req, p, sizeof(req));
      const bool active = gLinkStatus.wifiState == TL_WIFI_SETUP;
      // Normal mode: loop() restarts into setup mode. Already there: no-op.
      if (req.action == TL_SETUP_ENTER && !active) gSetupRequested = true;
      TlSetupResp *r = (TlSetupResp *)(txBuf + TL_HEADER_BYTES);
      memset(r, 0, sizeof(*r));
      r->active = active ? 1 : 0;
      r->reason = active ? gSetupReason : (uint8_t)TL_SETUP_REASON_NONE;
      r->ap_secured = strlen(SETUP_AP_PASSWORD) >= 8 ? 1 : 0;
      r->ap_ip = active ? (uint32_t)WiFi.softAPIP() : 0;
      settingsApName(r->ap_name, sizeof(r->ap_name));
      respond(rtype, TL_OK, h.seq, r, sizeof(*r));
      return;
    }

    case TL_FW_INFO: {
      if (h.len == sizeof(TlFwInfoReq)) {
        TlFwInfoReq req;
        memcpy(&req, p, sizeof(req));
        gSamdBuild = req.build;
      }
      TlFwInfoResp *r = (TlFwInfoResp *)(txBuf + TL_HEADER_BYTES);
      memset(r, 0, sizeof(*r));
      r->update_percent = gOtaPercent;
      // Not while this application is on probation: if it is rolled back, the
      // SAMD51 must still match the previous one.
      if (samdImageSize() > 0 && !otaOnProbation()) {
        r->flags = TL_FW_AVAILABLE;
        r->size = samdImageSize();
        r->crc32 = samdImageCrc();
        r->build = FW_BUILD;
        snprintf(r->version, sizeof(r->version), "%s", FW_VERSION);
      }
      respond(rtype, TL_OK, h.seq, r, sizeof(*r));
      return;
    }

    case TL_FW_READ: {
      if (h.len != sizeof(TlFwReadReq)) {
        respond(rtype, TL_ERR_LEN, h.seq, nullptr, 0);
        return;
      }
      TlFwReadReq req;
      memcpy(&req, p, sizeof(req));
      const size_t size = samdImageSize();
      if (req.offset >= size || req.offset % TL_FW_CHUNK_BYTES != 0) {
        respond(rtype, TL_ERR_INDEX, h.seq, nullptr, 0);
        return;
      }
      TlFwReadResp *r = (TlFwReadResp *)(txBuf + TL_HEADER_BYTES);
      const size_t left = size - req.offset;
      r->offset = req.offset;
      r->len = (uint16_t)(left < TL_FW_CHUNK_BYTES ? left : TL_FW_CHUNK_BYTES);
      r->reserved = 0;
      memcpy(r->data, samdImageData() + req.offset, r->len);
      memset(r->data + r->len, 0xFF, TL_FW_CHUNK_BYTES - r->len);
      respond(rtype, TL_OK, h.seq, r, sizeof(*r));
      return;
    }

    default:
      respond(rtype, TL_ERR_TYPE, h.seq, nullptr, 0);
      return;
  }
}

static void linkTask(void *) {
  // Nothing to answer yet: the first transaction after boot carries IDLE.
  respond(TL_IDLE, TL_OK, 0xFFFF, nullptr, 0);
  for (;;) {
    spi_slave_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length = TL_XFER_BYTES * 8;
    t.tx_buffer = txBuf;
    t.rx_buffer = rxBuf;
    // Blocks until the master clocks a transaction. onArmed raises READY.
    esp_err_t err = spi_slave_transmit(LINK_HOST, &t, portMAX_DELAY);
    int64_t doneUs = esp_timer_get_time();
    if (err != ESP_OK) {
      gLinkRxErrors = gLinkRxErrors + 1;
      respond(TL_IDLE, TL_ERR_FRAMING, 0xFFFF, nullptr, 0);
      continue;
    }
    gLinkTransactions = gLinkTransactions + 1;
    handleRequest(t.trans_len / 8);
    // Guarantee a visible low pulse on READY between transactions.
    int64_t lowUs = esp_timer_get_time() - doneUs;
    if (lowUs < LINK_MIN_LOW_US) esp_rom_delay_us((uint32_t)(LINK_MIN_LOW_US - lowUs));
  }
}

bool linkBegin() {
  memset((void *)&gLinkStatus, 0, sizeof(gLinkStatus));
  txBuf = (uint8_t *)heap_caps_aligned_alloc(4, TL_XFER_BYTES, MALLOC_CAP_DMA);
  rxBuf = (uint8_t *)heap_caps_aligned_alloc(4, TL_XFER_BYTES, MALLOC_CAP_DMA);
  if (!txBuf || !rxBuf) return false;
  memset(rxBuf, 0, TL_XFER_BYTES);

  pinMode(PIN_READY, OUTPUT);
  digitalWrite(PIN_READY, LOW);

  spi_bus_config_t bus;
  memset(&bus, 0, sizeof(bus));
  bus.mosi_io_num = PIN_SPI_MOSI;
  bus.miso_io_num = PIN_SPI_MISO;
  bus.sclk_io_num = PIN_SPI_SCK;
  bus.quadwp_io_num = -1;
  bus.quadhd_io_num = -1;
  bus.max_transfer_sz = TL_XFER_BYTES;
  // ESP_INTR_FLAG_IRAM requires CONFIG_SPI_SLAVE_ISR_IN_IRAM, which the
  // prebuilt Arduino-ESP32 SDK does not set; spi_slave_initialize() rejects it.
  bus.intr_flags = 0;

  spi_slave_interface_config_t slave;
  memset(&slave, 0, sizeof(slave));
  slave.mode = LINK_SPI_MODE;
  slave.spics_io_num = PIN_SPI_CS;
  slave.queue_size = 1;
  slave.post_setup_cb = onArmed;
  slave.post_trans_cb = onDone;

  // Same pulls as NINA: idle clock low, CS high when the SAMD51 is in reset.
  gpio_set_pull_mode((gpio_num_t)PIN_SPI_SCK, GPIO_PULLDOWN_ONLY);
  gpio_set_pull_mode((gpio_num_t)PIN_SPI_CS, GPIO_PULLUP_ONLY);

  if (spi_slave_initialize(LINK_HOST, &bus, &slave, SPI_DMA_CH_AUTO) != ESP_OK) {
    return false;
  }
  // Highest app priority on core 1 (WiFi lives on core 0), so a long WebP
  // decode in loop() never delays a link response.
  // 8 KB stack: GET_FRAME runs libwebp's decoder in this task.
  return xTaskCreatePinnedToCore(linkTask, "tl_link", 8192, nullptr,
                                 configMAX_PRIORITIES - 2, nullptr, 1) == pdPASS;
}
