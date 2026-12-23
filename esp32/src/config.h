#pragma once

#include "fw_version.h"

// ---- Settings ----
// Since 0.4.0 WiFi and Tronbyt settings come from NVS (written by the setup
// portal, settings.cpp). secrets.h is an optional developer convenience: its
// values are used for any setting NVS does not have. Without it (or with
// -DTRONBYT_NO_SECRETS, as scripts/build_release.py builds) the image
// contains no credentials at all and the first boot starts the setup portal.
#if __has_include("secrets.h") && !defined(TRONBYT_NO_SECRETS)
#include "secrets.h"
#define TRONBYT_HAVE_SECRETS_H 1
#else
#define TRONBYT_HAVE_SECRETS_H 0
#endif
#ifndef WIFI_SSID
#define WIFI_SSID ""
#endif
#ifndef WIFI_PASS
#define WIFI_PASS ""
#endif
#ifndef TRONBYT_BASE_URL
#define TRONBYT_BASE_URL ""
#endif
#ifndef TRONBYT_DEVICE_ID
#define TRONBYT_DEVICE_ID ""
#endif
#ifndef TRONBYT_API_KEY
#define TRONBYT_API_KEY ""
#endif

// ---- Transport to Tronbyt ----
// 1: WebSocket  ws://{base}/{device_id}/ws  (server pushes images; see
//    ws_client.cpp and PROTOCOL.md "Tronbyt WebSocket").
// 0: poll GET {base}/{device_id}/next with HTTPClient (tronbyt.cpp).
// Override in secrets.h or with -DTRONBYT_TRANSPORT_WS=0 (env airlift_poll).
#ifndef TRONBYT_TRANSPORT_WS
#define TRONBYT_TRANSPORT_WS 1
#endif

#define FIRMWARE_VERSION FW_VERSION "+dual-chip"
#define FIRMWARE_TYPE "MatrixPortal-M4-DualChip"

// ---- Pins: AirLift ESP32 side (adafruit/nina-fw boards/esp32/board.h) ----
// SAMD51 SPIWIFI (SERCOM3, Arduino SPI) <-> these ESP32 GPIOs.
#define PIN_SPI_MOSI 14
#define PIN_SPI_MISO 23
#define PIN_SPI_SCK 18
#define PIN_SPI_CS 5      // SAMD51 pin 33 (SPIWIFI_SS)
#define PIN_READY 33      // SAMD51 pin 31 (SPIWIFI_ACK); HIGH = slave armed
// GPIO0 (SAMD51 pin 29) and EN (SAMD51 pin 30) belong to the SAMD51; this
// firmware never drives them. UART0 (GPIO1 TX / GPIO3 RX) is SAMD51 Serial2.

// SPI mode must match samd51/src/main/config.h. NINA uses mode 0 with DMA at
// 8 MHz on the same wires, which is known to work on this board.
#define LINK_SPI_MODE 0
// Keep READY low at least this long between transactions so the master's
// "wait for low" poll sees every edge (see PROTOCOL.md, handshake).
#define LINK_MIN_LOW_US 25

// ---- Tronbyt / conversion (mirrors relay/src/upstream.rs + convert.rs) ----
#define DEFAULT_DWELL_MS 15000u
#define MAX_DWELL_SECS 60u
#define HTTP_TIMEOUT_MS 15000u
// The WebP receive buffer: one block allocated at boot, the only large buffer
// (frames are decoded on demand, there is no frame store). Sized so the
// decoder still fits next to it with WiFi + WS up. Budget, from the hardware
// measurements of build 0.2.0 (111 KB free after init *with* the 96 KB frame
// store; ~60 KB taken by WiFi + WS once connected):
//   ~207 KB free after init without the frame store
//   - 48 KB this buffer - 8 KB frame cache - 4 KB larger link stack
//   - ~60 KB WiFi + WS  =>  ~87 KB free with WS up
// The decoder (WebPAnimDecoder) peaks, measured with libwebp 1.5.0 on 64x32:
//   VP8L (lossless, what Tronbyt sends): 45-60 KB, largest block 12.5-23.6 KB
//     (2 x 8 KB canvases + Huffman tables up to ~16-24 KB + 12.5 KB ARGB
//     pixel/row cache + transforms/meta ~8 KB)
//   VP8 (lossy): 31-51 KB
// so ~27 KB stays free at the worst point. Build 0.2.0 confirmed the VP8L
// figure: Perlin Noise took min_free_heap from ~54 KB to 1.3 KB.
// A 64 KB buffer would leave ~10-15 KB, too close to the WiFi RX bursts.
// Tronbyt server setting to match: TRONBYT_MAX_CHUNK_SIZE_ESP=48000.
#define WS_MAX_CHUNK_BYTES (48u * 1024u)
#define WEBP_BUFFER_BYTES WS_MAX_CHUNK_BYTES
#define MAX_WEBP_BYTES WEBP_BUFFER_BYTES
// Chunk size reported to the server as max_chunk_size in client_info, for a
// server that honours it (tronbyt/server, proposed). Below the buffer: the
// 0.3.1 and 0.4.0 soaks ran out of heap mid-decode at 48000 and recovered at
// 40000, so 40000 is the tested value. Older servers ignore the field and use
// TRONBYT_MAX_CHUNK_SIZE_ESP.
#define WS_REPORTED_CHUNK_BYTES 40000u
// Largest source canvas accepted: the panel size. Tronbyt renders 64x32 for
// this device type (no 2x renders), and a 128x64 lossless decoder would need
// ~130 KB, more than this heap has. Larger sources are skipped from the
// header alone (WebPGetInfo), before the decoder allocates anything:
// ERR_SOURCE_TOO_LARGE, /status images.source_too_large.
#define MAX_SOURCE_WIDTH 64u
#define MAX_SOURCE_HEIGHT 32u
#define MAX_SOURCE_FRAMES 1000u

