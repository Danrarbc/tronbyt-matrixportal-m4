// Tronbyt WebSocket transport (ws://{base}/{device_id}/ws), protocol v1.
//
// Library: ESP-IDF's own `tcp_transport` WebSocket layer (esp_transport_ws),
// which is compiled into the prebuilt Arduino-ESP32 SDK. Why this one:
//  - esp_transport_read() returns a frame's payload in whatever pieces fit the
//    buffer we pass, so a binary frame is received straight into our own
//    exactly-sized WebP buffer, or streamed through a 1 KB scratch buffer and
//    dropped when it is too big. Nothing ever allocates a whole message for us.
//  - It answers server pings itself and needs no task of its own: it runs
//    here, in loop(), with no extra stack.
//  - Fixed cost is its 1 KB handshake buffer (CONFIG_WS_BUFFER_SIZE) plus the
//    socket; lwIP's receive window (CONFIG_LWIP_TCP_WND_DEFAULT = 5760 B) caps
//    how much unread data the stack buffers.
// Not used: esp_websocket_client (not in this SDK build; it would also add a
// task + 2 x buffer_size) and links2004/arduinoWebSockets (mallocs every
// message whole, so a 450 KB chunk could never be refused safely).
//
// Server -> device, per image: {"dwell_secs":N}, optional {"brightness":B}
// (only when it changes), one binary message (WebP), optional
// {"immediate":true}. Also {"status":"error","message":"..."}.
// Device -> server: {"client_info":{...,"protocol_version":1}} after connect,
// {"queued":n} when an image is buffered, {"displaying":n} when the SAMD51
// starts showing it. With protocol_version >= 1 the server waits for
// "displaying" before sending the next image.

#include "ws_client.h"

#include "config.h"

#if TRONBYT_TRANSPORT_WS

#include <Arduino.h>
#include <WiFi.h>
#include <esp_crt_bundle.h>
#include <esp_transport.h>
#include <esp_transport_ssl.h>
#include <esp_transport_tcp.h>
#include <esp_transport_ws.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "anim.h"
#include "health.h"
#include "link_slave.h"
#include "ota.h"
#include "pipeline.h"
#include "settings.h"

// ---- connection state ----
static esp_transport_handle_t gBase = nullptr;  // tcp or ssl
static esp_transport_handle_t gWs = nullptr;
static bool gConnected = false;
static bool gUrlOk = false;
static bool gSecure = false;
static char gHost[96];
static int gPort = 80;
static char gPath[160];
static char gAuth[160];

static uint32_t gNextConnectMs = 0;
static uint32_t gBackoffMs = 0;
static uint32_t gLastRxMs = 0;
static uint32_t gLastPingMs = 0;
static uint32_t gConnects = 0;
static uint32_t gZeroReads = 0;

// ---- message assembly ----
enum MsgKind : uint8_t { MSG_NONE, MSG_TEXT, MSG_BINARY };
static MsgKind gMsg = MSG_NONE;
static int gFrameRemaining = 0;   // payload bytes of the current frame not read yet
static bool gFrameFin = false;
static char gText[WS_TEXT_MAX];
static size_t gTextLen = 0;
static bool gTextOverflow = false;
static uint8_t *gBody = nullptr;   // = animWebpBuffer() while a binary is stored
static size_t gBodyLen = 0;
static bool gBuilding = false;     // we hold the slot in BUILDING for this message
static bool gDiscard = false;      // binary too big / slot busy: drain, don't store
static size_t gDiscardBytes = 0;
static const char *gDiscardWhy = "";
static uint8_t gScratch[WS_SCRATCH_BYTES];

// ---- image state ----
static uint32_t gDwellMs = DEFAULT_DWELL_MS;  // from the last dwell_secs
static uint8_t gBrightness = 100;             // sticky: only sent when changed
static int gCounter = 0;                      // our queued/displaying counter
static bool gAwaiting = false;                // READY image whose "displaying" is owed
static uint32_t gAwaitId = 0;
static int gAwaitCounter = 0;
static uint32_t gImages = 0, gDropped = 0;

// ---------------------------------------------------------------------------

