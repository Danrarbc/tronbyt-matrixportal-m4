/*
 * Matrix Portal M4, dual-chip mode: SAMD51 side.
 *
 * The ESP32 (custom firmware in ../../esp32) talks to Tronbyt and decodes
 * WebP; this sketch pulls finished RGB565 frames over SPI (TL link, see
 * ../../PROTOCOL.md), caches one animation in RAM and plays it on the HUB75
 * panel with Adafruit_Protomatter, as firmware/arduino/.../tronbyt_m4_relay
 * does with relay streams.
 *
 * Every wait on the ESP32 is bounded; a dead ESP32 is reset via ESP32_RESETN
 * while the panel keeps playing the cached animation.
 *
 * Setup mode (ESP32 0.4.0+): while the ESP32 reports TL_WIFI_SETUP the panel
 * shows "SETUP" and the access point to join instead of content. Holding the
 * UP or DOWN button while the board starts asks the ESP32 for setup mode.
 *
 * Update (0.5.0): the ESP32 carries the display firmware of its own release;
 * when that is newer than this one it is installed from there (fw_update.cpp).
 *
 * Bridge mode (0.4.0): an esptool SYNC frame arriving on USB switches this
 * firmware into a USB <-> ESP32 UART bridge with the ESP32 in its ROM
 * loader, so the ESP32 can be flashed (WebSerial ESPTool, esptool) without
 * the separate passthrough sketch. See runBridge().
 */

#include <Adafruit_GFX.h>
#include <Adafruit_Protomatter.h>
#include <SPI.h>
#include <string.h>

#include "config.h"
#include "fw_update.h"
#include "link_master.h"
#include "tbl_link.h"

// Matrix Portal M4 HUB75 pinout (Adafruit_Protomatter "simple" example).
static uint8_t rgbPins[] = {7, 8, 9, 10, 11, 12};
static uint8_t addrPins[] = {17, 18, 19, 20, 21};
static const uint8_t clockPin = 14;
static const uint8_t latchPin = 15;
static const uint8_t oePin = 16;
static uint8_t dataPins[6];
static Adafruit_Protomatter *matrix = nullptr;

static LinkMaster link;

// ---- animation cache: 24 x 4 KB = 96 KB of the SAMD51's 192 KB ----
static uint8_t frameCache[TL_MAX_FRAMES][TL_FRAME_BYTES];
static uint16_t cacheDurations[TL_MAX_FRAMES];
static uint16_t cacheCount = 0;
static uint32_t cacheId = 0;
static uint32_t cacheTotalMs = 0;
static bool cacheValid = false;

static uint16_t playIndex = 0;
static uint32_t frameShownMs = 0;
static uint32_t animStartMs = 0;
static uint32_t lastNewAnimMs = 0;
static uint32_t lastPanelUpdateMs = 0;
static uint32_t noContentSinceMs = 0;  // when cacheValid last became false

// ---- ESP32 / link health ----
static TlStatusResp espStatus;
static bool espStatusValid = false;
static uint32_t lastPollMs = 0;
static uint8_t linkFailStreak = 0;
static uint32_t lastEspResetMs = 0;
static uint8_t espResetsWithoutSuccess = 0;
static uint32_t pendingReleaseId = 0;
static bool espEverAnswered = false;  // a valid TL_STATUS since boot

// ---- firmware update ----
static uint32_t fwNextCheckMs = 0;
static uint8_t fwStageFails = 0;
static uint8_t updatePercent = 0;  // ESP32's own update

// ---- setup mode ----
static bool setupRequestPending = false;  // button held at boot, not yet acknowledged
static uint32_t setupRequestSinceMs = 0;
static TlSetupResp setupInfo;
static bool setupInfoValid = false;
static uint32_t setupInfoMs = 0;
static bool setupScreenActive = false;
static uint32_t setupScreenSinceMs = 0;

// ---- telemetry (sent to the ESP32 in every TL_STATUS request) ----
// The RTC's backup registers keep their value through every reset except a
// power-on. (Up to 0.4.0 the counter was an ordinary variable, which the
// startup code clears, so it always read 0.)
#define BKUP_MAGIC RTC->MODE0.BKUP[0].reg
#define BKUP_RESETS RTC->MODE0.BKUP[1].reg
#define BKUP_FW_APPLIES RTC->MODE0.BKUP[2].reg
static uint32_t resetCount = 0;
static uint32_t espResetCount = 0;
static uint32_t animsShown = 0;
static uint16_t lastError = 0;
static uint8_t resetCause = 0;
#define BOOT_MAGIC 0x4D344443u  // "M4DC"

enum SamdError : uint16_t {
  E_NONE = 0,
  E_LINK_TIMEOUT = 1,
  E_LINK_CORRUPT = 2,
  E_BAD_INFO = 3,
  E_DOWNLOAD = 4,
  E_ESP_RESET = 5,
  E_PROTO_VERSION = 6,
  E_FW_UPDATE = 7,       // the display firmware carried by the ESP32 could not be installed
  E_WATCHDOG = 12,
};