// On-demand decode must answer one GET_FRAME within the SAMD51's per-frame
// READY timeout (LINK_FRAME_READY_TIMEOUT_MS = 1000 in samd51 config.h).
// Images whose measured worst case exceeds this budget are rejected before
// READY, as are images whose whole pull would freeze the panel too long.
#define LINK_FRAME_BUDGET_MS 600u
#define LINK_PULL_BUDGET_MS 4000u

// Fetch retry backoff after a failed /next.
#define FETCH_BACKOFF_MIN_MS 2000u
#define FETCH_BACKOFF_MAX_MS 30000u
// Drop a READY animation the SAMD51 has not pulled for this long, so a
// stuck or rebooting SAMD51 never gets very stale content.
#define READY_MAX_AGE_MS 120000u
// Restart the ESP32 if WiFi has been down this long (after it had joined).
#define WIFI_RESTART_AFTER_MS 300000u

// ---- Setup mode (portal.cpp) ----
// Never joined the configured network this long after boot: restart into
// setup mode (which keeps retrying the network, see below).
#define SETUP_AFTER_JOIN_FAIL_MS 180000u
// In setup mode entered that way, try the saved network again this often
// while no phone/laptop is connected to the setup access point; joining it
// restarts into normal mode.
#define SETUP_STA_RETRY_MS 60000u
#define SETUP_STA_ATTEMPT_MS 20000u
// Setup mode entered with the button but with a network configured: back to
// normal mode after this long without anyone on the access point.
#define SETUP_IDLE_EXIT_MS 600000u
// Access point: "Tronbyt-M4-XXXX" (last 2 MAC bytes). Open by default (see
// README "Setup portal"); define a password of 8..63 characters in
// secrets.h to protect it.
#define SETUP_AP_PREFIX "Tronbyt-M4-"
#ifndef SETUP_AP_PASSWORD
#define SETUP_AP_PASSWORD ""
#endif
#define SETUP_AP_CHANNEL 6

// ---- WiFi receive buffers (memwatch.cpp) ----
// The driver may hold this many received packets before it drops some, on
// top of ~19 KB it always holds. Each costs 2420 B of heap (measured), so the
// SDK default of 32 can take ~77 KB; the 0.4.0 soak saw ~45 KB vanish for a
// moment in each out-of-memory event. ~90 KB is free at rest and the decoder
// peaks at ~59 KB, which leaves ~31 KB. The first 0.5.0 soak ran with 12
// (29 KB): no out-of-memory event in 56 h, but all 12 were in use at times
// and the heap fell to 5.4 KB. 8 is 19 KB, still above the block-ack window
// (6) and the 4 full packets one TCP connection has in flight (5760 B
// window).
#ifndef WIFI_DYNAMIC_RX_BUFFERS
#define WIFI_DYNAMIC_RX_BUFFERS 8
#endif

// ---- Over-the-air update (ota.cpp) ----
#define OTA_READ_TIMEOUT_MS 20000
#define OTA_TOTAL_TIMEOUT_MS 600000u
// A new version is confirmed once it has reached Tronbyt and the SAMD51,
// but not before it has run this long...
#define OTA_CONFIRM_MIN_MS 20000u
// ...and is undone if it has not managed that by then.
#define OTA_CONFIRM_TIMEOUT_MS 300000u

// ---- Out-of-memory retry (anim.cpp) ----
// When libwebp cannot allocate, wait and decode again instead of skipping:
// up to OOM_RETRY_MAX retries, waiting OOM_RETRY_STEP_MS x try number
// (25+50+75+100 = 250 ms in total). A GET_FRAME retry must also finish
// within OOM_GET_FRAME_DEADLINE_MS of the request (SAMD51 waits up to 1000 ms
// for READY); a retry that would not fit is not attempted.
#define OOM_RETRY_MAX 4u
#define OOM_RETRY_STEP_MS 25u
#define OOM_GET_FRAME_DEADLINE_MS 800u

// ---- Network identity / health endpoint ----
// DHCP hostname (stable, for DHCP reservations). Override in secrets.h.
#ifndef DEVICE_HOSTNAME
#define DEVICE_HOSTNAME "tronbyt-m4"
#endif
// GET http://<board-ip>/status (health.cpp).
#define HEALTH_HTTP_PORT 80
#define HEALTH_REQUEST_TIMEOUT_MS 300

// ---- WebSocket transport (TRONBYT_TRANSPORT_WS 1) ----
// Tronbyt WS protocol version we implement: "queued" + "displaying" ACKs.
#define WS_PROTOCOL_VERSION 1
#define WS_CONNECT_TIMEOUT_MS 10000
// Per-read timeout once a frame has started arriving.
#define WS_READ_TIMEOUT_MS 2000
// We send a ping this often; the server (gorilla/websocket) answers pong.
#define WS_PING_INTERVAL_MS 30000u
// No byte (data, pong, anything) for this long = dead socket, reconnect.
#define WS_SILENT_TIMEOUT_MS 75000u
// A message that stops arriving mid-frame for this long = dead socket.
#define WS_STALL_TIMEOUT_MS 15000u
// Reconnect backoff after a failed connect or a dropped socket.
#define WS_BACKOFF_MIN_MS 2000u
#define WS_BACKOFF_MAX_MS 60000u
// Text (JSON) messages longer than this are discarded; the server's are <100 B.
#define WS_TEXT_MAX 512
// First read of every frame lands here before we know its type/size.
#define WS_SCRATCH_BYTES 1024
