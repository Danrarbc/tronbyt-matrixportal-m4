#pragma once

#include "fw_version.h"
#include "tbl_link.h"

// ---- Panel (same meaning as firmware/arduino secrets.h) ----
// The link format is fixed at 64x32 (TL_PANEL_WIDTH/HEIGHT in tbl_link.h).
#define PANEL_WIDTH TL_PANEL_WIDTH
#define PANEL_HEIGHT TL_PANEL_HEIGHT
// 6 = 64 shades per channel (max for RGB565). Lower to 4/3 if it flickers.
#define BIT_DEPTH 6
// HUB75 address lines: 3 (16px), 4 (32px) or 5 (64px) high.
#define ADDR_PIN_COUNT 4
// "BGR" if red/blue are swapped, "RBG" if green/blue are swapped.
#define COLOR_ORDER "RGB"

// ---- Link to the ESP32 (pins from the matrixportal_m4 variant.h) ----
// SPIWIFI (= SPI, SERCOM3): SCK 34, MISO 35, MOSI 36.
// SPIWIFI_SS 33 -> ESP32 GPIO5 (CS)
// SPIWIFI_ACK 31 <- ESP32 GPIO33 (READY, active high in this protocol)
// ESP32_RESETN 30 -> ESP32 EN
// ESP32_GPIO0 29 -> ESP32 GPIO0 (boot strap: HIGH = run app)
// Serial2 (RX 27, TX 28) <-> ESP32 UART0 (log output, and flashing)
#define LINK_SPI_HZ 8000000UL
#define LINK_SPI_MODE SPI_MODE0  // must match LINK_SPI_MODE in esp32/src/config.h

// Every wait on the ESP32 is bounded (the stock WiFiNINA driver's untimed
// busy-wait is what froze the old client).
#define LINK_READY_TIMEOUT_MS 50   // READY high before a transaction
// During a frame download the ESP32 decodes each frame on demand before it
// raises READY, so those transfers wait longer. The ESP32 rejects images
// whose measured worst case exceeds LINK_FRAME_BUDGET_MS (600 ms) before it
// offers them, so this leaves 400 ms of margin.
#define LINK_FRAME_READY_TIMEOUT_MS 1000
#define LINK_LOW_WAIT_US 2000      // READY low after a transaction
#define LINK_RETRIES 3             // per command / per frame

// Poll the ESP32 status this often (also the latency to notice a new image).
#define STATUS_POLL_MS 250
// Reset the ESP32 after this many consecutive failed exchanges...
#define LINK_FAILS_BEFORE_ESP_RESET 12
// ...but not more often than this (it needs ~1 s to boot + WiFi time).
#define ESP_RESET_MIN_INTERVAL_MS 30000
// The ESP32 must say hello within this after a reset.
#define ESP_BOOT_TIMEOUT_MS 8000
// Give up and reset the whole board after this many ESP32 resets in a row
// without one successful exchange in between.
#define ESP_RESETS_BEFORE_BOARD_RESET 5

// A planned ESP32 restart (it announces TL_WIFI_RESTARTING, or we pulsed its
// reset line): link failures within this time are expected. They are counted
// separately, and do not lead to an ESP32 reset. Ends early once the
// restarted ESP32 answers.
#define ESP_RESTART_GRACE_MS 10000UL
// While the ESP32 updates itself its answers stall during flash erases. Each
// answered status poll renews this, so an ESP32 that dies mid-update is
// still noticed.
#define ESP_UPDATE_GRACE_MS 15000UL

// ---- Display firmware update from the ESP32 (fw_update.cpp) ----
#define FW_CHECK_FIRST_MS 8000UL     // after the ESP32's first answer
#define FW_CHECK_INTERVAL_MS 30000UL
// Give up after this many failed downloads since boot, and after this many
// installs (counted across resets) that did not raise our build number.
#define FW_MAX_STAGE_FAILS 3
#define FW_MAX_APPLIES 2

// Mark content as stale (one dim red pixel, bottom-right) when no new image
// has arrived for this long; Tronbyt dwell is at most 60 s.
#define STALE_MS 180000UL
// With nothing cached, draw a status screen after this long.
#define STATUS_SCREEN_AFTER_MS 5000UL

// ---- WiFi setup mode (ESP32 0.4.0+) ----
// Matrix Portal M4 buttons (variant pins 2 = UP / PB22, 3 = DOWN / PB23),
// active low. Holding either while the board starts (through the panel
// self-test, ~2 s) asks the ESP32 for its setup portal (TL_SETUP).
#define BUTTON_UP_PIN 2
#define BUTTON_DOWN_PIN 3
// Keep asking for this long (the ESP32 may still be booting).
#define SETUP_REQUEST_TIMEOUT_MS 60000UL
// Refresh the access point name/address this often while in setup mode.
#define SETUP_INFO_REFRESH_MS 5000UL
// Setup screen scroll step.
#define SETUP_SCROLL_MS 40UL

// ---- Built-in ESP32 bridge (esptool / WebSerial ESPTool over this USB port) ----
// The display firmware switches into a USB <-> ESP32 UART bridge when the
// host sends an esptool SYNC frame (see main.cpp, "bridge mode"). It leaves
// bridge mode, resetting both chips, when:
//  - no byte in either direction for BRIDGE_IDLE_NO_ESP_MS and the ESP32 ROM
//    loader never answered (false start, or the tool gave up), or
//  - no byte in either direction for BRIDGE_IDLE_MS after it did answer
//    (long enough for a 4 MB chip erase, which is silent), or
//  - the host closed the port: DTR was high with the last host bytes and has
//    been low for BRIDGE_DTR_LOW_MS with no traffic meanwhile.
#define BRIDGE_IDLE_NO_ESP_MS 10000UL
#define BRIDGE_IDLE_MS 30000UL
#define BRIDGE_DTR_LOW_MS 1000UL

// An ESP32 that has never answered the link since boot (stock NINA, or no
// firmware): reset it only this often and never escalate to a board reset,
// so a first install through the built-in bridge is never interrupted.
#define ESP_RESET_NO_FW_INTERVAL_MS 120000UL
