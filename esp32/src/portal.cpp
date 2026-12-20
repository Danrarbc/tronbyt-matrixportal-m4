// WiFi setup mode (0.4.0): access point "Tronbyt-M4-XXXX", a DNS server that
// answers every name with the portal's address (so phones pop up their
// "sign in to network" page), and one small form for the WiFi network and
// the Tronbyt connection. Saving writes NVS and restarts.
//
// Entered from setup() only, instead of the normal pipeline: the WebSocket
// client, the /status server and the decoder never run in this mode, and
// every object here is allocated on the heap inside portalRun(), so normal
// mode carries none of it. The SPI link task keeps running and reports
// TL_WIFI_SETUP, so the SAMD51 shows "SETUP" and the access point name.
//
// The form is served only on the access point's own address; a request that
// arrives on any other interface is refused.

#include "portal.h"

#include <Arduino.h>
#include <DNSServer.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_system.h>

#include "config.h"
#include "link_slave.h"
#include "pipeline.h"
#include "restart.h"
#include "tbl_link.h"

// ---- boot request (survives ESP.restart(), cleared on power-on / EN) ----
RTC_NOINIT_ATTR static uint32_t gBootRequest;
#define BOOT_REQUEST_MAGIC 0x5E7A0000u

uint8_t portalTakeBootRequest() {
  uint32_t v = gBootRequest;
  gBootRequest = 0;
  if (esp_reset_reason() != ESP_RST_SW) return TL_SETUP_REASON_NONE;
  if ((v & 0xFFFFFF00u) != BOOT_REQUEST_MAGIC) return TL_SETUP_REASON_NONE;
  uint8_t r = (uint8_t)(v & 0xFFu);
  if (r < TL_SETUP_REASON_NO_CONFIG || r > TL_SETUP_REASON_NO_SERVER) return TL_SETUP_REASON_NONE;
  return r;
}

void portalRestartInto(uint8_t reason) {
  gBootRequest = BOOT_REQUEST_MAGIC | reason;
  Serial.printf("[setup] restarting into setup mode (reason %u)\n", (unsigned)reason);
  plannedRestart("setup mode");
}

// ---- portal state: all heap, created in portalRun() ----
struct ScanEntry {
  char ssid[SETTINGS_SSID_MAX + 1];
  int8_t rssi;
  bool open;
};
#define SCAN_MAX 20

struct PortalState {
  WebServer web{80};
  DNSServer dns;
  Settings cur;           // effective settings at boot (form defaults)
  ScanEntry scan[SCAN_MAX];
  int scanCount = 0;
  char apName[24];
  IPAddress apIp;
  uint8_t reason = 0;
  uint32_t restartAtMs = 0;   // 0 = no restart scheduled
  bool staAttempt = false;
  uint32_t staAttemptStartMs = 0;
  uint32_t lastStaAttemptMs = 0;
};
static PortalState *P = nullptr;

static const char *reasonText(uint8_t r) {
  switch (r) {
    case TL_SETUP_REASON_NO_CONFIG: return "no WiFi network is configured yet";
    case TL_SETUP_REASON_JOIN_FAILED: return "the saved WiFi network could not be joined for 3 minutes (still retrying once a minute)";
    case TL_SETUP_REASON_REQUESTED: return "setup was requested with the button";
    case TL_SETUP_REASON_NO_SERVER: return "the Tronbyt server is not configured yet";
    default: return "setup mode";
  }
}

static void appendEscaped(String &out, const char *s) {
  for (; *s; s++) {
    switch (*s) {
      case '&': out += F("&amp;"); break;
      case '<': out += F("&lt;"); break;
      case '>': out += F("&gt;"); break;
      case '"': out += F("&quot;"); break;
      case '\'': out += F("&#39;"); break;
      default: out += *s; break;
    }
  }
}

static bool fromAccessPoint() {
  return P->web.client().localIP() == P->apIp;
}

