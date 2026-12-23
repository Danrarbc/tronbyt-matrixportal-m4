#include "tronbyt.h"

#include <Arduino.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "ota.h"
#include "settings.h"

TlStatusReq gSamdTelemetry;
volatile bool gSamdTelemetryValid = false;
volatile uint32_t gSamdBuild = 0;
int16_t gLastHttpStatus = 0;

// A Stream that writes the body into the boot-time WebP buffer
// (animWebpBuffer(), WEBP_BUFFER_BYTES). HTTPClient::writeToStream() handles
// both Content-Length and chunked bodies, so this is all we need. The caller
// holds the animation slot in BUILDING while this runs.
class BodyBuffer : public Stream {
 public:
  size_t write(uint8_t b) override { return write(&b, 1); }
  size_t write(const uint8_t *buffer, size_t size) override {
    if (overflow_) return 0;
    if (length_ + size > animWebpCapacity()) {
      overflow_ = true;
      return 0;
    }
    memcpy(animWebpBuffer() + length_, buffer, size);
    length_ += size;
    return size;
  }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  void flush() override {}

  size_t length() const { return length_; }
  bool overflow() const { return overflow_; }

 private:
  size_t length_ = 0;
  bool overflow_ = false;
};

// The URL and API key are not kept in RAM between fetches: tronbytFetch()
// reads the settings (NVS / secrets.h) into a stack copy each time.
void tronbytConfigure(const char *baseUrl, const char *deviceId, const char *apiKey) {
  (void)apiKey;
  if (!TRONBYT_TRANSPORT_WS && (baseUrl[0] == '\0' || deviceId[0] == '\0')) {
    Serial.println("[http] no Tronbyt server / device id configured; use the setup portal");
  }
}

[[maybe_unused]] static long headerLong(HTTPClient &http, const char *name, long fallback) {
  String v = http.header(name);
  v.trim();
  if (v.length() == 0) return fallback;
  char *end = nullptr;
  long parsed = strtol(v.c_str(), &end, 10);
  if (end == v.c_str() || parsed < 0) return fallback;
  return parsed;
}

[[maybe_unused]] static void addTelemetryHeaders(HTTPClient &http) {
  if (!gSamdTelemetryValid) return;
  TlStatusReq t = gSamdTelemetry;
  http.addHeader("X-M4-Uptime", String(t.uptime_s));
  http.addHeader("X-M4-RSSI", String(WiFi.RSSI()));
  http.addHeader("X-M4-Resets", String(t.resets));
  http.addHeader("X-M4-Error", String(t.last_error));
  http.addHeader("X-M4-ResetCause", String(t.reset_cause));
  http.addHeader("X-M4-LinkErrors", String(t.link_errors));
  http.addHeader("X-M4-EspResets", String(t.esp_resets));
  http.addHeader("X-M4-Streams", String(t.anims_shown));
}

AnimError tronbytFetch(TronbytImage *out) {
  memset(out, 0, sizeof(*out));
#if TRONBYT_TRANSPORT_WS
  return ERR_HTTP_CONNECT;  // not used by the WebSocket build
#else
  if (WiFi.status() != WL_CONNECTED) return ERR_WIFI_DOWN;
  Settings settings;
  settingsLoad(&settings);
  if (settings.baseUrl[0] == '\0' || settings.deviceId[0] == '\0') return ERR_HTTP_CONNECT;

  String url = settings.baseUrl;
  url += "/";
  url += settings.deviceId;
  url += "/next";

  // Allocated per fetch: WiFiClientSecure's TLS buffers (~40 KB) are only
  // held while the request is in flight, never during decode.
  bool tls = url.startsWith("https://");
  WiFiClient *client;
  if (tls) {
    WiFiClientSecure *secure = new WiFiClientSecure();
    secure->setInsecure();  // see README: no CA bundle on a 4 MB no-PSRAM part
    client = secure;
  } else {
    client = new WiFiClient();
  }
  if (!client) return ERR_NO_MEMORY;

  AnimError result = ERR_NONE;
  {
    HTTPClient http;
    http.setConnectTimeout(8000);
    http.setTimeout(HTTP_TIMEOUT_MS);
    http.setReuse(false);
    if (!http.begin(*client, url)) {
      delete client;
      return ERR_HTTP_CONNECT;
    }
    http.addHeader("X-Firmware-Version", FIRMWARE_VERSION);
    http.addHeader("X-Firmware-Type", FIRMWARE_TYPE);
    if (settings.apiKey[0] != '\0') {
      http.addHeader("Authorization", String("Bearer ") + settings.apiKey);
    }
    addTelemetryHeaders(http);
    const char *wanted[] = {"Tronbyt-Dwell-Secs", "Tronbyt-Brightness", "Tronbyt-OTA-URL"};
    http.collectHeaders(wanted, 3);

    int code = http.GET();
    gLastHttpStatus = (int16_t)code;
    if (code > 0) {
      String otaUrl = http.header("Tronbyt-OTA-URL");
      if (otaUrl.length() > 0) otaRequest(otaUrl.c_str());
    }
    if (code <= 0) {
      Serial.printf("[http] GET %s failed: %s\n", url.c_str(),
                    http.errorToString(code).c_str());
      result = ERR_HTTP_CONNECT;
    } else if (code != HTTP_CODE_OK) {
      Serial.printf("[http] GET %s -> HTTP %d\n", url.c_str(), code);
      result = ERR_HTTP_STATUS;
    } else {
      int size = http.getSize();  // -1 when chunked
      if (size > (int)MAX_WEBP_BYTES) {
        result = ERR_BODY_TOO_LARGE;
      } else {
        BodyBuffer body;
        int written = http.writeToStream(&body);
        if (body.overflow()) {
          result = ERR_BODY_TOO_LARGE;
        } else if (written < 0 || (size > 0 && body.length() != (size_t)size)) {
          Serial.printf("[http] body read failed (%d, %u/%d bytes)\n", written,
                        (unsigned)body.length(), size);
          result = ERR_BODY_READ;
        } else if (body.length() == 0) {
          result = ERR_EMPTY_BODY;
        } else {
          long dwell = headerLong(http, "Tronbyt-Dwell-Secs", -1);
          long bright = headerLong(http, "Tronbyt-Brightness", -1);
          out->dwellMs = dwell < 0 ? DEFAULT_DWELL_MS
                                   : (uint32_t)(dwell < 1 ? 1 : (dwell > (long)MAX_DWELL_SECS
                                                                     ? MAX_DWELL_SECS
                                                                     : dwell)) * 1000u;
          out->brightness = bright < 0 ? 100 : (uint8_t)(bright > 100 ? 100 : bright);
          out->length = body.length();
          out->webp = animWebpBuffer();
        }
      }
    }
    http.end();
  }
  delete client;
  return result;
#endif
}
