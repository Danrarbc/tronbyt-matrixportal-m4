#include "settings.h"

#include <Arduino.h>
#include <Preferences.h>
#include <esp_mac.h>
#include <stdio.h>
#include <string.h>

#include "config.h"

// Own namespace, so a rollback to NINA or an erase of this namespace leaves
// everything else alone.
#define NVS_NAMESPACE "tbm4"

static void copyStr(char *dst, size_t cap, const char *src) {
  snprintf(dst, cap, "%s", src ? src : "");
}

static void stripTrailingSlashes(char *s) {
  size_t n = strlen(s);
  while (n > 0 && s[n - 1] == '/') s[--n] = '\0';
}

static void loadOne(Preferences &prefs, bool open, const char *key, char *dst,
                    size_t cap, const char *fallback, uint8_t bit, uint8_t *mask) {
  if (open && prefs.isKey(key)) {
    dst[0] = '\0';
    prefs.getString(key, dst, cap);
    dst[cap - 1] = '\0';
    *mask |= bit;
  } else {
    copyStr(dst, cap, fallback);
  }
}

void settingsLoad(Settings *out) {
  memset(out, 0, sizeof(*out));
  Preferences prefs;
  // Read-only open fails if the namespace was never written: then every
  // value comes from secrets.h (or is empty).
  bool open = prefs.begin(NVS_NAMESPACE, true);
  loadOne(prefs, open, "ssid", out->ssid, sizeof(out->ssid), WIFI_SSID, SETTING_SSID, &out->fromNvs);
  loadOne(prefs, open, "pass", out->pass, sizeof(out->pass), WIFI_PASS, SETTING_PASS, &out->fromNvs);
  loadOne(prefs, open, "url", out->baseUrl, sizeof(out->baseUrl), TRONBYT_BASE_URL, SETTING_URL, &out->fromNvs);
  loadOne(prefs, open, "dev", out->deviceId, sizeof(out->deviceId), TRONBYT_DEVICE_ID, SETTING_DEVICE, &out->fromNvs);
  loadOne(prefs, open, "key", out->apiKey, sizeof(out->apiKey), TRONBYT_API_KEY, SETTING_KEY, &out->fromNvs);
  if (open) prefs.end();
  stripTrailingSlashes(out->baseUrl);
}

bool settingsSave(const Settings *s) {
  Preferences prefs;
  if (!prefs.begin(NVS_NAMESPACE, false)) return false;
  bool ok = prefs.putString("ssid", s->ssid) == strlen(s->ssid);
  ok = (prefs.putString("pass", s->pass) == strlen(s->pass)) && ok;
  ok = (prefs.putString("url", s->baseUrl) == strlen(s->baseUrl)) && ok;
  ok = (prefs.putString("dev", s->deviceId) == strlen(s->deviceId)) && ok;
  ok = (prefs.putString("key", s->apiKey) == strlen(s->apiKey)) && ok;
  // putString returns 0 both for an error and for an empty string; confirm
  // that every key exists.
  ok = ok && prefs.isKey("ssid") && prefs.isKey("pass") && prefs.isKey("url") &&
       prefs.isKey("dev") && prefs.isKey("key");
  prefs.end();
  return ok;
}

bool settingsErase() {
  Preferences prefs;
  if (!prefs.begin(NVS_NAMESPACE, false)) return false;
  bool ok = prefs.clear();
  prefs.end();
  return ok;
}

const char *settingsSource(const Settings *s) {
  if (s->ssid[0] == '\0' && s->baseUrl[0] == '\0') return "none";
  if ((s->fromNvs & SETTING_ALL) == SETTING_ALL) return "nvs";
  if (s->fromNvs == 0) return "compiled";
  return "mixed";
}

bool settingsValidDeviceId(const char *id) {
  size_t n = strlen(id);
  if (n == 0 || n > SETTINGS_DEVICE_MAX) return false;
  for (size_t i = 0; i < n; i++) {
    char c = id[i];
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '-' || c == '_' || c == '.';
    if (!ok) return false;
  }
  return true;
}