static void doScan() {
  if (P->staAttempt) {  // a scan fails while the station is connecting
    WiFi.disconnect();
    P->staAttempt = false;
  }
  Serial.println("[setup] scanning for networks");
  int n = WiFi.scanNetworks(false, false);
  P->scanCount = 0;
  for (int i = 0; i < n && P->scanCount < SCAN_MAX; i++) {
    String ssid = WiFi.SSID(i);
    if (ssid.length() == 0 || ssid.length() > SETTINGS_SSID_MAX) continue;
    bool dup = false;
    for (int j = 0; j < P->scanCount; j++) {
      if (strcmp(P->scan[j].ssid, ssid.c_str()) == 0) {
        dup = true;
        if (WiFi.RSSI(i) > P->scan[j].rssi) P->scan[j].rssi = (int8_t)WiFi.RSSI(i);
        break;
      }
    }
    if (dup) continue;
    ScanEntry &e = P->scan[P->scanCount++];
    snprintf(e.ssid, sizeof(e.ssid), "%s", ssid.c_str());
    e.rssi = (int8_t)WiFi.RSSI(i);
    e.open = WiFi.encryptionType(i) == WIFI_AUTH_OPEN;
  }
  WiFi.scanDelete();
  // Strongest first.
  for (int i = 1; i < P->scanCount; i++) {
    for (int j = i; j > 0 && P->scan[j].rssi > P->scan[j - 1].rssi; j--) {
      ScanEntry t = P->scan[j];
      P->scan[j] = P->scan[j - 1];
      P->scan[j - 1] = t;
    }
  }
  Serial.printf("[setup] %d networks found\n", P->scanCount);
}

// Form values shown to the user. Never contains the WiFi password or the
// API key: those fields are always rendered empty.
struct FormValues {
  String ssid;
  String tronbyt;
  String base;
  String device;
};

static String tronbytDisplayUrl(const Settings &s) {
  if (s.baseUrl[0] == '\0') return String();
  String url = s.baseUrl;
  if (s.deviceId[0] == '\0') return url;
#if TRONBYT_TRANSPORT_WS
  if (url.startsWith("https://")) {
    url = "wss://" + url.substring(8);
  } else if (url.startsWith("http://")) {
    url = "ws://" + url.substring(7);
  }
  return url + "/" + s.deviceId + "/ws";
#else
  return url + "/" + s.deviceId + "/next";
#endif
}