static bool parseBaseUrl(const char *url, const char *deviceId, const char *apiKey) {
  // url is http[s]://host[:port][/prefix] (settings.cpp)
  const char *rest;
  if (url[0] == '\0' || deviceId[0] == '\0') {
    Serial.println("[ws] no Tronbyt server / device id configured; use the setup portal");
    return false;
  }
  if (strncmp(url, "http://", 7) == 0) {
    gSecure = false;
    gPort = 80;
    rest = url + 7;
  } else if (strncmp(url, "https://", 8) == 0) {
    gSecure = true;
    gPort = 443;
    rest = url + 8;
  } else {
    Serial.printf("[ws] Tronbyt base URL must start with http:// or https://: %s\n", url);
    return false;
  }
  const char *slash = strchr(rest, '/');
  size_t hostPortLen = slash ? (size_t)(slash - rest) : strlen(rest);
  const char *colon = (const char *)memchr(rest, ':', hostPortLen);
  size_t hostLen = colon ? (size_t)(colon - rest) : hostPortLen;
  if (hostLen == 0 || hostLen >= sizeof(gHost)) return false;
  memcpy(gHost, rest, hostLen);
  gHost[hostLen] = '\0';
  if (colon) gPort = atoi(colon + 1);
  // Path: prefix without trailing '/', then /{device_id}/ws
  char prefix[SETTINGS_URL_MAX + 1] = "";
  if (slash) {
    snprintf(prefix, sizeof(prefix), "%s", slash);
    size_t n = strlen(prefix);
    while (n > 0 && prefix[n - 1] == '/') prefix[--n] = '\0';
  }
  int pathLen = snprintf(gPath, sizeof(gPath), "%s/%s/ws", prefix, deviceId);
  if (pathLen < 0 || pathLen >= (int)sizeof(gPath)) {
    Serial.println("[ws] Tronbyt URL path + device id too long");
    return false;
  }
  if (strlen(apiKey) > 0) {
    snprintf(gAuth, sizeof(gAuth), "Bearer %s", apiKey);
  } else {
    gAuth[0] = '\0';
  }
  return gPort > 0;
}

static bool sendText(const char *json) {
  if (!gConnected) return false;
  int len = (int)strlen(json);
  int sent = esp_transport_ws_send_raw(
      gWs, (ws_transport_opcodes_t)(WS_TRANSPORT_OPCODES_TEXT | WS_TRANSPORT_OPCODES_FIN),
      json, len, 5000);
  if (sent != len) {
    Serial.printf("[ws] send failed (%d): %s\n", sent, json);
    return false;
  }
  return true;
}

static void resetMessage() {
  gRx.active = 0;
  // A binary message abandoned half-way gives the slot back.
  if (gBuilding) animAbortBuild();
  gBuilding = false;
  gBody = nullptr;
  gBodyLen = 0;
  gMsg = MSG_NONE;
  gFrameRemaining = 0;
  gTextLen = 0;
  gTextOverflow = false;
  gDiscard = false;
  gDiscardBytes = 0;
}

static void disconnect(const char *why) {
  if (gConnected) {
    HEALTH_INC(wsDisconnects);
    Serial.printf("[ws] disconnected: %s\n", why);
    esp_transport_close(gWs);
  }
  gConnected = false;
  gHealth.wsConnected = false;
  gRx.sockFd = -1;
  resetMessage();
  // A READY image stays READY (the SAMD51 can still pull it); its ACK is
  // moot: a new connection starts a fresh send cycle on the server.
  gAwaiting = false;
  gBackoffMs = gBackoffMs ? gBackoffMs * 2 : WS_BACKOFF_MIN_MS;
  if (gBackoffMs > WS_BACKOFF_MAX_MS) gBackoffMs = WS_BACKOFF_MAX_MS;
  gNextConnectMs = millis() + gBackoffMs;
  gLinkStatus.lastError = ERR_WS_CONNECT;
}

static bool ensureTransport() {
  if (gWs) return true;
  if (gSecure) {
    gBase = esp_transport_ssl_init();
    if (gBase) esp_transport_ssl_crt_bundle_attach(gBase, esp_crt_bundle_attach);
  } else {
    gBase = esp_transport_tcp_init();
  }
  if (!gBase) return false;
  gWs = esp_transport_ws_init(gBase);
  if (!gWs) return false;
  esp_transport_ws_set_path(gWs, gPath);
  esp_transport_ws_set_user_agent(gWs, FIRMWARE_TYPE "/" FIRMWARE_VERSION);
  if (gAuth[0]) esp_transport_ws_set_auth(gWs, gAuth);
  return true;
}

