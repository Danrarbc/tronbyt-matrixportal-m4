// Tronbyt client firmware for the Matrix Portal M4's ESP32 (AirLift).
//
// loop() owns WiFi and the transport -> decode pipeline; link_slave.cpp owns
// the SPI link to the SAMD51. They share one animation slot (anim.h).
//
// Transport (config.h TRONBYT_TRANSPORT_WS):
//  1  WebSocket (ws_client.cpp): Tronbyt pushes the next image after we ACK
//     "displaying", which we do when the SAMD51 pulls the current one.
//  0  /next polling (tronbyt.cpp): the next image is fetched as soon as the
//     SAMD51 has pulled the current one.
// Either way it is ready long before the current dwell ends.

#include <Arduino.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_random.h>

#include "anim.h"
#include "config.h"
#include "health.h"
#include "link_slave.h"
#include "pipeline.h"
#include "tronbyt.h"
#include "ws_client.h"

static uint32_t nextAnimId;
#if !TRONBYT_TRANSPORT_WS
static uint32_t fetchBackoffMs = 0;
static uint32_t lastFetchAttemptMs = 0;
#endif
static uint32_t wifiDownSinceMs = 0;
static uint32_t lastWifiBeginMs = 0;
static uint32_t lastHeartbeatMs = 0;

void logHeap(const char *where) {
  Serial.printf("[heap] %s: free %u, min %u, largest %u\n", where,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}

static void serviceWifi() {
  uint32_t now = millis();
  if (WiFi.status() == WL_CONNECTED) {
    if (gLinkStatus.wifiState != TL_WIFI_UP) {
      Serial.printf("[wifi] connected, IP %s, RSSI %d\n",
                    WiFi.localIP().toString().c_str(), WiFi.RSSI());
    }
    gLinkStatus.wifiState = TL_WIFI_UP;
    wifiDownSinceMs = 0;
    return;
  }
  if (gLinkStatus.wifiState == TL_WIFI_UP) Serial.println("[wifi] lost");
  gLinkStatus.wifiState = TL_WIFI_CONNECTING;
  if (wifiDownSinceMs == 0) wifiDownSinceMs = now ? now : 1;
  if (now - lastWifiBeginMs > 20000) {
    lastWifiBeginMs = now;
    Serial.printf("[wifi] connecting to %s\n", WIFI_SSID);
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_PASS);
  }
  if (now - wifiDownSinceMs > WIFI_RESTART_AFTER_MS) {
    Serial.println("[wifi] down too long, restarting ESP32");
    delay(100);
    ESP.restart();
  }
}

AnimError buildAndPublish(size_t length, uint32_t dwellMs, uint8_t brightness,
                          uint32_t *idOut) {
  AnimError err = animPrepare(length, dwellMs, brightness);
  if (err != ERR_NONE) {
    if (err == ERR_TOO_SLOW) {
      HEALTH_INC(tooSlowSkips);
    } else if (err == ERR_SOURCE_TOO_LARGE) {
      HEALTH_INC(sourceTooLarge);
    } else if (err == ERR_DECODER_NO_MEMORY) {
      HEALTH_INC(decoderNoMemory);
    } else {
      HEALTH_INC(decodeErrors);
    }
    animAbortBuild();
    noteFetchFailure(err);
    return err;
  }
  uint32_t id = nextAnimId++;
  if (nextAnimId == 0) nextAnimId = 1;  // 0 means "none" on the wire
  animPublish(id);
  HEALTH_INC(imagesReady);
  gHealth.lastReadyMs = millis();
  gLinkStatus.fetchOk = gLinkStatus.fetchOk + 1;
  gLinkStatus.lastError = ERR_NONE;
  Serial.printf("[anim] id %u ready (dwell %u ms, brightness %u%%, %u bytes)\n",
                (unsigned)id, (unsigned)dwellMs, brightness, (unsigned)length);
  if (idOut) *idOut = id;
  return ERR_NONE;
}

void noteFetchFailure(AnimError err) {
  gLinkStatus.fetchFail = gLinkStatus.fetchFail + 1;
  gLinkStatus.lastError = err;
}