bool settingsParseTronbytUrl(const char *in, char *baseOut, size_t baseCap,
                             char *deviceOut, size_t deviceCap, const char **err) {
  static const char *kBadScheme = "the Tronbyt URL must start with http://, https://, ws:// or wss://";
  baseOut[0] = '\0';
  deviceOut[0] = '\0';
  // Trim surrounding whitespace.
  while (*in == ' ' || *in == '\t') in++;
  char work[SETTINGS_URL_MAX + SETTINGS_DEVICE_MAX + 32];
  snprintf(work, sizeof(work), "%s", in);
  size_t n = strlen(work);
  while (n > 0 && (work[n - 1] == ' ' || work[n - 1] == '\t' || work[n - 1] == '\r' ||
                   work[n - 1] == '\n')) {
    work[--n] = '\0';
  }
  if (n == 0) {
    *err = "the Tronbyt URL is empty";
    return false;
  }
  if (strlen(in) >= sizeof(work)) {
    *err = "the Tronbyt URL is too long";
    return false;
  }
  // Drop query string and fragment.
  char *cut = strpbrk(work, "?#");
  if (cut) *cut = '\0';

  const char *scheme;
  const char *rest;
  if (strncasecmp(work, "http://", 7) == 0) {
    scheme = "http://";
    rest = work + 7;
  } else if (strncasecmp(work, "https://", 8) == 0) {
    scheme = "https://";
    rest = work + 8;
  } else if (strncasecmp(work, "ws://", 5) == 0) {
    scheme = "http://";
    rest = work + 5;
  } else if (strncasecmp(work, "wss://", 6) == 0) {
    scheme = "https://";
    rest = work + 6;
  } else if (strstr(work, "://") != nullptr) {
    *err = kBadScheme;
    return false;
  } else {
    scheme = "http://";  // "192.168.1.10:8000/abc/next"
    rest = work;
  }

  // host[:port] up to the first '/'.
  const char *slash = strchr(rest, '/');
  size_t hostLen = slash ? (size_t)(slash - rest) : strlen(rest);
  if (hostLen == 0) {
    *err = "the Tronbyt URL has no host name";
    return false;
  }
  for (size_t i = 0; i < hostLen; i++) {
    char c = rest[i];
    if (c == ' ' || c == '@' || c == '\\' || c == '"' || c == '<' || c == '>') {
      *err = "the host name in the Tronbyt URL contains invalid characters";
      return false;
    }
  }

  // Path segments.
  char path[SETTINGS_URL_MAX + SETTINGS_DEVICE_MAX + 8] = "";
  if (slash) snprintf(path, sizeof(path), "%s", slash);
  stripTrailingSlashes(path);

  char prefix[SETTINGS_URL_MAX] = "";
  const char *last = strrchr(path, '/');
  if (last && (strcmp(last, "/ws") == 0 || strcmp(last, "/next") == 0)) {
    // .../<device_id>/ws or .../<device_id>/next
    size_t idEnd = (size_t)(last - path);
    size_t idStart = idEnd;
    while (idStart > 0 && path[idStart - 1] != '/') idStart--;
    if (idStart == 0 || idEnd == idStart) {
      *err = "no device id before /ws or /next in the Tronbyt URL";
      return false;
    }
    size_t idLen = idEnd - idStart;
    if (idLen >= deviceCap) {
      *err = "the device id in the Tronbyt URL is too long";
      return false;
    }
    memcpy(deviceOut, path + idStart, idLen);
    deviceOut[idLen] = '\0';
    if (!settingsValidDeviceId(deviceOut)) {
      deviceOut[0] = '\0';
      *err = "the device id in the Tronbyt URL contains invalid characters";
      return false;
    }
    size_t prefixLen = idStart - 1;  // without the '/' before the id
    if (prefixLen >= sizeof(prefix)) {
      *err = "the Tronbyt URL is too long";
      return false;
    }
    memcpy(prefix, path, prefixLen);
    prefix[prefixLen] = '\0';
  } else {
    // A plain base URL (possibly with a path prefix); the device id has to
    // come from the separate field.
    if (strlen(path) >= sizeof(prefix)) {
      *err = "the Tronbyt URL is too long";
      return false;
    }
    memcpy(prefix, path, strlen(path) + 1);
  }

  int w = snprintf(baseOut, baseCap, "%s%.*s%s", scheme, (int)hostLen, rest, prefix);
  if (w < 0 || (size_t)w >= baseCap) {
    baseOut[0] = '\0';
    deviceOut[0] = '\0';
    *err = "the Tronbyt URL is too long";
    return false;
  }
  return true;
}

void settingsApName(char *out, size_t cap) {
  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  snprintf(out, cap, "%s%02X%02X", SETUP_AP_PREFIX, mac[4], mac[5]);
}
