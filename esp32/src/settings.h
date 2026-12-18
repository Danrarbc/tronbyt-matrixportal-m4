// WiFi and Tronbyt settings: NVS (written by the setup portal) first, then
// the compiled-in secrets.h values, else empty.
//
// A Settings struct is only ever a local variable (setup() and the portal);
// normal mode keeps just what it needs (SSID/password in main.cpp, the
// derived URL/path/auth strings in ws_client.cpp / tronbyt.cpp).
#pragma once

#include <stddef.h>
#include <stdint.h>

#define SETTINGS_SSID_MAX 32
#define SETTINGS_PASS_MAX 64
#define SETTINGS_URL_MAX 128
#define SETTINGS_DEVICE_MAX 64
#define SETTINGS_KEY_MAX 128

struct Settings {
  char ssid[SETTINGS_SSID_MAX + 1];
  char pass[SETTINGS_PASS_MAX + 1];
  char baseUrl[SETTINGS_URL_MAX + 1];    // http[s]://host[:port][/prefix], no trailing '/'
  char deviceId[SETTINGS_DEVICE_MAX + 1];
  char apiKey[SETTINGS_KEY_MAX + 1];
  uint8_t fromNvs;                       // bit per field (SETTING_*) read from NVS
};

enum SettingBit : uint8_t {
  SETTING_SSID = 1,
  SETTING_PASS = 2,
  SETTING_URL = 4,
  SETTING_DEVICE = 8,
  SETTING_KEY = 16,
  SETTING_ALL = 31,
};

// Effective settings. Per field: the NVS key if it exists (even when it is
// an empty string, so a portal save can clear a compiled-in API key), else
// the secrets.h value, else "".
void settingsLoad(Settings *out);
// Writes all five keys (the portal always saves a complete set).
bool settingsSave(const Settings *s);
// Removes every saved key; compiled-in values (if any) apply again.
bool settingsErase();

// "nvs" (all from NVS), "compiled", "mixed" or "none" (nothing configured).
const char *settingsSource(const Settings *s);

// Parse what a user pastes from Tronbyt Manager into base URL + device id:
//   ws://host:8000/<id>/ws, wss://.../<id>/ws, http://host:8000/<id>/next,
//   http://host:8000/prefix/<id>/next, or a bare base URL http://host:8000
//   (then *deviceOut is left empty). A missing scheme means http://.
// Returns false with a short message in *err for anything else.
bool settingsParseTronbytUrl(const char *in, char *baseOut, size_t baseCap,
                             char *deviceOut, size_t deviceCap, const char **err);

// Device ids are path segments: letters, digits, '-', '_', '.'.
bool settingsValidDeviceId(const char *id);

// "Tronbyt-M4-XXXX" from the WiFi MAC (same name every boot).
void settingsApName(char *out, size_t cap);