static void tryConnect() {
  if (!ensureTransport()) {
    Serial.println("[ws] cannot create transport (out of memory?)");
    gNextConnectMs = millis() + WS_BACKOFF_MAX_MS;
    return;
  }
  Serial.printf("[ws] connecting to %s://%s:%d%s\n", gSecure ? "wss" : "ws", gHost,
                gPort, gPath);
  int rc = esp_transport_connect(gWs, gHost, gPort, WS_CONNECT_TIMEOUT_MS);
  int status = esp_transport_ws_get_upgrade_request_status(gWs);
  if (rc < 0 || status != 101) {
    Serial.printf("[ws] connect failed (rc %d, HTTP %d)%s\n", rc, status,
                  status == 404 ? " - wrong device id?" : "");
    esp_transport_close(gWs);
    disconnect("connect failed");  // not connected: only sets the backoff
    return;
  }
  gConnected = true;
  gRx.sockFd = esp_transport_get_socket(gWs);
  gConnects++;
  HEALTH_INC(wsConnects);
  gHealth.wsConnected = true;
  gBackoffMs = 0;
  gLastRxMs = gLastPingMs = millis();
  gZeroReads = 0;
  resetMessage();
  Serial.printf("[ws] connected (#%u)\n", (unsigned)gConnects);

  char info[320];
  snprintf(info, sizeof(info),
           "{\"client_info\":{\"firmware_version\":\"%s\",\"firmware_type\":\"%s\","
           "\"protocol_version\":%d,\"mac\":\"%s\",\"max_chunk_size\":%u}}",
           FIRMWARE_VERSION, FIRMWARE_TYPE, WS_PROTOCOL_VERSION,
           WiFi.macAddress().c_str(), (unsigned)WS_REPORTED_CHUNK_BYTES);
  static_assert(WS_REPORTED_CHUNK_BYTES <= WS_MAX_CHUNK_BYTES, "reported chunk size above the buffer");
  if (!sendText(info)) disconnect("client_info send failed");
}

// ---- tiny JSON field readers (the server's messages are flat objects) ----

static const char *jsonValue(const char *json, const char *key) {
  char pattern[40];
  snprintf(pattern, sizeof(pattern), "\"%s\"", key);
  const char *p = strstr(json, pattern);
  if (!p) return nullptr;
  p += strlen(pattern);
  while (*p == ' ' || *p == '\t') p++;
  if (*p != ':') return nullptr;
  p++;
  while (*p == ' ' || *p == '\t') p++;
  return p;
}

static bool jsonInt(const char *json, const char *key, long *out) {
  const char *v = jsonValue(json, key);
  if (!v) return false;
  char *end = nullptr;
  long n = strtol(v, &end, 10);
  if (end == v) return false;
  *out = n;
  return true;
}

static bool jsonTrue(const char *json, const char *key) {
  const char *v = jsonValue(json, key);
  return v && strncmp(v, "true", 4) == 0;
}

static void jsonString(const char *json, const char *key, char *out, size_t cap) {
  out[0] = '\0';
  const char *v = jsonValue(json, key);
  if (!v || *v != '"') return;
  v++;
  size_t n = 0;
  while (*v && *v != '"' && n + 1 < cap) {
    if (*v == '\\' && v[1]) v++;
    out[n++] = *v++;
  }
  out[n] = '\0';
}

// ---- message handlers ----

static void sendAck(const char *kind, int counter) {
  char msg[48];
  snprintf(msg, sizeof(msg), "{\"%s\":%d}", kind, counter);
  if (sendText(msg)) Serial.printf("[ws] -> %s\n", msg);
}