static void sendPage(int code, const char *message, bool error, const FormValues &v) {
  String h;
  h.reserve(5200);
  h += F("<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
         "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
         "<title>Tronbyt M4 setup</title><style>"
         "body{font-family:system-ui,sans-serif;max-width:32em;margin:1em auto;padding:0 1em;color:#222}"
         "label{display:block;margin-top:1em;font-weight:600}"
         "input,select{width:100%;box-sizing:border-box;padding:.5em;font-size:1em;margin-top:.25em}"
         ".cb{display:flex;align-items:center;gap:.5em;font-weight:400}.cb input{width:auto;margin:0}"
         "small{color:#555}.msg{padding:.6em;border-radius:4px}.err{background:#fdd}.ok{background:#dfd}"
         "button{margin-top:1.5em;padding:.7em 1.4em;font-size:1em}details{margin-top:1em}"
         "</style></head><body><h2>Tronbyt &middot; Matrix Portal M4</h2><p><small>");
  appendEscaped(h, P->apName);
  h += F(" &middot; firmware " FIRMWARE_VERSION " &middot; ");
  h += reasonText(P->reason);
  h += F("</small></p>");
  if (message && message[0]) {
    h += error ? F("<p class=\"msg err\">") : F("<p class=\"msg ok\">");
    appendEscaped(h, message);
    h += F("</p>");
  }

  h += F("<form method=\"post\" action=\"/save\"><label for=\"pick\">WiFi network</label>"
         "<select id=\"pick\" name=\"ssid_pick\" onchange=\"if(this.value)this.form.ssid.value=this.value\">"
         "<option value=\"\">Choose a network, or type its name below</option>");
  for (int i = 0; i < P->scanCount; i++) {
    h += F("<option value=\"");
    appendEscaped(h, P->scan[i].ssid);
    h += F("\">");
    appendEscaped(h, P->scan[i].ssid);
    h += F(" (");
    h += String((int)P->scan[i].rssi);
    h += P->scan[i].open ? F(" dBm, open)") : F(" dBm)");
    h += F("</option>");
  }
  h += F("</select><input name=\"ssid\" maxlength=\"32\" placeholder=\"network name (SSID)\" "
         "autocapitalize=\"none\" autocorrect=\"off\" oninput=\"this.form.ssid_pick.value=''\" value=\"");
  appendEscaped(h, v.ssid.c_str());
  h += F("\"><small><a href=\"/scan\">Scan again</a> (the setup network may drop for a few seconds)</small>"
         "<label for=\"pass\">WiFi password</label>"
         "<input id=\"pass\" type=\"password\" name=\"pass\" maxlength=\"64\" autocomplete=\"off\" placeholder=\"");
  h += P->cur.pass[0] ? F("leave blank to keep the saved password") : F("WiFi password");
  h += F("\"><label class=\"cb\"><input type=\"checkbox\" name=\"open\" value=\"1\">"
         "This network has no password</label>"
         "<label for=\"tb\">Tronbyt device URL</label>"
         "<input id=\"tb\" name=\"tronbyt\" autocapitalize=\"none\" autocorrect=\"off\" "
         "placeholder=\"ws://192.168.1.10:8000/abcd1234/ws\" value=\"");
  appendEscaped(h, v.tronbyt.c_str());
  h += F("\"><small>Paste the URL Tronbyt Manager shows for this device "
         "(ending in <code>/ws</code> or <code>/next</code>).</small>"
         "<details><summary>Or enter the server and the device ID separately</summary>"
         "<label for=\"base\">Server base URL</label>"
         "<input id=\"base\" name=\"base\" autocapitalize=\"none\" autocorrect=\"off\" "
         "placeholder=\"http://192.168.1.10:8000\" value=\"");
  appendEscaped(h, v.base.c_str());
  h += F("\"><label for=\"dev\">Device ID</label><input id=\"dev\" name=\"device\" maxlength=\"64\" "
         "autocapitalize=\"none\" autocorrect=\"off\" value=\"");
  appendEscaped(h, v.device.c_str());
  h += F("\"><small>Used only for what the URL above does not contain.</small></details>"
         "<label for=\"key\">Tronbyt API key (optional)</label>"
         "<input id=\"key\" type=\"password\" name=\"key\" maxlength=\"128\" autocomplete=\"off\" placeholder=\"");
  h += P->cur.apiKey[0] ? F("leave blank to keep the saved key") : F("only if your server requires one");
  h += F("\">");
  if (P->cur.apiKey[0]) {
    h += F("<label class=\"cb\"><input type=\"checkbox\" name=\"nokey\" value=\"1\">"
           "Remove the saved API key</label>");
  }
  h += F("<button type=\"submit\">Save and restart</button></form>"
         "<form method=\"post\" action=\"/forget\" onsubmit=\"return confirm('Erase all saved settings?')\">"
         "<button type=\"submit\">Forget saved settings</button></form>"
         "<p><small>Saved passwords and keys are never shown here. This page exists only while "
         "the board is in setup mode.</small></p></body></html>");
  P->web.sendHeader("Cache-Control", "no-store");
  P->web.send(code, "text/html; charset=utf-8", h);
}

static FormValues defaultValues() {
  FormValues v;
  v.ssid = P->cur.ssid;
  v.tronbyt = tronbytDisplayUrl(P->cur);
  return v;
}

static void sendSimple(int code, const char *title, const char *text) {
  String h;
  h.reserve(600);
  h += F("<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
         "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
         "<title>Tronbyt M4 setup</title></head>"
         "<body style=\"font-family:system-ui,sans-serif;max-width:32em;margin:1em auto;padding:0 1em\"><h2>");
  appendEscaped(h, title);
  h += F("</h2><p>");
  appendEscaped(h, text);
  h += F("</p></body></html>");
  P->web.sendHeader("Cache-Control", "no-store");
  P->web.send(code, "text/html; charset=utf-8", h);
}

