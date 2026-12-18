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
 */

#include <Adafruit_GFX.h>
#include <Adafruit_Protomatter.h>
#include <SPI.h>
#include <string.h>

#include "config.h"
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

// ---- setup mode ----
static bool setupRequestPending = false;  // button held at boot, not yet acknowledged
static uint32_t setupRequestSinceMs = 0;
static TlSetupResp setupInfo;
static bool setupInfoValid = false;
static uint32_t setupInfoMs = 0;
static bool setupScreenActive = false;
static uint32_t setupScreenSinceMs = 0;

// ---- telemetry (sent to the ESP32 in every TL_STATUS request) ----
static uint32_t bootMagic = 0;  // survives soft reset (SRAM not cleared)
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

void linkIdleHook() {
  hwWatchdogFeed();
  pumpEspLog();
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
static void showStatusScreen() {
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
  if (linkFailStreak < 255) linkFailStreak++;
  lastError = (r == LINK_TIMEOUT) ? E_LINK_TIMEOUT : E_LINK_CORRUPT;
}

static void maybeResetEsp32() {
  if (linkFailStreak < LINK_FAILS_BEFORE_ESP_RESET) return;
  uint32_t now = millis();
  if (lastEspResetMs != 0 && now - lastEspResetMs < ESP_RESET_MIN_INTERVAL_MS) return;
  if (espResetsWithoutSuccess >= ESP_RESETS_BEFORE_BOARD_RESET) {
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
                                                 : "down");
    Serial.print(", free heap ");
    Serial.println(s.free_heap);
  }
  espStatus = s;
  espStatusValid = true;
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
  Serial.print("Tronbyt M4 dual-chip. Reset cause: 0x");
  Serial.println(resetCause, HEX);
  if (bootMagic == BOOT_MAGIC) resetCount++;
  bootMagic = BOOT_MAGIC;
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
  if (!espInSetup()) advancePlayback();

  uint32_t now = millis();
  if (now - lastPollMs >= STATUS_POLL_MS) {
    lastPollMs = now;
    pollStatus();
    maybeResetEsp32();
    serviceSetup(now);
  }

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
      now - lastPanelUpdateMs > 250) {
    showStatusScreen();
  }
  delay(1);
}