static void handleText() {
  if (gTextOverflow) {
    Serial.printf("[ws] text message over %d bytes ignored\n", WS_TEXT_MAX);
    return;
  }
  gText[gTextLen] = '\0';
  Serial.printf("[ws] <- %s\n", gText);
  long n;
  if (jsonInt(gText, "dwell_secs", &n)) {
    if (n > (long)MAX_DWELL_SECS) {
      Serial.printf("[ws] dwell %ld s clamped to %u s (SAMD51 limit)\n", n,
                    (unsigned)MAX_DWELL_SECS);
      n = MAX_DWELL_SECS;
    }
    if (n < 1) n = 1;
    gDwellMs = (uint32_t)n * 1000u;
  }
  if (jsonInt(gText, "brightness", &n)) {
    gBrightness = (uint8_t)(n < 0 ? 0 : (n > 100 ? 100 : n));
  }
  if (jsonTrue(gText, "immediate")) {
    // The SAMD51 only pulls at the end of its current dwell (protocol has no
    // "interrupt" signal), so this shows within <= one dwell, not instantly.
    Serial.println("[ws] immediate: image will show at the end of the current dwell");
  }
  char otaUrl[WS_TEXT_MAX];
  jsonString(gText, "ota_url", otaUrl, sizeof(otaUrl));
  if (otaUrl[0]) otaRequest(otaUrl);  // loop() runs it
  char status[16];
  jsonString(gText, "status", status, sizeof(status));
  if (strcmp(status, "error") == 0) {
    char message[96];
    jsonString(gText, "message", message, sizeof(message));
    Serial.printf("[ws] server error: %s\n", message);
    noteFetchFailure(ERR_SERVER_ERROR);
  }
}

static void handleBinary() {
  gImages++;
  HEALTH_INC(imagesReceived);
  int counter = ++gCounter;
  uint32_t dwellMs = gDwellMs;
  gDwellMs = DEFAULT_DWELL_MS;  // the server sends dwell_secs before every image

  if (gDiscard) {
    gDropped++;
    if (strcmp(gDiscardWhy, "slot busy") == 0) {
      HEALTH_INC(noMemorySkips);
    } else {
      HEALTH_INC(oversizeSkips);
    }
    Serial.printf("[ws] image #%d dropped: %u bytes, %s (cap %u). ACKing so the "
                  "server moves on; see README (TRONBYT_MAX_CHUNK_SIZE_ESP)\n",
                  counter, (unsigned)gDiscardBytes, gDiscardWhy,
                  (unsigned)WEBP_BUFFER_BYTES);
    noteFetchFailure(strcmp(gDiscardWhy, "slot busy") == 0 ? ERR_NO_MEMORY
                                                           : ERR_BODY_TOO_LARGE);
    sendAck("queued", counter);
    sendAck("displaying", counter);
    return;
  }

  // The WebP is in the shared buffer and we hold the slot in BUILDING:
  // validate, plan, publish (or give the slot back on failure).
  uint32_t id = 0;
  size_t bytes = gBodyLen;
  gBuilding = false;  // buildAndPublish() publishes or aborts the build
  AnimError err = buildAndPublish(gBodyLen, dwellMs, gBrightness, &id);
  gBody = nullptr;
  gBodyLen = 0;
  logHeap("after build");
  if (err == ERR_NONE) {
    sendAck("queued", counter);
    gAwaiting = true;
    gAwaitId = id;
    gAwaitCounter = counter;
  } else {
    gDropped++;
    Serial.printf("[ws] image #%d (%u bytes) not shown: error %u (%s); ACKing\n",
                  counter, (unsigned)bytes, (unsigned)err, animErrorName(err));
    sendAck("queued", counter);
    sendAck("displaying", counter);
  }
}

static void messageComplete() {
  if (gMsg == MSG_TEXT) handleText();
  if (gMsg == MSG_BINARY) handleBinary();
  resetMessage();
}

