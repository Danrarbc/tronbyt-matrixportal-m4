// Animation slot shared between the receive/validate loop and the SPI link
// task. Frames are decoded on demand from the received WebP (no frame store).
#pragma once

#include <stdint.h>
#include <stddef.h>

#include "tbl_link.h"

// Ownership:
//  - The WebP buffer (animWebpBuffer()) may be written only between
//    animBeginBuild() and animPublish()/animAbortBuild() (state BUILDING).
//  - While READY, the link task decodes frames from it on demand.
//  - Every state transition and every decoder use takes one mutex, so the
//    loop can never pull the buffer out from under a GET_FRAME decode.
struct AnimSlot {
  volatile uint8_t state;      // TlAnimState
  volatile uint32_t id;
  uint32_t readySinceMs;
  uint16_t frameCount;         // kept frames (<= TL_MAX_FRAMES)
  uint16_t loops;
  uint32_t totalMs;
  uint8_t brightness;
  uint16_t durations[TL_MAX_FRAMES];
  uint16_t sourceIndex[TL_MAX_FRAMES];  // WebP frame shown as kept frame k
  size_t webpLength;
  uint16_t sourceWidth;
  uint16_t sourceHeight;
  uint32_t worstGetFrameMs;    // estimate from the integrity pass
  uint32_t slowestFrameUs;     // slowest source frame in the integrity pass
  uint32_t imageTag;           // gHealth.imagesReceived when it was checked
};

extern AnimSlot gAnim;

// libwebp heap use, measured through the allocation hooks in the vendored
// lib/libwebp/src/utils/utils.c. A "decode" is one integrity pass or one
// SAMD51 pull (decoder open -> closed). Bytes include allocator overhead.
struct DecoderMem {
  volatile uint32_t lastPeak;      // peak bytes held by libwebp, last decode
  volatile uint32_t maxPeak;       // highest lastPeak since boot
  volatile uint32_t largestAlloc;  // largest single libwebp request since boot
  volatile uint32_t minFree;       // lowest free heap seen during any decode (0 = none yet)
};
extern DecoderMem gDecoderMem;

// ---- Out-of-memory retry and snapshot (0.4.0) ----
// A decode whose libwebp allocation fails is retried (config.h OOM_RETRY_*)
// before it is given up. Counters (exported in /status "images"):
struct OomCounters {
  volatile uint32_t events;       // decodes that hit out-of-memory (counted once, at the first failure)
  volatile uint32_t retryOk;      // of those, decoded fine on a retry
  volatile uint32_t retryFailed;  // of those, given up (also counted in decoder_no_memory)
};
extern OomCounters gOom;

enum OomContext : uint8_t { OOM_CTX_NONE = 0, OOM_CTX_CHECK = 1, OOM_CTX_GET_FRAME = 2 };
enum OomOutcome : uint8_t {
  OOM_PENDING = 0,   // retrying right now
  OOM_RETRY_OK = 1,
  OOM_GAVE_UP = 2,   // all retries failed
  OOM_NO_TIME = 3,   // GET_FRAME: another retry would not fit the SAMD51's timeout
  OOM_ABORTED = 4,   // GET_FRAME: the image left the slot while waiting
};

// The first failure of the most recent out-of-memory event. Fixed struct,
// written without allocating; /status "last_oom", serial "[oom]".
struct OomSnapshot {
  uint32_t event;          // gOom.events at this event (0 = none yet)
  uint32_t uptimeS;
  uint8_t context;         // OomContext
  uint8_t outcome;         // OomOutcome
  uint8_t retries;         // retries made
  uint8_t rxActive;        // a WS binary message was arriving at the failure
  uint32_t freeHeap;       // esp_get_free_heap_size() at the failed allocation
  uint32_t largestBlock;   // heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), same moment
  uint32_t freeBefore;     // free heap right before this decode's WebPAnimDecoderNew
  uint32_t largestBefore;
  uint32_t requestBytes;   // size libwebp asked for
  uint32_t decoderBytes;   // heap libwebp held at the failure (this decode)
  uint32_t image;          // images.received number of the image being decoded
  uint32_t animId;         // GET_FRAME: anim id (0 in the check pass)
  int16_t sourceFrame;     // source frame being decoded (-1 = WebPAnimDecoderNew)
  int16_t keptIndex;       // GET_FRAME: kept frame requested (-1 in the check pass)
  uint32_t webpBytes;      // size of the WebP being decoded
  uint32_t rxBuffered;     // WS binary message (current, or last if none): bytes received
  uint32_t rxTotal;        //   ... and announced by its frame headers
  int32_t rxAgeMs;         //   ms since it started arriving (-1 = no message yet)
  int32_t sockPending;     // unread bytes queued in lwIP for the socket (-1 = no socket)
  uint32_t retryMs;        // first failure -> outcome
  int32_t wifiBytes;       // packet buffers the WiFi driver held at the failure (memwatch.h)
  int32_t wifiBlocks;      //   ... how many
  int32_t lwipBytes;       // heap lwIP held at the failure
};
extern OomSnapshot gLastOom;