#if !TRONBYT_TRANSPORT_WS
static void fetchAndBuild() {
  // Claim the slot (and its WebP buffer) first; READY means the SAMD51 has
  // not pulled the previous image yet.
  if (!animBeginBuild()) return;

  TronbytImage image;
  lastFetchAttemptMs = millis();
  AnimError err = tronbytFetch(&image);
  if (err == ERR_NONE) HEALTH_INC(imagesReceived);
  if (err == ERR_BODY_TOO_LARGE) HEALTH_INC(oversizeSkips);
  if (err == ERR_NO_MEMORY) HEALTH_INC(noMemorySkips);
  if (err == ERR_NONE) {
    err = buildAndPublish(image.length, image.dwellMs, image.brightness, nullptr);
  } else {
    animAbortBuild();
    noteFetchFailure(err);
  }

  if (err == ERR_NONE) {
    fetchBackoffMs = 0;
  } else {
    fetchBackoffMs = fetchBackoffMs ? fetchBackoffMs * 2 : FETCH_BACKOFF_MIN_MS;
    if (fetchBackoffMs > FETCH_BACKOFF_MAX_MS) fetchBackoffMs = FETCH_BACKOFF_MAX_MS;
    Serial.printf("[anim] fetch/build failed: error %u (%s), retry in %u ms\n",
                  (unsigned)err, animErrorName(err), (unsigned)fetchBackoffMs);
  }
  logHeap("after build");
}
#endif

void setup() {
  // UART0 is wired to the SAMD51's Serial2, which forwards it to USB.
  Serial.begin(115200);
  Serial.printf("\n[boot] %s %s, transport %s\n", FIRMWARE_TYPE, FIRMWARE_VERSION,
                TRONBYT_TRANSPORT_WS ? "websocket" : "/next polling");

  // Random start so a rebooted ESP32 never reuses the id the SAMD51 has
  // cached (which would make the SAMD51 think it already has the image).
  nextAnimId = esp_random() | 1u;

  if (!animInit()) {
    Serial.println("[boot] cannot allocate frame buffers; restarting");
    delay(1000);
    ESP.restart();
  }
  if (!linkBegin()) {
    Serial.println("[boot] SPI slave init failed; restarting");
    delay(1000);
    ESP.restart();
  }
  logHeap("after init");

  // Stable DHCP hostname (for reservations); must be set before WiFi.mode().
  WiFi.setHostname(DEVICE_HOSTNAME);
  WiFi.persistent(false);  // never write credentials to NVS (keeps NINA rollback clean)
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);  // modem sleep adds 100+ ms latency spikes
  WiFi.setAutoReconnect(true);
  gLinkStatus.wifiState = TL_WIFI_CONNECTING;
  lastWifiBeginMs = millis();
  WiFi.begin(WIFI_SSID, WIFI_PASS);
}

void loop() {
  serviceWifi();
  uint32_t now = millis();

  healthService(gLinkStatus.wifiState == TL_WIFI_UP);

#if TRONBYT_TRANSPORT_WS
  // Skip / never-pulled discards are turned into "displaying" ACKs inside
  // wsService(), so the server sends the next image.
  wsService(gLinkStatus.wifiState == TL_WIFI_UP);
  (void)now;
#else
  if (gSkipRequested) {
    gSkipRequested = false;
    // Only discards a READY image; a build in progress simply completes.
    if (gAnim.state == TL_ANIM_READY) animRelease(gAnim.id);
    fetchBackoffMs = 0;
  }
  if (animDiscardIfOlderThan(READY_MAX_AGE_MS)) {
    Serial.println("[anim] READY image never pulled; refetching");
  }

  if (gLinkStatus.wifiState == TL_WIFI_UP && gAnim.state == TL_ANIM_EMPTY &&
      now - lastFetchAttemptMs >= fetchBackoffMs) {
    fetchAndBuild();
  }
#endif

  if (now - lastHeartbeatMs > 30000) {
    lastHeartbeatMs = now;
    Serial.printf("[link] %u transactions, %u rx errors, anim state %u\n",
                  (unsigned)gLinkTransactions, (unsigned)gLinkRxErrors,
                  (unsigned)gAnim.state);
  }
  // WS mode polls the socket every pass, so keep this short.
  delay(TRONBYT_TRANSPORT_WS ? 5 : 20);
}
