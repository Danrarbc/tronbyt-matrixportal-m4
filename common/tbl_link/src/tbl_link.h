// Shared definitions for the SAMD51 <-> ESP32 SPI link ("TL" frames).
// Both chips compile this same file; the wire format is documented in
// firmware/dual-chip/PROTOCOL.md. Change both sides together and bump
// TL_PROTO_VERSION whenever a struct below changes.
#pragma once

#include <stddef.h>
#include <stdint.h>

#define TL_PROTO_VERSION 1

// Every SPI transaction is exactly this many bytes in both directions.
// Multiple of 4 (ESP32 slave DMA requirement); big enough for one 64x32
// RGB565 frame plus framing.
#define TL_XFER_BYTES 4128u
#define TL_HEADER_BYTES 8u
#define TL_CRC_BYTES 4u
#define TL_MAX_PAYLOAD (TL_XFER_BYTES - TL_HEADER_BYTES - TL_CRC_BYTES)

#define TL_PANEL_WIDTH 64u
#define TL_PANEL_HEIGHT 32u
#define TL_FRAME_BYTES (TL_PANEL_WIDTH * TL_PANEL_HEIGHT * 2u)
#define TL_MAX_FRAMES 24u
#define TL_MAX_TOTAL_MS 60000u
#define TL_MAX_FRAME_MS 30000u

#define TL_MAGIC0 0x54 // 'T'
#define TL_MAGIC1 0x4C // 'L'

// Request types (SAMD51 -> ESP32). A response carries type | 0x80.
enum TlType : uint8_t {
  TL_NOP = 0x00,
  TL_STATUS = 0x01,
  TL_ANIM_INFO = 0x02,
  TL_GET_FRAME = 0x03,
  TL_RELEASE = 0x04,
  TL_SKIP = 0x05,
  // Optional extension (0.4.0): setup-mode query / request. An ESP32 that
  // does not know it answers TL_ERR_TYPE; no existing struct changed, so
  // TL_PROTO_VERSION stays 1.
  TL_SETUP = 0x06,
  // Optional extensions (0.5.0), answered with TL_ERR_TYPE by older ESP32
  // firmware: the SAMD51 image carried by the ESP32, and update progress.
  TL_FW_INFO = 0x07,
  TL_FW_READ = 0x08,
  TL_RESPONSE_BIT = 0x80,
  // Sent by the ESP32 when it has nothing to answer (first transaction
  // after boot, or after a request it could not even frame-check).
  TL_IDLE = 0xFF,
};

enum TlStatus : uint8_t {
  TL_OK = 0,
  TL_ERR_CRC = 1,        // request failed its CRC32 check
  TL_ERR_FRAMING = 2,    // bad magic / length, or a short transfer
  TL_ERR_TYPE = 3,       // unknown request type
  TL_ERR_NOT_READY = 4,  // no animation is ready
  TL_ERR_STALE = 5,      // anim_id does not match the ready animation
  TL_ERR_INDEX = 6,      // frame index out of range
  TL_ERR_LEN = 7,        // payload length wrong for the request type
  TL_ERR_DECODE = 8,     // the ESP32 could not decode this frame (no garbage is sent)
  TL_ERR_NO_MEMORY = 9,  // the ESP32's decoder ran out of heap for this frame
};

// ESP32 animation slot state, reported in TlStatusResp.anim_state.
enum TlAnimState : uint8_t {
  TL_ANIM_EMPTY = 0,     // nothing ready; a fetch is due or backing off
  TL_ANIM_BUILDING = 1,  // fetch/decode in progress
  TL_ANIM_READY = 2,     // anim_id is complete and can be pulled
};

enum TlWifiState : uint8_t {
  TL_WIFI_DOWN = 0,
  TL_WIFI_CONNECTING = 1,
  TL_WIFI_UP = 2,
  // 0.4.0: the ESP32 runs its WiFi setup portal (own access point), not
  // Tronbyt. Older SAMD51 firmware treats it like "not up".
  TL_WIFI_SETUP = 3,
  // 0.5.0: the ESP32 is downloading its own update. It answers late or not
  // at all while flash is being erased; do not reset it.
  TL_WIFI_UPDATING = 4,
  // 0.5.0: the ESP32 restarts on purpose within a second. Link failures
  // until it is back are expected.
  TL_WIFI_RESTARTING = 5,
};

// TlSetupReq.action
enum TlSetupAction : uint8_t {
  TL_SETUP_QUERY = 0,  // just report (TlSetupResp)
  TL_SETUP_ENTER = 1,  // restart into setup mode (no-op if already in it)
};

// TlSetupResp.reason: why the ESP32 is in setup mode.
enum TlSetupReason : uint8_t {
  TL_SETUP_REASON_NONE = 0,       // not in setup mode
  TL_SETUP_REASON_NO_CONFIG = 1,  // no WiFi network configured
  TL_SETUP_REASON_JOIN_FAILED = 2,// configured network not joined within 3 min
  TL_SETUP_REASON_REQUESTED = 3,  // SAMD51 sent TL_SETUP_ENTER (button at boot)
  TL_SETUP_REASON_NO_SERVER = 4,  // 0.5.0: WiFi is set, the Tronbyt server or device id is not
};

#pragma pack(push, 1)

struct TlHeader {
  uint8_t magic0;
  uint8_t magic1;
  uint8_t type;
  uint8_t status;
  uint16_t seq;  // master's sequence number, echoed in the response
  uint16_t len;  // payload bytes following the header
};

