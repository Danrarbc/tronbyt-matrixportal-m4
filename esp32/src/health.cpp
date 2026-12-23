// Minimal HTTP status endpoint on port 80, served from loop().
//
// A raw WiFiServer instead of the WebServer library: one listening socket,
// one 1.5 KB stack buffer per request, nothing allocated between requests.
// Requests are answered between images, so a request that arrives during a
// WebP decode waits for it (tens of ms). The SPI link runs in its own task
// and is never blocked by this.

#include "health.h"

#include <Arduino.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <stdio.h>
#include <string.h>

#include "anim.h"
#include "config.h"
#include "link_slave.h"
#include "memwatch.h"
#include "ota.h"
#include "tronbyt.h"

HealthStats gHealth;

static WiFiServer gServer(HEALTH_HTTP_PORT);
static bool gStarted = false;
static const char *gConfigSource = "?";

void healthSetConfigSource(const char *source) { gConfigSource = source; }

static const char *resetReasonName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON: return "poweron";
    case ESP_RST_EXT: return "external";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "int_wdt";
    case ESP_RST_TASK_WDT: return "task_wdt";
    case ESP_RST_WDT: return "other_wdt";
    case ESP_RST_DEEPSLEEP: return "deepsleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_SDIO: return "sdio";
    default: return "unknown";
  }
}

static uint32_t ageS(uint32_t sinceMs) {
  return sinceMs == 0 ? 0xFFFFFFFFu : (millis() - sinceMs) / 1000u;
}

// "last_oom": the first failure of the most recent out-of-memory event, or
// null. Written by the loop or link task; a read during an event can mix
// two events (rare, diagnostic only).
static int buildOomJson(char *out, size_t cap) {
  OomSnapshot o = gLastOom;  // struct copy
  if (o.event == 0) return snprintf(out, cap, "null");
  return snprintf(
      out, cap,
      "{\"event\":%u,\"uptime_s\":%u,\"context\":\"%s\",\"image\":%u,\"anim_id\":%u,"
      "\"source_frame\":%d,\"kept_index\":%d,\"webp_bytes\":%u,"
      "\"free_heap\":%u,\"largest_block\":%u,\"free_before\":%u,\"largest_before\":%u,"
      "\"request_bytes\":%u,\"decoder_bytes\":%u,"
      "\"wifi_bytes\":%d,\"wifi_blocks\":%d,\"lwip_bytes\":%d,"
      "\"ws_rx_active\":%s,\"ws_rx_buffered\":%u,\"ws_rx_total\":%u,\"ws_rx_age_ms\":%d,"
      "\"socket_pending\":%d,\"retries\":%u,\"outcome\":\"%s\",\"retry_ms\":%u}",
      (unsigned)o.event, (unsigned)o.uptimeS, oomContextName(o.context), (unsigned)o.image,
      (unsigned)o.animId, (int)o.sourceFrame, (int)o.keptIndex, (unsigned)o.webpBytes,
      (unsigned)o.freeHeap, (unsigned)o.largestBlock, (unsigned)o.freeBefore,
      (unsigned)o.largestBefore, (unsigned)o.requestBytes, (unsigned)o.decoderBytes,
      (int)o.wifiBytes, (int)o.wifiBlocks, (int)o.lwipBytes,
      o.rxActive ? "true" : "false", (unsigned)o.rxBuffered, (unsigned)o.rxTotal, (int)o.rxAgeMs,
      (int)o.sockPending, (unsigned)o.retries, oomOutcomeName(o.outcome), (unsigned)o.retryMs);
}