static bool redirectToPortal() {
  // Captive-portal detection (Android generate_204, Apple hotspot-detect,
  // Windows connecttest, ...) and any other host: send it to the form.
  String host = P->web.hostHeader();
  if (host.length() == 0 || host == P->apIp.toString()) return false;
  P->web.sendHeader("Location", String("http://") + P->apIp.toString() + "/", true);
  P->web.send(302, "text/plain", "");
  return true;
}

static void handleRoot() {
  if (!fromAccessPoint()) {
    P->web.send(403, "text/plain", "setup is only available on the setup access point\n");
    return;
  }
  if (redirectToPortal()) return;
  sendPage(200, nullptr, false, defaultValues());
}

static void handleScan() {
  if (!fromAccessPoint()) {
    P->web.send(403, "text/plain", "forbidden\n");
    return;
  }
  doScan();
  P->web.sendHeader("Location", String("http://") + P->apIp.toString() + "/", true);
  P->web.send(303, "text/plain", "");
}

static bool printableNoSpace(const String &s) {
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c <= ' ' || c > '~') return false;
  }
  return true;
}

static bool validWpaPassphrase(const String &p) {
  if (p.length() >= 8 && p.length() <= 63) {
    for (size_t i = 0; i < p.length(); i++) {
      if (p[i] < ' ' || p[i] > '~') return false;
    }
    return true;
  }
  if (p.length() == 64) {
    for (size_t i = 0; i < 64; i++) {
      if (!isxdigit((unsigned char)p[i])) return false;
    }
    return true;
  }
  return false;
}