// Called at the start of every data frame, after the first read (which put
// `n` bytes of payload into gScratch).
static bool frameStart(int opcode, int payloadLen) {
  if (opcode == WS_TRANSPORT_OPCODES_TEXT || opcode == WS_TRANSPORT_OPCODES_BINARY) {
    if (gMsg != MSG_NONE) {
      Serial.println("[ws] new message before the previous one ended; dropping it");
      resetMessage();
    }
    gMsg = opcode == WS_TRANSPORT_OPCODES_TEXT ? MSG_TEXT : MSG_BINARY;
  } else if (opcode == WS_TRANSPORT_OPCODES_CONT) {
    if (gMsg == MSG_NONE) return false;  // stray continuation: drain it
  } else {
    return false;
  }

  if (gMsg == MSG_BINARY && !gDiscard && !gBuilding) {
    // First frame of a binary message: claim the slot and its WebP buffer.
    // An image arriving while the previous one is still READY (a pushed or
    // "immediate" image) replaces it; the server no longer waits for the old
    // one, so its ACK is dropped rather than sent (a stray "displaying"
    // would be taken as the ACK for this new image).
    if (gAnim.state == TL_ANIM_READY) {
      Serial.printf("[ws] replacing not-yet-shown image id %u\n", (unsigned)gAnim.id);
      animInvalidateReady();
      gAwaiting = false;
    }
    if (animBeginBuild()) {
      gBuilding = true;
      gBody = animWebpBuffer();
      gBodyLen = 0;
    } else {
      gDiscard = true;  // cannot happen: only this loop builds
      gDiscardWhy = "slot busy";
    }
  }
  if (gMsg == MSG_BINARY) {
    // Receive progress for the out-of-memory snapshot (anim.cpp).
    if (!gRx.active) {
      gRx.startMs = millis();
      gRx.total = 0;
      gRx.buffered = 0;
      gRx.active = 1;
    }
    gRx.total = gRx.total + (uint32_t)payloadLen;
  }
  if (gMsg == MSG_BINARY && !gDiscard) {
    // The message must fit the boot-time buffer; anything bigger is drained
    // through the 1 KB scratch buffer and never stored.
    if (gBodyLen + (size_t)payloadLen > animWebpCapacity()) {
      gDiscard = true;
      gDiscardWhy = "over WS_MAX_CHUNK_BYTES";
      gDiscardBytes = gBodyLen;
      gBodyLen = 0;
      gBody = nullptr;
      if (gBuilding) animAbortBuild();
      gBuilding = false;
    }
  }
  return true;
}

static void consume(const uint8_t *data, int n, bool inPlace) {
  if (n <= 0) return;
  if (gMsg == MSG_TEXT) {
    for (int i = 0; i < n; i++) {
      if (gTextLen + 1 < sizeof(gText)) {
        gText[gTextLen++] = (char)data[i];
      } else {
        gTextOverflow = true;
      }
    }
  } else if (gMsg == MSG_BINARY) {
    gRx.buffered = gRx.buffered + (uint32_t)n;
    if (gDiscard) {
      gDiscardBytes += (size_t)n;
    } else {
      if (!inPlace) memcpy(gBody + gBodyLen, data, (size_t)n);
      gBodyLen += (size_t)n;
    }
  }
}

static bool gFrameIsData = false;  // current frame belongs to gMsg

static void frameDone() {
  gFrameRemaining = 0;
  if (gFrameIsData && gFrameFin && gMsg != MSG_NONE) {
    gRx.active = 0;  // complete: the decode that follows is of this message
    messageComplete();
  }
}

// Read whatever has arrived, for at most ~100 ms.
static void pump() {
  uint32_t start = millis();
  while (gConnected && millis() - start < 100) {
    uint32_t now = millis();
    if (gFrameRemaining == 0) {
      int pr = esp_transport_poll_read(gWs, 0);
      if (pr < 0) {
        disconnect("poll error");
        return;
      }
      if (pr == 0) return;  // nothing waiting

      int r = esp_transport_read(gWs, (char *)gScratch, sizeof(gScratch),
                                 WS_READ_TIMEOUT_MS);
      if (r < 0) {
        disconnect("read error / closed by server");
        return;
      }
      int opcode = esp_transport_ws_get_read_opcode(gWs);
      if (r == 0) {
        // Ping (auto-answered), pong, close, or an empty data frame.
        if (esp_transport_ws_poll_connection_closed(gWs, 0) > 0) {
          disconnect("closed by server");
          return;
        }
        if (opcode == WS_TRANSPORT_OPCODES_NONE) {
          // Control frame consumed by the transport. If this keeps happening
          // with nothing behind it, the socket is half-dead.
          if (++gZeroReads > 50) {
            disconnect("socket readable but no frames");
            return;
          }
          gLastRxMs = now;
          continue;
        }
        gZeroReads = 0;
        gLastRxMs = now;
        if (opcode == WS_TRANSPORT_OPCODES_CLOSE) {
          disconnect("close frame");
          return;
        }
        gFrameFin = esp_transport_ws_get_fin_flag(gWs);
        gFrameIsData = frameStart(opcode, 0);
        frameDone();
        continue;
      }
      gZeroReads = 0;
      gLastRxMs = now;
      int payloadLen = esp_transport_ws_get_read_payload_len(gWs);
      gFrameFin = esp_transport_ws_get_fin_flag(gWs);
      gFrameIsData = frameStart(opcode, payloadLen);
      gFrameRemaining = payloadLen - r;
      if (gFrameIsData) consume(gScratch, r, false);
      if (gFrameRemaining <= 0) frameDone();
    } else {
      // Rest of the current frame: straight into the body when storing it.
      uint8_t *dst = gScratch;
      int want = gFrameRemaining < (int)sizeof(gScratch) ? gFrameRemaining
                                                          : (int)sizeof(gScratch);
      bool inPlace = false;
      if (gFrameIsData && gMsg == MSG_BINARY && !gDiscard) {
        dst = gBody + gBodyLen;
        want = gFrameRemaining;  // buffer was sized to the end of this frame
        inPlace = true;
      }
      int r = esp_transport_read(gWs, (char *)dst, want, WS_READ_TIMEOUT_MS);
      if (r < 0) {
        disconnect("read error mid-frame");
        return;
      }
      if (r == 0) {
        if (now - gLastRxMs > WS_STALL_TIMEOUT_MS) {
          disconnect("message stalled");
        }
        return;  // try again next loop()
      }
      gLastRxMs = now;
      if (gFrameIsData) consume(dst, r, inPlace);
      gFrameRemaining -= r;
      if (gFrameRemaining <= 0) frameDone();
    }
  }
}