// ---- watchdogs (same scheme as firmware/arduino) ----
static uint32_t lastHwFeedMs = 0;
static uint32_t lastProgressMs = 0;
static const uint32_t WATCHDOG_MS = 60000;

static void hwWatchdogStart() {
  WDT->CTRLA.reg = 0;
  while (WDT->SYNCBUSY.reg) {}
  WDT->INTENCLR.bit.EW = 1;
  WDT->CONFIG.bit.PER = 0xB;  // 16384 cycles of 1.024 kHz = ~16 s
  WDT->CTRLA.bit.WEN = 0;
  while (WDT->SYNCBUSY.reg) {}
  WDT->CTRLA.bit.ENABLE = 1;
  while (WDT->SYNCBUSY.reg) {}
  lastHwFeedMs = millis();
}

static void hwWatchdogFeed() {
  uint32_t now = millis();
  if (now - lastHwFeedMs < 1000) return;
  if (WDT->SYNCBUSY.bit.CLEAR) return;
  WDT->CLEAR.reg = WDT_CLEAR_CLEAR_KEY;
  lastHwFeedMs = now;
}

static void boardReset(const char *reason) {
  Serial.print("Resetting board: ");
  Serial.println(reason);
  Serial.flush();
  lastError = E_WATCHDOG;
  NVIC_SystemReset();
}

// ESP32 log lines (its UART0) arrive on Serial2; copy them to USB.
static void pumpEspLog() {
  static bool lineStart = true;
  int budget = 256;
  while (budget-- > 0 && Serial2.available()) {
    int c = Serial2.read();
    if (c < 0) break;
    if (lineStart) Serial.print("[esp] ");
    Serial.write((uint8_t)c);
    lineStart = (c == '\n');
  }
}

// ---- bridge mode -----------------------------------------------------------
// esptool and WebSerial ESPTool (esptool-js) open with the ROM loader's SYNC
// command, SLIP-framed: C0 | 00 08 24 00 | 00 00 00 00 | 07 07 12 20 55 x 32 | C0,
// and repeat it (esptool-js: 7 attempts x 5 SYNCs, ~100 ms each). We match
// the first 13 bytes. 0xC0 alone is invalid UTF-8 and 0x00 cannot be typed,
// so a serial monitor sending text never matches. Only USB input from the
// host is watched; the ESP32's log goes the other way (Serial2 -> USB).
static const uint8_t kEspSync[] = {0xC0, 0x00, 0x08, 0x24, 0x00, 0x00, 0x00,
                                   0x00, 0x00, 0x07, 0x07, 0x12, 0x20};
static uint8_t syncMatched = 0;

[[noreturn]] static void runBridge();

static void watchHostInput() {
  int budget = 128;
  while (budget-- > 0 && Serial.available() > 0) {
    int c = Serial.read();
    if (c < 0) break;
    if ((uint8_t)c == kEspSync[syncMatched]) {
      if (++syncMatched == sizeof(kEspSync)) runBridge();
    } else {
      syncMatched = ((uint8_t)c == kEspSync[0]) ? 1 : 0;
    }
  }
}

static void drawBridgeScreen(uint32_t kbToEsp, bool espAnswered) {
  matrix->fillScreen(0);
  matrix->setTextWrap(false);
  matrix->setTextSize(1);
  matrix->setTextColor(matrix->color565(160, 90, 0));
  matrix->setCursor((PANEL_WIDTH - 5 * 6 + 1) / 2, 1);
  matrix->print("ESP32");
  matrix->setCursor((PANEL_WIDTH - 6 * 6 + 1) / 2, 12);
  matrix->print("UPDATE");
  char line[12];
  if (espAnswered) {
    utoa((unsigned)kbToEsp, line, 10);
    strcat(line, " KB");
  } else {
    strcpy(line, "WAIT");
  }
  matrix->setTextColor(matrix->color565(0, 50, 70));
  matrix->setCursor((PANEL_WIDTH - (int)strlen(line) * 6 + 1) / 2, 24);
  matrix->print(line);
  matrix->show();
}

static void bridgeWait(uint32_t ms) {
  uint32_t t0 = millis();
  while (millis() - t0 < ms) {
    hwWatchdogFeed();
    while (Serial.available() > 0) Serial.read();    // rest of the SYNC that got us here
    while (Serial2.available() > 0) Serial2.read();  // ESP32 app log / ROM banner
    delay(1);
  }
}