static void handleSave() {
  WebServer &w = P->web;
  if (!fromAccessPoint()) {
    w.send(403, "text/plain", "forbidden\n");
    return;
  }
  FormValues v;
  v.ssid = w.arg("ssid");
  v.ssid.trim();
  String pick = w.arg("ssid_pick");
  if (pick.length() > 0) v.ssid = pick;
  v.tronbyt = w.arg("tronbyt");
  v.tronbyt.trim();
  v.base = w.arg("base");
  v.base.trim();
  v.device = w.arg("device");
  v.device.trim();
  // Secrets: read, never echoed.
  String pass = w.arg("pass");
  String key = w.arg("key");
  key.trim();
  bool open = w.arg("open") == "1";
  bool noKey = w.arg("nokey") == "1";

  Settings s;
  memset(&s, 0, sizeof(s));

  // WiFi
  if (v.ssid.length() == 0) {
    sendPage(400, "Choose or type the WiFi network name.", true, v);
    return;
  }
  if (v.ssid.length() > SETTINGS_SSID_MAX) {
    sendPage(400, "The WiFi network name is longer than 32 characters.", true, v);
    return;
  }
  snprintf(s.ssid, sizeof(s.ssid), "%s", v.ssid.c_str());
  if (open) {
    s.pass[0] = '\0';
  } else if (pass.length() == 0) {
    if (strcmp(s.ssid, P->cur.ssid) == 0 && P->cur.pass[0] != '\0') {
      snprintf(s.pass, sizeof(s.pass), "%s", P->cur.pass);  // keep the saved one
    } else {
      sendPage(400, "Enter the WiFi password, or tick \"This network has no password\".", true, v);
      return;
    }
  } else if (!validWpaPassphrase(pass)) {
    sendPage(400, "A WiFi password has 8 to 63 characters (or 64 hex digits).", true, v);
    return;
  } else {
    snprintf(s.pass, sizeof(s.pass), "%s", pass.c_str());
  }

  // Tronbyt: the URL first, the separate fields for whatever it lacks.
  const char *err = nullptr;
  char base[SETTINGS_URL_MAX + 1] = "";
  char dev[SETTINGS_DEVICE_MAX + 1] = "";
  if (v.tronbyt.length() > 0 &&
      !settingsParseTronbytUrl(v.tronbyt.c_str(), base, sizeof(base), dev, sizeof(dev), &err)) {
    String m = String("Tronbyt URL: ") + err + ".";
    sendPage(400, m.c_str(), true, v);
    return;
  }
  if (base[0] == '\0' && v.base.length() > 0) {
    char devFromBase[SETTINGS_DEVICE_MAX + 1] = "";
    if (!settingsParseTronbytUrl(v.base.c_str(), base, sizeof(base), devFromBase,
                                 sizeof(devFromBase), &err)) {
      String m = String("Server base URL: ") + err + ".";
      sendPage(400, m.c_str(), true, v);
      return;
    }
    if (dev[0] == '\0' && devFromBase[0] != '\0') snprintf(dev, sizeof(dev), "%s", devFromBase);
  }
  if (dev[0] == '\0' && v.device.length() > 0) {
    if (!settingsValidDeviceId(v.device.c_str())) {
      sendPage(400, "The device ID may contain only letters, digits, '-', '_' and '.'.", true, v);
      return;
    }
    snprintf(dev, sizeof(dev), "%s", v.device.c_str());
  }
  if (base[0] == '\0' || dev[0] == '\0') {
    sendPage(400, "Enter the Tronbyt device URL from Tronbyt Manager (or the server and the device ID).",
             true, v);
    return;
  }
  snprintf(s.baseUrl, sizeof(s.baseUrl), "%s", base);
  snprintf(s.deviceId, sizeof(s.deviceId), "%s", dev);

  // API key: blank keeps the saved one.
  if (noKey) {
    s.apiKey[0] = '\0';
  } else if (key.length() == 0) {
    snprintf(s.apiKey, sizeof(s.apiKey), "%s", P->cur.apiKey);
  } else if (key.length() > SETTINGS_KEY_MAX || !printableNoSpace(key)) {
    sendPage(400, "The API key must be at most 128 printable characters without spaces.", true, v);
    return;
  } else {
    snprintf(s.apiKey, sizeof(s.apiKey), "%s", key.c_str());
  }

  if (!settingsSave(&s)) {
    sendPage(500, "Could not write the settings to flash. Try again.", true, v);
    return;
  }
  // Log only what is not secret.
  Serial.printf("[setup] saved: WiFi \"%s\" (%s), Tronbyt %s, device %s, API key %s\n", s.ssid,
                s.pass[0] ? "password set" : "open", s.baseUrl, s.deviceId,
                s.apiKey[0] ? "set" : "none");
  String text = String("The board restarts now and joins \"") + s.ssid +
                "\". The panel shows Tronbyt content within about a minute. If it cannot "
                "join the network within 3 minutes, this setup network comes back.";
  sendSimple(200, "Saved", text.c_str());
  P->restartAtMs = millis() + 1500;
  if (P->restartAtMs == 0) P->restartAtMs = 1;
}

static void handleForget() {
  if (!fromAccessPoint()) {
    P->web.send(403, "text/plain", "forbidden\n");
    return;
  }
  bool ok = settingsErase();
  Serial.printf("[setup] saved settings erased (%s)\n", ok ? "ok" : "failed");
  sendSimple(ok ? 200 : 500, ok ? "Settings erased" : "Erase failed",
             ok ? "The board restarts in setup mode." : "Could not erase the settings. Try again.");
  if (ok) {
    P->restartAtMs = millis() + 1500;
    if (P->restartAtMs == 0) P->restartAtMs = 1;
  }
}

static void handleNotFound() {
  if (!fromAccessPoint()) {
    P->web.send(403, "text/plain", "forbidden\n");
    return;
  }
  P->web.sendHeader("Location", String("http://") + P->apIp.toString() + "/", true);
  P->web.send(302, "text/plain", "");
}