// "displaying" ACK: owed once the SAMD51 has pulled the image (it sends
// RELEASE as it starts showing it), or once the image left the slot some
// other way (SKIP, never pulled for READY_MAX_AGE_MS) so the server moves on.
static void serviceAck() {
  if (gSkipRequested) {
    gSkipRequested = false;
    if (gAnim.state == TL_ANIM_READY) animRelease(gAnim.id);
  }
  if (animDiscardIfOlderThan(READY_MAX_AGE_MS)) {
    Serial.println("[ws] READY image never pulled by the SAMD51; dropping it");
  }
  if (!gAwaiting) return;
  bool pulled = gPulledAnimId == gAwaitId;
  bool gone = !(gAnim.state == TL_ANIM_READY && gAnim.id == gAwaitId);
  if (pulled || gone) {
    if (!pulled) Serial.printf("[ws] image id %u left the slot unshown\n", (unsigned)gAwaitId);
    gAwaiting = false;
    sendAck("displaying", gAwaitCounter);
  }
}

void wsConfigure(const char *baseUrl, const char *deviceId, const char *apiKey) {
  gRx.sockFd = -1;
  gUrlOk = parseBaseUrl(baseUrl, deviceId, apiKey);
}

void wsService(bool wifiUp) {
  if (!gUrlOk) return;

  if (!wifiUp) {
    if (gConnected) disconnect("WiFi down");
    return;
  }
  uint32_t now = millis();
  if (!gConnected) {
    if ((int32_t)(now - gNextConnectMs) >= 0) tryConnect();
    return;
  }

  serviceAck();
  pump();
  if (!gConnected) return;

  now = millis();
  if (now - gLastRxMs > WS_SILENT_TIMEOUT_MS) {
    disconnect("silent too long (no pong)");
    return;
  }
  if (now - gLastPingMs > WS_PING_INTERVAL_MS && gMsg == MSG_NONE) {
    gLastPingMs = now;
    int rc = esp_transport_ws_send_raw(
        gWs, (ws_transport_opcodes_t)(WS_TRANSPORT_OPCODES_PING | WS_TRANSPORT_OPCODES_FIN),
        nullptr, 0, 5000);
    if (rc < 0) disconnect("ping send failed");
  }

  static uint32_t lastLog = 0;
  if (now - lastLog > 60000) {
    lastLog = now;
    Serial.printf("[ws] up, %u images (%u dropped), counter %d, awaiting %s\n",
                  (unsigned)gImages, (unsigned)gDropped, gCounter,
                  gAwaiting ? "displaying ACK" : "next image");
  }
}

void wsClose(const char *why) {
  if (gConnected) disconnect(why);
  if (gWs) esp_transport_destroy(gWs);
  if (gBase) esp_transport_destroy(gBase);
  gWs = gBase = nullptr;
}

#else  // !TRONBYT_TRANSPORT_WS

void wsConfigure(const char *, const char *, const char *) {}
void wsService(bool) {}
void wsClose(const char *) {}

#endif