// Never returns: ends with both chips reset (exit rules in config.h). The
// SPI link, the status polls, the ESP32-reset escalation and the 60 s
// progress watchdog do not run here; the hardware watchdog is fed.
static void runBridge() {
  SPIWIFI.end();
  pinMode(SPIWIFI_SS, OUTPUT);
  digitalWrite(SPIWIFI_SS, HIGH);
  drawBridgeScreen(0, false);

  // ESP32 into its ROM serial loader (same as samd51/src/passthrough).
  pinMode(ESP32_GPIO0, OUTPUT);
  digitalWrite(ESP32_GPIO0, LOW);
  digitalWrite(ESP32_RESETN, LOW);
  bridgeWait(100);
  digitalWrite(ESP32_RESETN, HIGH);
  bridgeWait(100);
  pinMode(ESP32_GPIO0, INPUT);  // the strap is only sampled at reset

  uint32_t baud = Serial.baud() ? Serial.baud() : 115200;
  Serial2.end();
  Serial2.begin(baud);

  uint32_t now = millis();
  uint32_t lastTrafficMs = now;
  uint32_t lastHostMs = now;
  uint32_t dtrLowSinceMs = 0;
  uint32_t lastDrawMs = now;
  uint32_t toEsp = 0;
  bool espAnswered = false;   // a SLIP frame (0xC0) came back from the ESP32
  bool dtrAtLastHost = false;
  uint8_t buf[256];

  for (;;) {
    hwWatchdogFeed();
    now = millis();

    uint32_t b = Serial.baud();
    if (b != 0 && b != baud) {
      baud = b;
      Serial2.end();
      Serial2.begin(baud);
    }

    int n = Serial.available();
    if (n > 0) {
      if (n > (int)sizeof(buf)) n = sizeof(buf);
      n = Serial.readBytes((char *)buf, n);
      if (n > 0) {
        Serial2.write(buf, n);
        toEsp += (uint32_t)n;
        lastTrafficMs = lastHostMs = now;
        dtrAtLastHost = Serial.dtr();
      }
    }
    n = Serial2.available();
    if (n > 0) {
      if (n > (int)sizeof(buf)) n = sizeof(buf);
      n = Serial2.readBytes((char *)buf, n);
      if (n > 0) {
        Serial.write(buf, n);
        lastTrafficMs = now;
        if (!espAnswered && memchr(buf, 0xC0, (size_t)n)) espAnswered = true;
      }
    }

    bool dtr = Serial.dtr();
    if (dtr) {
      dtrLowSinceMs = 0;
    } else if (dtrLowSinceMs == 0) {
      dtrLowSinceMs = now ? now : 1;
    }

    const char *why = nullptr;
    uint32_t idle = now - lastTrafficMs;
    if (!espAnswered && idle > BRIDGE_IDLE_NO_ESP_MS) {
      why = "no answer from the ESP32 loader";
    } else if (idle > BRIDGE_IDLE_MS) {
      why = "idle";
    } else if (dtrAtLastHost && dtrLowSinceMs != 0 && now - dtrLowSinceMs > BRIDGE_DTR_LOW_MS &&
               idle > BRIDGE_DTR_LOW_MS) {
      why = "port closed";
    }
    if (why) {
      // Boot both chips fresh: ESP32 into its application, then the SAMD51.
      pinMode(ESP32_GPIO0, OUTPUT);
      digitalWrite(ESP32_GPIO0, HIGH);
      digitalWrite(ESP32_RESETN, LOW);
      delay(20);
      digitalWrite(ESP32_RESETN, HIGH);
      Serial.print("\r\nBridge mode ended (");
      Serial.print(why);
      Serial.println("); restarting.");
      Serial.flush();
      delay(50);
      NVIC_SystemReset();
    }

    if (now - lastDrawMs > 500) {  // ~1-2 ms; Serial2 holds well over that at 115200
      lastDrawMs = now;
      drawBridgeScreen(toEsp / 1024u, espAnswered);
    }
  }
}

void linkIdleHook() {
  hwWatchdogFeed();
  pumpEspLog();
  watchHostInput();
}

static void checkWatchdog() {
  hwWatchdogFeed();
  if (millis() - lastProgressMs > WATCHDOG_MS) {
    boardReset("no display progress for 60 s");
  }
}