static int buildJson(char *out, size_t cap) {
  TlStatusReq t = gSamdTelemetry;  // struct copy; written by the link task
  bool samd = gSamdTelemetryValid;
  esp_reset_reason_t rr = esp_reset_reason();
  // "Never" ages are reported as -1.
  long lastReady = gHealth.lastReadyMs ? (long)ageS(gHealth.lastReadyMs) : -1;
  long lastShown = gHealth.lastShownMs ? (long)ageS(gHealth.lastShownMs) : -1;
  long samdAge = gHealth.samdTelemetryMs ? (long)ageS(gHealth.samdTelemetryMs) : -1;
  char ota[256];
  int tn = otaBuildJson(ota, sizeof(ota));
  if (tn <= 0 || tn >= (int)sizeof(ota)) snprintf(ota, sizeof(ota), "null");
  char oom[760];
  int on = buildOomJson(oom, sizeof(oom));
  if (on <= 0 || on >= (int)sizeof(oom)) snprintf(oom, sizeof(oom), "null");
  return snprintf(
      out, cap,
      "{\"fw\":\"%s\",\"hostname\":\"%s\",\"transport\":\"%s\",\"config\":\"%s\","
      "\"esp32\":{\"uptime_s\":%u,\"reset_reason\":\"%s\",\"reset_reason_code\":%d,"
      "\"free_heap\":%u,\"min_free_heap\":%u,\"largest_block\":%u},"
      "\"wifi\":{\"rssi\":%d,\"ip\":\"%s\"},"
      "\"ws\":{\"connected\":%s,\"connects\":%u,\"disconnects\":%u},"
      "\"images\":{\"received\":%u,\"ready\":%u,\"shown\":%u,\"decode_errors\":%u,"
      "\"oversize_skips\":%u,\"nomem_skips\":%u,\"too_slow_skips\":%u,"
      "\"frame_decode_errors\":%u,\"source_too_large\":%u,\"decoder_no_memory\":%u,\"fetch_fail\":%u,"
      "\"oom_events\":%u,\"oom_retry_ok\":%u,\"oom_retry_failed\":%u,"
      "\"last_ready_age_s\":%ld,\"last_shown_age_s\":%ld,\"slot_state\":%u,"
      "\"last_error\":%u,\"last_http_status\":%d},"
      "\"link\":{\"transactions\":%u,\"rx_errors\":%u,\"slowest_frame_ms\":%u},"
      "\"decoder\":{\"last_peak\":%u,\"max_peak\":%u,\"largest_alloc\":%u,"
      "\"min_free\":%u},"
      "\"mem\":{\"wifi\":%d,\"wifi_blocks\":%d,\"wifi_peak\":%d,\"lwip\":%d,\"lwip_peak\":%d,"
      "\"rx_limit\":%d,\"low\":{\"free\":%u,\"decoder\":%u,\"wifi\":%d,\"lwip\":%d}},"
      "\"ota\":%s,"
      "\"samd51\":{\"valid\":%s,\"build\":%u,\"telemetry_age_s\":%ld,\"uptime_s\":%u,"
      "\"reset_cause\":%u,\"resets\":%u,\"link_errors\":%u,\"esp_resets\":%u,"
      "\"anims_shown\":%u,\"last_error\":%u},\"last_oom\":%s}\n",
      FIRMWARE_VERSION, DEVICE_HOSTNAME, TRONBYT_TRANSPORT_WS ? "ws" : "next", gConfigSource,
      (unsigned)(esp_timer_get_time() / 1000000ULL), resetReasonName(rr), (int)rr,
      (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
      (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT),
      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
      WiFi.status() == WL_CONNECTED ? (int)WiFi.RSSI() : 0,
      WiFi.localIP().toString().c_str(),
      gHealth.wsConnected ? "true" : "false", (unsigned)gHealth.wsConnects,
      (unsigned)gHealth.wsDisconnects,
      (unsigned)gHealth.imagesReceived, (unsigned)gHealth.imagesReady,
      (unsigned)gHealth.imagesShown, (unsigned)gHealth.decodeErrors,
      (unsigned)gHealth.oversizeSkips, (unsigned)gHealth.noMemorySkips,
      (unsigned)gHealth.tooSlowSkips, (unsigned)gHealth.frameDecodeErrors,
      (unsigned)gHealth.sourceTooLarge, (unsigned)gHealth.decoderNoMemory, (unsigned)gLinkStatus.fetchFail,
      (unsigned)gOom.events, (unsigned)gOom.retryOk, (unsigned)gOom.retryFailed, lastReady, lastShown, (unsigned)gAnim.state,
      (unsigned)gLinkStatus.lastError, (int)gLastHttpStatus,
      (unsigned)gLinkTransactions, (unsigned)gLinkRxErrors,
      (unsigned)((gLinkSlowestFrameUs + 999) / 1000),
      (unsigned)gDecoderMem.lastPeak, (unsigned)gDecoderMem.maxPeak,
      (unsigned)gDecoderMem.largestAlloc, (unsigned)gDecoderMem.minFree,
      (int)gMem.wifiBytes, (int)gMem.wifiBlocks, (int)gMem.wifiPeakBytes, (int)gMem.lwipBytes,
      (int)gMem.lwipPeakBytes, gMem.rxBufferLimit, (unsigned)gMem.lowFree,
      (unsigned)gMem.lowDecoder, (int)gMem.lowWifi, (int)gMem.lowLwip, ota,
      samd ? "true" : "false", (unsigned)gSamdBuild, samdAge, (unsigned)t.uptime_s,
      (unsigned)t.reset_cause, (unsigned)t.resets, (unsigned)t.link_errors,
      (unsigned)t.esp_resets, (unsigned)t.anims_shown, (unsigned)t.last_error, oom);
}

static void respond(WiFiClient &client, const char *status, const char *type,
                    const char *body) {
  char head[160];
  int n = snprintf(head, sizeof(head),
                   "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %u\r\n"
                   "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
                   status, type, (unsigned)strlen(body));
  client.write((const uint8_t *)head, (size_t)n);
  client.write((const uint8_t *)body, strlen(body));
}

void healthService(bool wifiUp) {
  if (!wifiUp) return;
  if (!gStarted) {
    gServer.begin();
    gServer.setNoDelay(true);
    gStarted = true;
    Serial.printf("[health] serving http://%s/status (DHCP hostname %s)\n",
                  WiFi.localIP().toString().c_str(), DEVICE_HOSTNAME);
  }
  WiFiClient client = gServer.accept();
  if (!client) return;

  // Read only the request line; the rest of the request is ignored.
  char line[96];
  size_t len = 0;
  uint32_t start = millis();
  bool gotLine = false;
  while (millis() - start < HEALTH_REQUEST_TIMEOUT_MS && client.connected()) {
    int c = client.read();
    if (c < 0) {
      delay(1);
      continue;
    }
    if (c == '\n') {
      gotLine = true;
      break;
    }
    if (c != '\r' && len + 1 < sizeof(line)) line[len++] = (char)c;
  }
  line[len] = '\0';

  if (!gotLine) {
    client.stop();
    return;
  }
  if (strncmp(line, "GET /status", 11) == 0 &&
      (line[11] == ' ' || line[11] == '?' || line[11] == '\0')) {
    char body[3072];  // worst case ~2.6 KB with every counter at 10 digits, ota and last_oom
    int n = buildJson(body, sizeof(body));
    if (n <= 0 || n >= (int)sizeof(body)) {
      respond(client, "500 Internal Server Error", "text/plain", "status too long\n");
    } else {
      respond(client, "200 OK", "application/json", body);
    }
  } else if (strncmp(line, "GET / ", 6) == 0) {
    respond(client, "200 OK", "text/plain", "tronbyt-m4 dual-chip: see /status\n");
  } else {
    respond(client, "404 Not Found", "text/plain", "not found\n");
  }
  client.flush();
  client.stop();
}