// TL_STATUS request: the SAMD51's own telemetry, so the ESP32 can log it
// over its UART and forward it to Tronbyt as X-M4-* headers.
struct TlStatusReq {
  uint8_t proto_version;
  uint8_t reset_cause;   // SAMD51 RSTC->RCAUSE at boot
  uint16_t last_error;   // SAMD-side error code (see samd51 main.cpp)
  uint32_t uptime_s;
  uint32_t resets;       // soft resets counted via a magic in SRAM
  uint32_t link_errors;  // failed exchanges since boot
  uint32_t esp_resets;   // times the SAMD51 pulsed ESP32_RESETN
  uint32_t anims_shown;
};

struct TlStatusResp {
  uint8_t proto_version;
  uint8_t wifi_state;    // TlWifiState
  int8_t rssi;
  uint8_t anim_state;    // TlAnimState
  uint32_t anim_id;      // valid when anim_state == TL_ANIM_READY
  uint32_t ip;           // IPv4, first octet in the lowest byte
  uint32_t uptime_s;
  uint32_t free_heap;
  uint32_t min_free_heap;
  uint32_t largest_block;
  uint32_t fetch_ok;
  uint32_t fetch_fail;
  uint16_t last_error;   // ESP32-side error code (see esp32 tronbyt.h)
  int16_t last_http_status;
  char fw_version[16];
};

struct TlAnimInfoResp {
  uint32_t anim_id;
  uint16_t width;
  uint16_t height;
  uint16_t frame_count;
  uint16_t loops;        // whole-sequence repeats to fill the dwell
  uint32_t total_ms;     // dwell: how long to show this animation
  uint8_t brightness;    // 0..100, already applied to the pixels
  uint8_t reserved[3];
  uint16_t durations_ms[TL_MAX_FRAMES];
};

struct TlFrameReq {
  uint32_t anim_id;
  uint16_t index;
  uint16_t reserved;
};

struct TlFrameResp {
  uint32_t anim_id;
  uint16_t index;
  uint16_t duration_ms;
  uint8_t pixels[TL_FRAME_BYTES]; // RGB565 little-endian, row-major
};

struct TlReleaseReq {
  uint32_t anim_id;
};

struct TlSetupReq {
  uint8_t action;        // TlSetupAction
  uint8_t reserved[3];
};

struct TlSetupResp {
  uint8_t active;        // 1 = setup portal running
  uint8_t reason;        // TlSetupReason
  uint8_t ap_secured;    // 1 = the access point has a password
  uint8_t reserved;
  uint32_t ap_ip;        // portal address, first octet in the lowest byte
  char ap_name[24];      // NUL-terminated access point name
};

// TL_FW_INFO request. Optional: an empty payload is accepted too, and ESP32
// firmware that does not know this one ignores it.
struct TlFwInfoReq {
  uint32_t build;          // FW_BUILD the SAMD51 runs, for /status
};

// TlFwInfoResp.flags
enum TlFwFlags : uint8_t {
  TL_FW_AVAILABLE = 1,  // size/crc32/build/version describe a SAMD51 image
};

struct TlFwInfoResp {
  uint8_t flags;           // TlFwFlags
  uint8_t update_percent;  // progress while wifi_state is TL_WIFI_UPDATING
  uint16_t reserved;
  uint32_t size;           // bytes, to be placed at 0x4000
  uint32_t crc32;          // tl_crc32 of the whole image
  uint32_t build;          // FW_BUILD it was compiled with
  char version[16];
};

#define TL_FW_CHUNK_BYTES 4096u

struct TlFwReadReq {
  uint32_t offset;         // multiple of TL_FW_CHUNK_BYTES
};

struct TlFwReadResp {
  uint32_t offset;
  uint16_t len;            // TL_FW_CHUNK_BYTES, less for the last chunk
  uint16_t reserved;
  uint8_t data[TL_FW_CHUNK_BYTES];
};

#pragma pack(pop)

static_assert(sizeof(TlHeader) == TL_HEADER_BYTES, "header size");
static_assert(sizeof(TlFrameResp) <= TL_MAX_PAYLOAD, "frame must fit one transfer");
static_assert(sizeof(TlStatusResp) <= TL_MAX_PAYLOAD, "status fits");
static_assert(sizeof(TlAnimInfoResp) <= TL_MAX_PAYLOAD, "info fits");
static_assert(sizeof(TlSetupReq) == 4, "setup req");
static_assert(sizeof(TlSetupResp) == 32, "setup resp");
static_assert(sizeof(TlFwInfoResp) == 32, "fw info resp");
static_assert(sizeof(TlFwReadResp) <= TL_MAX_PAYLOAD, "firmware chunk fits");
static_assert(TL_XFER_BYTES % 4 == 0, "ESP32 slave DMA needs multiples of 4");

#ifdef __cplusplus
extern "C" {
#endif

// zlib/IEEE 802.3 CRC32 (reflected 0xEDB88320, init and xorout 0xFFFFFFFF).
uint32_t tl_crc32(const uint8_t *data, size_t length);

// Write a complete frame (header, payload, CRC, zero padding) into `xfer`,
// which must be TL_XFER_BYTES long. Returns false if len > TL_MAX_PAYLOAD.
bool tl_build(uint8_t *xfer, uint8_t type, uint8_t status, uint16_t seq,
              const void *payload, uint16_t len);

// Validate a received transfer. On TL_OK, *header is filled and *payload
// points into `xfer`. Returns TL_ERR_FRAMING or TL_ERR_CRC otherwise.
uint8_t tl_parse(const uint8_t *xfer, size_t received, TlHeader *header,
                 const uint8_t **payload);

#ifdef __cplusplus
}
#endif