static void configurePins() {
  const char *configured = COLOR_ORDER;
  char order[4] = {0};
  for (size_t i = 0; i < 3 && configured[i] != '\0'; i++) {
    char c = configured[i];
    order[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
  }
  int red = 0, green = 1, blue = 2;
  const char *r = strchr(order, 'r');
  const char *g = strchr(order, 'g');
  const char *b = strchr(order, 'b');
  if (r && r - order < 3) red = (int)(r - order);
  if (g && g - order < 3) green = (int)(g - order);
  if (b && b - order < 3) blue = (int)(b - order);
  if (red == green || green == blue || red == blue) {
    red = 0;
    green = 1;
    blue = 2;
  }
  dataPins[0] = rgbPins[red];
  dataPins[1] = rgbPins[green];
  dataPins[2] = rgbPins[blue];
  dataPins[3] = rgbPins[red + 3];
  dataPins[4] = rgbPins[green + 3];
  dataPins[5] = rgbPins[blue + 3];
}

// ---- display ----

static void showCachedFrame(uint16_t index) {
  uint16_t *fb = matrix->getBuffer();
  memcpy(fb, frameCache[index], TL_FRAME_BYTES);
  if (millis() - lastNewAnimMs > STALE_MS) {
    // One dim red pixel: still showing old content (ESP32/Tronbyt trouble).
    fb[PANEL_WIDTH * PANEL_HEIGHT - 1] = matrix->color565(96, 0, 0);
  }
  matrix->show();
  frameShownMs = millis();
  lastPanelUpdateMs = frameShownMs;
  lastProgressMs = frameShownMs;
}

// Shown only when nothing is cached. Dim blue: ESP32 up, waiting for WiFi or
// the first image. Dim red: no answer from the ESP32. A moving dot proves
// the SAMD51 itself is alive.
static bool espFirmwareMissing() {
  return !espEverAnswered && millis() > ESP_BOOT_TIMEOUT_MS + 2000;
}

static void showStatusScreen() {
  if (espFirmwareMissing()) {
    // Never a valid answer since boot: stock NINA, no firmware, or a dead
    // ESP32. Say so, and how to fix it.
    static const char kHint[] =
        "ESP32 firmware missing or not responding - flash it with WebSerial ESPTool "
        "(115200, No reset) at 0x0";
    const uint32_t now = millis();
    matrix->fillScreen(0);
    matrix->setTextWrap(false);
    matrix->setTextSize(1);
    matrix->setTextColor(matrix->color565(120, 0, 0));
    matrix->setCursor((PANEL_WIDTH - 8 * 6 + 1) / 2, 1);
    matrix->print("NO ESP32");
    const int32_t span = (int32_t)(sizeof(kHint) - 1) * 6 + PANEL_WIDTH;
    matrix->setTextColor(matrix->color565(110, 110, 110));
    matrix->setCursor(PANEL_WIDTH - (int32_t)((now / SETUP_SCROLL_MS) % span), 14);
    matrix->print(kHint);
    matrix->show();
    lastPanelUpdateMs = now;
    lastProgressMs = now;
    return;
  }
  uint16_t color;
  if (!espStatusValid || linkFailStreak > 0) {
    color = matrix->color565(60, 0, 0);
  } else if (espStatus.wifi_state != TL_WIFI_UP) {
    color = matrix->color565(0, 0, 60);
  } else {
    color = matrix->color565(0, 30, 30);
  }
  matrix->fillScreen(0);
  matrix->drawRect(0, 0, PANEL_WIDTH, PANEL_HEIGHT, color);
  uint16_t dot = (millis() / 250) % (PANEL_WIDTH - 4);
  matrix->drawPixel(2 + dot, PANEL_HEIGHT / 2, color);
  matrix->show();
  lastPanelUpdateMs = millis();
  lastProgressMs = lastPanelUpdateMs;
}

static bool buttonHeld() {
  return digitalRead(BUTTON_UP_PIN) == LOW || digitalRead(BUTTON_DOWN_PIN) == LOW;
}

static bool espInSetup() {
  return espStatusValid && espStatus.wifi_state == TL_WIFI_SETUP;
}

// "SETUP" on top, the access point and portal address scrolling below, and
// why on the bottom line. Replaces content while the ESP32 is in setup mode.
static void showSetupScreen() {
  const uint32_t now = millis();
  const uint16_t amber = matrix->color565(160, 90, 0);
  const uint16_t white = matrix->color565(110, 110, 110);
  const uint16_t dim = matrix->color565(0, 50, 70);
  char line[96];
  if (setupInfoValid) {
    setupInfo.ap_name[sizeof(setupInfo.ap_name) - 1] = '\0';
    uint32_t ip = setupInfo.ap_ip;
    snprintf(line, sizeof(line), "WiFi: %s%s - then open http://%u.%u.%u.%u",
             setupInfo.ap_name, setupInfo.ap_secured ? " (password)" : "",
             (unsigned)(ip & 0xFF), (unsigned)((ip >> 8) & 0xFF),
             (unsigned)((ip >> 16) & 0xFF), (unsigned)(ip >> 24));
  } else {
    snprintf(line, sizeof(line), "join the board's WiFi to set it up");
  }
  const char *why = "";
  if (setupInfoValid) {
    switch (setupInfo.reason) {
      case TL_SETUP_REASON_NO_CONFIG: why = "NEW"; break;
      case TL_SETUP_REASON_JOIN_FAILED: why = "NO WIFI"; break;
      case TL_SETUP_REASON_REQUESTED: why = "BUTTON"; break;
      case TL_SETUP_REASON_NO_SERVER: why = "NO SERVER"; break;
      default: break;
    }
  }

  matrix->fillScreen(0);
  matrix->setTextWrap(false);
  matrix->setTextSize(1);
  // Built-in 5x7 font: 6 px per character.
  matrix->setTextColor(amber);
  matrix->setCursor((PANEL_WIDTH - 5 * 6 + 1) / 2, 1);
  matrix->print("SETUP");
  const int32_t width = (int32_t)strlen(line) * 6;
  const int32_t span = width + PANEL_WIDTH;
  const int32_t x = PANEL_WIDTH - (int32_t)((now - setupScreenSinceMs) / SETUP_SCROLL_MS) % span;
  matrix->setTextColor(white);
  matrix->setCursor(x, 12);
  matrix->print(line);
  matrix->setTextColor(dim);
  matrix->setCursor((PANEL_WIDTH - (int32_t)strlen(why) * 6 + 1) / 2, 24);
  matrix->print(why);
  matrix->show();
  lastPanelUpdateMs = now;
  lastProgressMs = now;
}

static void advancePlayback() {
  if (!cacheValid) return;
  uint32_t now = millis();
  if (now - frameShownMs < cacheDurations[playIndex]) return;
  playIndex = (uint16_t)((playIndex + 1) % cacheCount);
  showCachedFrame(playIndex);
}

// ---- ESP32 link ----

static void noteLinkSuccess() {
  linkFailStreak = 0;
  espResetsWithoutSuccess = 0;
}

static void noteLinkFailure(LinkResult r) {
  if (link.restartExpected()) return;
  if (linkFailStreak < 255) linkFailStreak++;
  lastError = (r == LINK_TIMEOUT) ? E_LINK_TIMEOUT : E_LINK_CORRUPT;
}

static void maybeResetEsp32() {
  if (linkFailStreak < LINK_FAILS_BEFORE_ESP_RESET) return;
  uint32_t now = millis();
  // Never answered since boot (no/foreign ESP32 firmware): slow resets, no
  // board reset, so nothing disturbs a first install through the bridge.
  const uint32_t interval =
      espEverAnswered ? ESP_RESET_MIN_INTERVAL_MS : ESP_RESET_NO_FW_INTERVAL_MS;
  if (lastEspResetMs != 0 && now - lastEspResetMs < interval) return;
  if (espEverAnswered && espResetsWithoutSuccess >= ESP_RESETS_BEFORE_BOARD_RESET) {
    boardReset("ESP32 unresponsive after repeated resets");
  }
  Serial.print("ESP32 not answering (");
  Serial.print(linkFailStreak);
  Serial.println(" failures); resetting it.");
  link.resetEsp32();
  lastEspResetMs = now;
  espResetCount++;
  espResetsWithoutSuccess++;
  espStatusValid = false;
  linkFailStreak = 0;
  lastError = E_ESP_RESET;
}

static bool pollStatus() {
  TlStatusReq t;
  memset(&t, 0, sizeof(t));
  t.proto_version = TL_PROTO_VERSION;
  t.reset_cause = resetCause;
  t.last_error = lastError;
  t.uptime_s = millis() / 1000;
  t.resets = resetCount;
  t.link_errors = link.errors;
  t.esp_resets = espResetCount;
  t.anims_shown = animsShown;

  TlStatusResp s;
  uint16_t len = 0;
  LinkResult r = link.command(TL_STATUS, &t, sizeof(t), &s, sizeof(s), &len);
  if (r != LINK_OK || len != sizeof(s)) {
    noteLinkFailure(r == LINK_OK ? LINK_BAD_FRAME : r);
    return false;
  }
  noteLinkSuccess();
  if (s.proto_version != TL_PROTO_VERSION) {
    // Not our firmware (stock NINA never gets this far: its replies fail the
    // magic check) or a mismatched build. Keep polling; nothing is pulled.
    lastError = E_PROTO_VERSION;
    espStatusValid = false;
    return false;
  }
  if (!espStatusValid || s.wifi_state != espStatus.wifi_state) {
    Serial.print("ESP32 ");
    Serial.print(s.fw_version);
    Serial.print(": WiFi ");
    Serial.print(s.wifi_state == TL_WIFI_UP      ? "up"
                 : s.wifi_state == TL_WIFI_SETUP ? "setup mode"
                 : s.wifi_state == TL_WIFI_UPDATING   ? "up, updating itself"
                 : s.wifi_state == TL_WIFI_RESTARTING ? "down, restarting"
                                                      : "down");
    Serial.print(", free heap ");
    Serial.println(s.free_heap);
  }
  if (s.wifi_state == TL_WIFI_RESTARTING) {
    link.expectRestart(ESP_RESTART_GRACE_MS);
  } else if (s.wifi_state == TL_WIFI_UPDATING) {
    link.expectRestart(ESP_UPDATE_GRACE_MS);
  } else if (!espStatusValid || s.uptime_s < espStatus.uptime_s ||
             espStatus.wifi_state == TL_WIFI_UPDATING) {
    link.restartDone();  // it is back (or the update ended without a restart)
  }
  if (!espStatusValid || s.uptime_s < espStatus.uptime_s) {
    // A freshly started ESP32: its display firmware may be a newer one.
    fwNextCheckMs = millis() + FW_CHECK_FIRST_MS;
  }
  espStatus = s;
  espStatusValid = true;
  espEverAnswered = true;
  return true;
}

// TL_SETUP: optional (ESP32 0.4.0+); an older ESP32 answers TL_ERR_TYPE.
static LinkResult setupCommand(uint8_t action, TlSetupResp *resp) {
  TlSetupReq req;
  memset(&req, 0, sizeof(req));
  req.action = action;
  uint16_t len = 0;
  LinkResult r = link.command(TL_SETUP, &req, sizeof(req), resp, sizeof(*resp), &len);
  if (r == LINK_OK && len != sizeof(*resp)) r = LINK_BAD_FRAME;
  if (r == LINK_OK) noteLinkSuccess();
  else if (r != LINK_REMOTE_ERROR) noteLinkFailure(r);
  return r;
}

static void serviceSetup(uint32_t now) {
  if (setupRequestPending && espStatusValid) {
    if (espStatus.wifi_state == TL_WIFI_SETUP) {
      setupRequestPending = false;
    } else {
      TlSetupResp resp;
      LinkResult r = setupCommand(TL_SETUP_ENTER, &resp);
      if (r == LINK_OK) {
        Serial.println("ESP32 is restarting into setup mode.");
        setupRequestPending = false;
      } else if (r == LINK_REMOTE_ERROR && link.lastStatus == TL_ERR_TYPE) {
        Serial.println("This ESP32 firmware has no setup mode (older than 0.4.0).");
        setupRequestPending = false;
      }
    }
  }
  if (setupRequestPending && now - setupRequestSinceMs > SETUP_REQUEST_TIMEOUT_MS) {
    Serial.println("Setup request not acknowledged; giving up.");
    setupRequestPending = false;
  }

  if (!espInSetup()) {
    setupInfoValid = false;
    return;
  }
  if (!setupInfoValid || now - setupInfoMs > SETUP_INFO_REFRESH_MS) {
    TlSetupResp resp;
    if (setupCommand(TL_SETUP_QUERY, &resp) == LINK_OK && resp.active) {
      if (!setupInfoValid) {
        resp.ap_name[sizeof(resp.ap_name) - 1] = '\0';
        Serial.print("Setup mode: join WiFi \"");
        Serial.print(resp.ap_name);
        Serial.println("\" and open http://192.168.4.1/");
      }
      setupInfo = resp;
      setupInfoValid = true;
    }
    setupInfoMs = now;
  }
}

// ---- firmware updates ----

static void drawUpdateScreen(const char *what, uint8_t percent) {
  matrix->fillScreen(0);
  matrix->setTextWrap(false);
  matrix->setTextSize(1);
  matrix->setTextColor(matrix->color565(160, 90, 0));
  matrix->setCursor((PANEL_WIDTH - 6 * 6 + 1) / 2, 1);
  matrix->print("UPDATE");
  matrix->setTextColor(matrix->color565(0, 50, 70));
  matrix->setCursor((PANEL_WIDTH - (int)strlen(what) * 6 + 1) / 2, 12);
  matrix->print(what);
  if (percent > 100) percent = 100;
  matrix->drawRect(1, 24, PANEL_WIDTH - 2, 6, matrix->color565(40, 40, 40));
  matrix->fillRect(2, 25, (PANEL_WIDTH - 4) * percent / 100, 4, matrix->color565(0, 110, 0));
  matrix->show();
  lastPanelUpdateMs = millis();
  lastProgressMs = lastPanelUpdateMs;
}

static void stageProgress(uint8_t percent) { drawUpdateScreen("DISPLAY", percent); }

static LinkResult queryFwInfo(TlFwInfoResp *info) {
  uint16_t len = 0;
  const TlFwInfoReq req = {FW_BUILD};
  LinkResult r = link.command(TL_FW_INFO, &req, sizeof(req), info, sizeof(*info), &len);
  if (r == LINK_OK && len != sizeof(*info)) r = LINK_BAD_FRAME;
  return r;
}

// The ESP32 carries the display firmware of its own release. Install it when
// it is newer than this one; never an older or equal one, so a display
// firmware written over USB stays. Before 0.5.0 the ESP32 answers
// TL_ERR_TYPE, and during its own probation it offers nothing.
static void serviceFirmware(uint32_t now) {
  if (!espStatusValid || (int32_t)(now - fwNextCheckMs) < 0) return;
  if (espStatus.wifi_state == TL_WIFI_UPDATING || espStatus.wifi_state == TL_WIFI_RESTARTING) return;
  fwNextCheckMs = now + FW_CHECK_INTERVAL_MS;
  TlFwInfoResp info;
  if (queryFwInfo(&info) != LINK_OK || !(info.flags & TL_FW_AVAILABLE)) return;
  if (info.build <= FW_BUILD) {
    BKUP_FW_APPLIES = 0;
    return;
  }
  if (fwStageFails >= FW_MAX_STAGE_FAILS || BKUP_FW_APPLIES >= FW_MAX_APPLIES) {
    lastError = E_FW_UPDATE;
    return;
  }
  info.version[sizeof(info.version) - 1] = '\0';
  Serial.print("Display firmware update: ");
  Serial.print(info.version);
  Serial.print(" build ");
  Serial.print((unsigned long)info.build);
  Serial.print(", ");
  Serial.print((unsigned long)info.size);
  Serial.println(" bytes from the ESP32.");
  FwResult r = fwStage(link, info, stageProgress);
  if (r != FW_OK) {
    fwStageFails++;
    lastError = E_FW_UPDATE;
    Serial.print("Update not installed, error ");
    Serial.println((int)r);
    if (cacheValid) showCachedFrame(playIndex);
    return;
  }
  Serial.println("Update verified; installing.");
  Serial.flush();
  BKUP_FW_APPLIES = BKUP_FW_APPLIES + 1;
  delay(50);
  matrix->stop();  // rows off: nothing refreshes the panel while flash is written
  fwApply(info.size);
}

static bool releaseAnim(uint32_t id) {
  TlReleaseReq req = {id};
  LinkResult r = link.command(TL_RELEASE, &req, sizeof(req), nullptr, 0, nullptr);
  if (r != LINK_OK) {
    noteLinkFailure(r);
    return false;
  }
  return true;
}

// Pull the READY animation into the cache. The panel keeps showing the last
// frame meanwhile (Protomatter owns its own buffer); ~25 transactions of
// 4 KB at 8 MHz take roughly 120 ms.
static bool downloadAnim(uint32_t id) {
  TlAnimInfoResp info;
  uint16_t len = 0;
  LinkResult r = link.command(TL_ANIM_INFO, nullptr, 0, &info, sizeof(info), &len);
  if (r != LINK_OK) {
    if (r != LINK_REMOTE_ERROR) noteLinkFailure(r);
    return false;
  }
  noteLinkSuccess();
  if (len != sizeof(info) || info.anim_id != id || info.width != PANEL_WIDTH ||
      info.height != PANEL_HEIGHT || info.frame_count == 0 ||
      info.frame_count > TL_MAX_FRAMES || info.total_ms == 0 ||
      info.total_ms > TL_MAX_TOTAL_MS) {
    Serial.println("Implausible ANIM_INFO; skipping image.");
    lastError = E_BAD_INFO;
    return false;
  }
  for (uint16_t i = 0; i < info.frame_count; i++) {
    if (info.durations_ms[i] == 0 || info.durations_ms[i] > TL_MAX_FRAME_MS) {
      Serial.println("Implausible frame duration; skipping image.");
      lastError = E_BAD_INFO;
      return false;
    }
  }

  // From here the cache is being overwritten.
  cacheValid = false;
  noContentSinceMs = millis();
  uint32_t started = millis();
  r = link.downloadFrames(id, info.frame_count, frameCache, cacheDurations);
  if (r != LINK_OK) {
    Serial.print("Frame download failed (");
    Serial.print((int)r);
    Serial.print(", status ");
    Serial.print(link.lastStatus);
    Serial.println(").");
    if (r != LINK_REMOTE_ERROR) noteLinkFailure(r);
    lastError = E_DOWNLOAD;
    return false;
  }
  for (uint16_t i = 0; i < info.frame_count; i++) {
    if (cacheDurations[i] != info.durations_ms[i]) {
      lastError = E_DOWNLOAD;
      return false;
    }
  }

  cacheCount = info.frame_count;
  cacheTotalMs = info.total_ms;
  cacheId = id;
  cacheValid = true;
  animsShown++;
  Serial.print("Image ");
  Serial.print(id);
  Serial.print(": ");
  Serial.print(cacheCount);
  Serial.print(" frames, ");
  Serial.print(cacheTotalMs);
  Serial.print(" ms dwell, brightness ");
  Serial.print(info.brightness);
  Serial.print("%, pulled in ");
  Serial.print(millis() - started);
  Serial.println(" ms");
  return true;
}

void setup() {
  resetCause = RSTC->RCAUSE.reg;
  hwWatchdogStart();
  Serial.begin(115200);
  Serial2.begin(115200);
  {
    uint32_t t0 = millis();
    while (!Serial && millis() - t0 < 2000) delay(10);
  }
  Serial.print("Tronbyt M4 dual-chip " FW_VERSION " build ");
  Serial.print((unsigned long)FW_BUILD);
  Serial.print(". Reset cause: 0x");
  Serial.println(resetCause, HEX);
  if (BKUP_MAGIC == BOOT_MAGIC) {
    resetCount = BKUP_RESETS + 1;
  } else {
    BKUP_MAGIC = BOOT_MAGIC;
    BKUP_FW_APPLIES = 0;
  }
  BKUP_RESETS = resetCount;
  lastProgressMs = millis();
  pinMode(BUTTON_UP_PIN, INPUT_PULLUP);
  pinMode(BUTTON_DOWN_PIN, INPUT_PULLUP);
  delay(5);
  const bool heldAtStart = buttonHeld();

  // Reset the ESP32 first so it boots while the panel self-test runs.
  link.begin();
  link.resetEsp32();
  lastEspResetMs = millis();

  configurePins();
  matrix = new Adafruit_Protomatter(PANEL_WIDTH, BIT_DEPTH, 1, dataPins,
                                    ADDR_PIN_COUNT, addrPins, clockPin,
                                    latchPin, oePin, false);
  ProtomatterStatus status = matrix->begin();
  if (status != PROTOMATTER_OK) {
    Serial.print("Protomatter begin() failed: ");
    Serial.println((int)status);
    for (;;) delay(1000);  // hardware watchdog resets us
  }
  const uint16_t colors[] = {matrix->color565(255, 0, 0),
                             matrix->color565(0, 255, 0),
                             matrix->color565(0, 0, 255), 0};
  for (uint16_t c : colors) {
    matrix->fillScreen(c);
    matrix->show();
    for (int i = 0; i < 7; i++) {
      linkIdleHook();
      delay(100);
    }
  }

  // A button held from reset through the self-test asks for setup mode.
  if (heldAtStart && buttonHeld()) {
    Serial.println("Button held at boot: asking the ESP32 for setup mode.");
    setupRequestPending = true;
    setupRequestSinceMs = millis();
  }

  // Wait (bounded) for the ESP32 application to answer.
  uint32_t t0 = millis();
  while (millis() - t0 < ESP_BOOT_TIMEOUT_MS) {
    if (pollStatus()) break;
    linkIdleHook();
    delay(100);
  }
  if (!espStatusValid) Serial.println("ESP32 not answering yet; will keep trying.");
  linkFailStreak = 0;
  lastNewAnimMs = millis();
  noContentSinceMs = millis();
}

void loop() {
  checkWatchdog();
  pumpEspLog();
  watchHostInput();
  if (!espInSetup() && !(espStatusValid && espStatus.wifi_state == TL_WIFI_UPDATING)) {
    advancePlayback();
  }

  uint32_t now = millis();
  if (now - lastPollMs >= STATUS_POLL_MS) {
    lastPollMs = now;
    pollStatus();
    maybeResetEsp32();
    serviceSetup(now);
    serviceFirmware(now);
  }

  // The ESP32 is downloading its own update: show how far it is.
  if (espStatusValid && espStatus.wifi_state == TL_WIFI_UPDATING) {
    if (now - lastPanelUpdateMs >= 500) {
      TlFwInfoResp info;
      if (queryFwInfo(&info) == LINK_OK) updatePercent = info.update_percent;
      drawUpdateScreen("ESP32", updatePercent);
    }
    delay(1);
    return;
  }
  updatePercent = 0;

  // Setup mode replaces content on the panel until the ESP32 leaves it.
  if (espInSetup()) {
    if (!setupScreenActive) {
      setupScreenActive = true;
      setupScreenSinceMs = now;
    }
    if (now - lastPanelUpdateMs >= SETUP_SCROLL_MS) showSetupScreen();
    delay(1);
    return;
  }
  if (setupScreenActive) {
    setupScreenActive = false;
    if (cacheValid) {
      showCachedFrame(playIndex);
    } else {
      showStatusScreen();  // clear the setup text right away
    }
  }

  // A RELEASE that failed earlier: retry it so the ESP32 can prefetch.
  if (pendingReleaseId != 0 && espStatusValid &&
      espStatus.anim_state == TL_ANIM_READY && espStatus.anim_id == pendingReleaseId) {
    if (releaseAnim(pendingReleaseId)) pendingReleaseId = 0;
  }

  bool dwellDone = !cacheValid || (now - animStartMs >= cacheTotalMs);
  if (dwellDone && espStatusValid && espStatus.anim_state == TL_ANIM_READY &&
      espStatus.anim_id != 0 && espStatus.anim_id != cacheId) {
    uint32_t id = espStatus.anim_id;
    if (downloadAnim(id)) {
      lastNewAnimMs = millis();
      // Free the ESP32's slot now so it fetches the next image while this
      // one plays.
      if (!releaseAnim(id)) pendingReleaseId = id;
      espStatus.anim_state = TL_ANIM_EMPTY;  // until the next poll
      animStartMs = millis();
      playIndex = 0;
      showCachedFrame(0);
    } else {
      // Ask again on the next poll; a STALE/NOT_READY answer means the
      // ESP32 already moved on.
      espStatus.anim_state = TL_ANIM_EMPTY;
    }
  }

  // Nothing to play (boot, or a failed download overwrote the cache): after
  // a grace period, show the status screen, refreshed 4x a second.
  if (!cacheValid && now - noContentSinceMs > STATUS_SCREEN_AFTER_MS &&
      now - lastPanelUpdateMs > (espFirmwareMissing() ? SETUP_SCROLL_MS : 250)) {
    showStatusScreen();
  }
  delay(1);
}