// WebSocket receive progress, written by ws_client.cpp, read by the snapshot.
struct RxProgress {
  volatile uint8_t active;     // a binary message is being received
  volatile uint32_t buffered;  // its bytes received so far
  volatile uint32_t total;     // its length from the frame header(s)
  volatile uint32_t startMs;   // millis() when it started arriving (0 = never)
  volatile int sockFd;         // WS socket, -1 when not connected
};
extern RxProgress gRx;

const char *oomContextName(uint8_t c);
const char *oomOutcomeName(uint8_t o);

// Allocate the WebP receive buffer (WEBP_BUFFER_BYTES, one block, at boot),
// the two-frame RGB565 cache and the lock. Returns false if out of memory.
bool animInit();

uint8_t *animWebpBuffer();
size_t animWebpCapacity();

// Error codes reported as TlStatusResp.last_error.
enum AnimError : uint16_t {
  ERR_NONE = 0,
  ERR_WIFI_DOWN = 1,
  ERR_HTTP_CONNECT = 2,
  ERR_HTTP_STATUS = 3,
  ERR_BODY_TOO_LARGE = 4,
  ERR_NO_MEMORY = 5,
  ERR_EMPTY_BODY = 6,
  ERR_WEBP_DECODE = 7,
  ERR_BAD_DIMENSIONS = 8,
  ERR_TOO_MANY_FRAMES = 9,
  ERR_BODY_READ = 10,
  ERR_WS_CONNECT = 11,      // WebSocket connect/upgrade failed or dropped
  ERR_SERVER_ERROR = 12,    // Tronbyt sent {"status":"error"} over WS
  ERR_TOO_SLOW = 13,        // a GET_FRAME would exceed LINK_FRAME_BUDGET_MS
  ERR_DECODER_NO_MEMORY = 14, // libwebp could not allocate (not a corrupt file)
  ERR_SOURCE_TOO_LARGE = 15,  // canvas over MAX_SOURCE_WIDTH x MAX_SOURCE_HEIGHT
};

// Short name for logs ("corrupt webp", "decoder out of memory", ...).
const char *animErrorName(AnimError err);

// State BUILDING, buffer holds `length` bytes: validate with a full decode
// pass, plan kept frames/durations/repeats (convert.rs logic). Fills gAnim
// metadata (not state/id). Caller then publishes or aborts.
AnimError animPrepare(size_t length, uint32_t dwellMs, uint8_t brightness);

// State transitions (all under the lock).
bool animBeginBuild();                   // EMPTY -> BUILDING
void animAbortBuild();                   // BUILDING -> EMPTY
void animPublish(uint32_t id);           // BUILDING -> READY
bool animRelease(uint32_t id);           // READY(id) -> EMPTY
bool animInvalidateReady();              // READY(any) -> EMPTY (replace/skip)
bool animDiscardIfOlderThan(uint32_t ms);// READY too long -> EMPTY

// Link task. Return a TlStatus (TL_OK, TL_ERR_NOT_READY, TL_ERR_STALE,
// TL_ERR_INDEX, TL_ERR_DECODE for a corrupt bitstream, TL_ERR_NO_MEMORY when
// libwebp could not allocate).
uint8_t animFillInfo(TlAnimInfoResp *info);
uint8_t animRenderFrame(uint32_t id, uint16_t index, uint8_t *pixels,
                        uint16_t *durationMs);