void portalRun(uint8_t reason, const Settings &current) {
  gLinkStatus.wifiState = TL_WIFI_SETUP;
  gSetupReason = reason;

  P = new PortalState();
  if (!P) {
    Serial.println("[setup] out of memory; restarting");
    delay(1000);
    ESP.restart();
  }
  P->cur = current;
  P->reason = reason;
  settingsApName(P->apName, sizeof(P->apName));

  WiFi.persistent(false);
  WiFi.setAutoReconnect(false);
  WiFi.mode(WIFI_AP_STA);
  WiFi.setSleep(false);
  const char *apPass = strlen(SETUP_AP_PASSWORD) >= 8 ? SETUP_AP_PASSWORD : nullptr;
  if (!WiFi.softAP(P->apName, apPass, SETUP_AP_CHANNEL, 0, 4)) {
    Serial.println("[setup] softAP failed; restarting");
    delay(1000);
    ESP.restart();
  }
  delay(100);
  P->apIp = WiFi.softAPIP();
  Serial.printf("[setup] %s. Access point \"%s\" (%s), portal http://%s/\n", reasonText(reason),
                P->apName, apPass ? "WPA2" : "open", P->apIp.toString().c_str());

  doScan();

  P->dns.setErrorReplyCode(DNSReplyCode::NoError);
  P->dns.start(53, "*", P->apIp);
  P->web.on("/", HTTP_GET, handleRoot);
  P->web.on("/scan", HTTP_GET, handleScan);
  P->web.on("/save", HTTP_POST, handleSave);
  P->web.on("/forget", HTTP_POST, handleForget);
  P->web.onNotFound(handleNotFound);
  P->web.begin();
  logHeap("setup mode");

  // Leaving setup mode by itself only makes sense with complete settings.
  // Without a server, normal mode would come straight back here: joining the
  // saved network again would loop.
  const bool complete =
      P->cur.ssid[0] != '\0' && P->cur.baseUrl[0] != '\0' && P->cur.deviceId[0] != '\0';
  const bool retrySta = reason == TL_SETUP_REASON_JOIN_FAILED && complete;
  const bool idleExit = reason == TL_SETUP_REASON_REQUESTED && complete;
  uint32_t lastClientMs = millis();
  P->lastStaAttemptMs = millis();
  uint32_t lastLogMs = millis();

  for (;;) {
    P->dns.processNextRequest();
    P->web.handleClient();
    uint32_t now = millis();
    int stations = WiFi.softAPgetStationNum();
    if (stations > 0) lastClientMs = now;

    if (P->restartAtMs != 0 && (int32_t)(now - P->restartAtMs) >= 0) {
      plannedRestart("settings changed");
    }

    if (retrySta) {
      if (WiFi.status() == WL_CONNECTED) {
        Serial.printf("[setup] joined \"%s\" again\n", P->cur.ssid);
        plannedRestart("back to normal mode");
      }
      if (P->staAttempt && now - P->staAttemptStartMs > SETUP_STA_ATTEMPT_MS) {
        WiFi.disconnect();
        P->staAttempt = false;
      }
      // Connecting makes the access point follow the station's channel
      // search, which drops phones on it: only try while nobody is there.
      if (!P->staAttempt && P->restartAtMs == 0 && stations == 0 &&
          now - P->lastStaAttemptMs > SETUP_STA_RETRY_MS) {
        Serial.printf("[setup] trying \"%s\" again\n", P->cur.ssid);
        P->lastStaAttemptMs = now;
        P->staAttemptStartMs = now;
        P->staAttempt = true;
        WiFi.begin(P->cur.ssid, P->cur.pass);
      }
    }

    if (idleExit && P->restartAtMs == 0 && now - lastClientMs > SETUP_IDLE_EXIT_MS) {
      plannedRestart("nobody used setup for 10 min");
    }

    if (now - lastLogMs > 60000) {
      lastLogMs = now;
      Serial.printf("[setup] waiting: %d client(s) on \"%s\"; free heap %u\n", stations, P->apName,
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    }
    delay(2);
  }
}
