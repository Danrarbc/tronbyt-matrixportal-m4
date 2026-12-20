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
//
// Setup mode (0.4.0, portal.cpp) replaces all of that when no WiFi network
// or no Tronbyt server is configured, when the configured network was not
// joined within SETUP_AFTER_JOIN_FAIL_MS of boot, or when the SAMD51 asks
// for it (button held at boot). Mode switches always go through a restart,
// so normal mode never carries portal objects and setup mode never carries the WebSocket.

#include <Arduino.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <esp_wifi.h>

#include "anim.h"
#include "config.h"
#include "health.h"
#include "link_slave.h"
#include "ota.h"
#include "pipeline.h"
#include "portal.h"
#include "restart.h"
#include "settings.h"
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
static bool everJoined = false;  // since this boot

// SSID/password are not kept by this file: WiFi.begin() hands them to the
// WiFi driver (RAM only, WiFi.persistent(false)), and a re-begin reads them
// back from there. Keeps normal mode free of extra static buffers.
static void wifiBeginFromDriver() {
  wifi_config_t cfg;
  if (esp_wifi_get_config(WIFI_IF_STA, &cfg) != ESP_OK) return;
  char ssid[SETTINGS_SSID_MAX + 1];
  char pass[SETTINGS_PASS_MAX + 1];
  memcpy(ssid, cfg.sta.ssid, SETTINGS_SSID_MAX);
  ssid[SETTINGS_SSID_MAX] = '\0';
  memcpy(pass, cfg.sta.password, SETTINGS_PASS_MAX);
  pass[SETTINGS_PASS_MAX] = '\0';
  Serial.printf("[wifi] connecting to %s\n", ssid);
  WiFi.disconnect();
  WiFi.begin(ssid, pass);
  memset(pass, 0, sizeof(pass));
}

static void currentSsid(char *out, size_t cap) {
  wifi_config_t cfg;
  out[0] = '\0';
  if (esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK) {
    snprintf(out, cap, "%.*s", SETTINGS_SSID_MAX, (const char *)cfg.sta.ssid);
  }
}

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
    everJoined = true;
    return;
  }
  if (gLinkStatus.wifiState == TL_WIFI_UP) Serial.println("[wifi] lost");
  gLinkStatus.wifiState = TL_WIFI_CONNECTING;
  if (wifiDownSinceMs == 0) wifiDownSinceMs = now ? now : 1;
  if (now - lastWifiBeginMs > 20000) {
    lastWifiBeginMs = now;
    wifiBeginFromDriver();
  }
  // Never joined since boot: the network is gone or the settings are wrong.
  // Setup mode keeps retrying it, so a router reboot does not strand us.
  if (!everJoined && now > SETUP_AFTER_JOIN_FAIL_MS) {
    char ssid[SETTINGS_SSID_MAX + 1];
    currentSsid(ssid, sizeof(ssid));
    Serial.printf("[wifi] could not join \"%s\" within %u s of boot\n", ssid,
                  (unsigned)(SETUP_AFTER_JOIN_FAIL_MS / 1000));
    portalRestartInto(TL_SETUP_REASON_JOIN_FAILED);
  }
  if (now - wifiDownSinceMs > WIFI_RESTART_AFTER_MS) {
    plannedRestart("WiFi down too long");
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

  uint8_t setupReason = portalTakeBootRequest();
  // Read on the stack; normal mode keeps only the transport strings (and the
  // WiFi driver its SSID/password).
  Settings settings;
  settingsLoad(&settings);
  if (setupReason == TL_SETUP_REASON_NONE && settings.ssid[0] == '\0') {
    setupReason = TL_SETUP_REASON_NO_CONFIG;
  } else if (setupReason == TL_SETUP_REASON_NONE &&
             (settings.baseUrl[0] == '\0' || settings.deviceId[0] == '\0')) {
    // WiFi alone is no use. The portal opens on our own access point, as
    // always, with the saved network filled in (0.5.0; 0.4.0 joined WiFi and
    // waited forever).
    setupReason = TL_SETUP_REASON_NO_SERVER;
  }
  Serial.printf("[boot] settings: %s; WiFi \"%s\"; Tronbyt %s, device %s, API key %s\n",
                settingsSource(&settings), settings.ssid,
                settings.baseUrl[0] ? settings.baseUrl : "(none)",
                settings.deviceId[0] ? settings.deviceId : "(none)",
                settings.apiKey[0] ? "set" : "none");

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

  if (setupReason != TL_SETUP_REASON_NONE) {
    portalRun(setupReason, settings);  // never returns
  }

#if TRONBYT_TRANSPORT_WS
  wsConfigure(settings.baseUrl, settings.deviceId, settings.apiKey);
#else
  tronbytConfigure(settings.baseUrl, settings.deviceId, settings.apiKey);
#endif
  healthSetConfigSource(settingsSource(&settings));

  // Stable DHCP hostname (for reservations); must be set before WiFi.mode().
  WiFi.setHostname(DEVICE_HOSTNAME);
  WiFi.persistent(false);  // never write credentials to NVS (keeps NINA rollback clean)
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);  // modem sleep adds 100+ ms latency spikes
  WiFi.setAutoReconnect(true);
  gLinkStatus.wifiState = TL_WIFI_CONNECTING;
  lastWifiBeginMs = millis();
  WiFi.begin(settings.ssid, settings.pass);
  memset(&settings, 0, sizeof(settings));  // no stray copy of the password
}

void loop() {
  if (gSetupRequested) {
    // The SAMD51 asked (button held at its boot). Give the link task time to
    // send the answer, then restart into setup mode.
    delay(300);
    portalRestartInto(TL_SETUP_REASON_REQUESTED);
  }
  serviceWifi();
  uint32_t now = millis();

#if TRONBYT_TRANSPORT_WS
  otaService(gHealth.wsConnected, gSamdTelemetryValid);
#else
  otaService(gLinkStatus.fetchOk > 0, gSamdTelemetryValid);
#endif
  if (otaRequested() && gLinkStatus.wifiState == TL_WIFI_UP) {
    wsClose("firmware update");
    otaRun();  // restarts on success
  }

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
