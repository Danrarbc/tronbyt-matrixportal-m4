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
    Serial.print(s.wifi_state == TL_WIFI_UP ? "up" : "down");
    Serial.print(", free heap ");
    Serial.println(s.free_heap);
  }
  espStatus = s;
  espStatusValid = true;
  return true;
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
  advancePlayback();

  uint32_t now = millis();
  if (now - lastPollMs >= STATUS_POLL_MS) {
    lastPollMs = now;
    pollStatus();
    maybeResetEsp32();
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
