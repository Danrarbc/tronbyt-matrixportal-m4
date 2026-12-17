// WebP -> RGB565 conversion (C++ port of relay/src/convert.rs), decoded on
// demand.
//
// There is no frame store. The received WebP stays in one buffer allocated
// at boot (WEBP_BUFFER_BYTES). animPrepare() validates it with a full decode
// pass (pixels discarded), reads frame durations from the demuxer and
// computes which <= 24 frames to show and for how long. When the SAMD51 then
// asks for frame k (TL_GET_FRAME), animRenderFrame() decodes forward to that
// source frame with one WebPAnimDecoder kept open across the request
// sequence, converts it to 64x32 RGB565, and keeps the last two converted
// frames so a retried request never has to rewind the decoder.

#include "anim.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/semphr.h>
#include <string.h>

#include "config.h"
#include "webp/decode.h"
#include "webp/demux.h"

AnimSlot gAnim;
DecoderMem gDecoderMem;

static uint8_t *gWebp = nullptr;            // WEBP_BUFFER_BYTES, allocated at boot
static SemaphoreHandle_t gLock = nullptr;   // slot state transitions + decoder use

// Decoder used by the link task; open only while the SAMD51 pulls frames.
static WebPAnimDecoder *gDec = nullptr;
static uint16_t gDecNext = 0;  // source frame index GetNext() will produce next

// Last two converted frames (8 KB). The SAMD51 pipelines GET_FRAME(i+1)
// behind GET_FRAME(i); if frame i fails its CRC it re-requests i after the
// decoder already moved past it.
struct CacheEntry {
  uint32_t id;
  int32_t index;  // -1 = empty
  uint8_t *pixels;
};
static CacheEntry gCache[2];
static uint8_t gCacheNext = 0;

static void lock() { xSemaphoreTake(gLock, portMAX_DELAY); }
static void unlock() { xSemaphoreGive(gLock); }

struct DecodeSession;
static DecodeSession *pullSession();
static void sessionEnd(const DecodeSession *s);

static void closeDecoderLocked() {
  if (gDec) {
    WebPAnimDecoderDelete(gDec);
    gDec = nullptr;
    sessionEnd(pullSession());
  }
  gDecNext = 0;
}

bool animInit() {
  memset((void *)&gAnim, 0, sizeof(gAnim));
  gAnim.state = TL_ANIM_EMPTY;
  gLock = xSemaphoreCreateMutex();
  // One contiguous block, taken while the heap is still unfragmented, so a
  // later allocation failure can never make a valid-sized image unreceivable.
  gWebp = (uint8_t *)heap_caps_malloc(WEBP_BUFFER_BYTES, MALLOC_CAP_8BIT);
  for (auto &c : gCache) {
    c.id = 0;
    c.index = -1;
    c.pixels = (uint8_t *)malloc(TL_FRAME_BYTES);
    if (!c.pixels) return false;
  }
  return gLock && gWebp;
}

uint8_t *animWebpBuffer() { return gWebp; }
size_t animWebpCapacity() { return WEBP_BUFFER_BYTES; }

bool animBeginBuild() {
  bool ok = false;
  lock();
  if (gAnim.state == TL_ANIM_EMPTY) {
    gAnim.state = TL_ANIM_BUILDING;
    ok = true;
  }
  unlock();
  return ok;
}

void animAbortBuild() {
  lock();
  if (gAnim.state == TL_ANIM_BUILDING) gAnim.state = TL_ANIM_EMPTY;
  unlock();
}

void animPublish(uint32_t id) {
  lock();
  gAnim.id = id;
  gAnim.readySinceMs = millis();
  gAnim.state = TL_ANIM_READY;
  unlock();
}

bool animRelease(uint32_t id) {
  bool ok = false;
  lock();
  if (gAnim.state == TL_ANIM_READY && gAnim.id == id) {
    gAnim.state = TL_ANIM_EMPTY;
    closeDecoderLocked();
    ok = true;
  }
  unlock();
  return ok;
}

bool animInvalidateReady() {
  bool dropped = false;
  lock();
  if (gAnim.state == TL_ANIM_READY) {
    gAnim.state = TL_ANIM_EMPTY;
    closeDecoderLocked();
    dropped = true;
  }
  unlock();
  return dropped;
}

bool animDiscardIfOlderThan(uint32_t ms) {
  bool dropped = false;
  lock();
  if (gAnim.state == TL_ANIM_READY && millis() - gAnim.readySinceMs > ms) {
    gAnim.state = TL_ANIM_EMPTY;
    closeDecoderLocked();
    dropped = true;
  }
  unlock();
  return dropped;
}

// ---- timing (convert.rs: durations, sampling, fit_to_dwell, repeats) ----

struct Kept {
  uint16_t sourceIndex;  // 0-based frame in the WebP
  uint16_t durationMs;
};

static uint16_t clampU16(uint32_t v, uint32_t lo, uint32_t hi) {
  return (uint16_t)(v < lo ? lo : (v > hi ? hi : v));
}

// Returns the number of kept frames written to `kept` (<= TL_MAX_FRAMES).
static uint16_t planFrames(const uint16_t *durations, uint16_t count,
                           uint32_t dwellMs, Kept *kept, uint16_t *loopsOut,
                           uint32_t *totalOut) {
  uint16_t keptCount = 0;
  if (count > TL_MAX_FRAMES) {
    // Fold skipped frames' durations into the frame kept for each group.
    uint16_t stride = (count + TL_MAX_FRAMES - 1) / TL_MAX_FRAMES;
    for (uint16_t start = 0; start < count; start += stride) {
      uint16_t end = start + stride > count ? count : start + stride;
      uint32_t sum = 0;
      for (uint16_t i = start; i < end; i++) sum += durations[i];
      // Middle frame of the group. (relay/src/convert.rs computes
      // `start + (end - 1)` here, which is not the midpoint; see README.)
      kept[keptCount].sourceIndex = (uint16_t)((start + end - 1) / 2);
      kept[keptCount].durationMs = (uint16_t)(sum > TL_MAX_FRAME_MS ? TL_MAX_FRAME_MS : sum);
      keptCount++;
    }
  } else {
    for (uint16_t i = 0; i < count; i++) {
      kept[i].sourceIndex = i;
      kept[i].durationMs = durations[i];
    }
    keptCount = count;
  }

  // fit_to_dwell: trim playback that is longer than the dwell.
  uint64_t total = 0;
  for (uint16_t i = 0; i < keptCount; i++) total += kept[i].durationMs;
  if (total == 0) {
    for (uint16_t i = 0; i < keptCount; i++) kept[i].durationMs = 100;
  } else if (total > dwellMs) {
    uint64_t elapsed = 0;
    for (uint16_t i = 0; i < keptCount; i++) {
      if (elapsed >= dwellMs) {
        kept[i].durationMs = 0;
      } else if (elapsed + kept[i].durationMs > dwellMs) {
        kept[i].durationMs = (uint16_t)(dwellMs - elapsed);
        elapsed = dwellMs;
      } else {
        elapsed += kept[i].durationMs;
      }
    }
  }

  // Drop zero-length frames.
  uint16_t out = 0;
  for (uint16_t i = 0; i < keptCount; i++) {
    if (kept[i].durationMs > 0) kept[out++] = kept[i];
  }
  keptCount = out;
  if (keptCount == 0) return 0;

  // set_sequence_repeats: whole-loop repeats; leftover folded into the last
  // frame so every loop has the same length.
  uint64_t loopMs = 0;
  for (uint16_t i = 0; i < keptCount; i++) loopMs += kept[i].durationMs;
  uint64_t loops = dwellMs / loopMs;
  if (loops < 1) loops = 1;
  if (loops > 0xFFFF) loops = 0xFFFF;
  uint64_t extra = dwellMs > loopMs * loops ? (dwellMs - loopMs * loops) / loops : 0;
  uint32_t last = kept[keptCount - 1].durationMs + (uint32_t)extra;
  kept[keptCount - 1].durationMs = (uint16_t)(last > TL_MAX_FRAME_MS ? TL_MAX_FRAME_MS : last);

  uint32_t sum = 0;
  for (uint16_t i = 0; i < keptCount; i++) sum += kept[i].durationMs;
  *loopsOut = (uint16_t)loops;
  *totalOut = sum * (uint32_t)loops;
  return keptCount;
}

// ---- pixels (convert.rs: rgba_to_rgb565_le) ----

// Pack 8-bit channels into RGB565 so that equal inputs stay neutral (port of
// relay/src/convert.rs pack_rgb565).
//
// Truncating each channel separately (`& 0xF8` / `& 0xFC`) gives green one
// more bit than red and blue, so a dark grey such as (6, 6, 6) - common after
// brightness scaling - became (0, 1, 0): a pure green pixel. Instead, round
// every channel to 5 bits and expand green back to 6 bits by replicating its
// top bit, which keeps greys grey. The panel shows red and blue at 5-bit
// precision anyway, so nothing visible is lost.
static inline uint16_t packRgb565(uint32_t red, uint32_t green, uint32_t blue) {
  auto to5 = [](uint32_t v) -> uint32_t { return ((v > 255 ? 255 : v) * 31 + 127) / 255; };
  uint32_t r5 = to5(red), g5 = to5(green), b5 = to5(blue);
  uint32_t g6 = (g5 << 1) | (g5 >> 4);
  return (uint16_t)((r5 << 11) | (g6 << 5) | b5);
}

// Area-average resize, alpha composite over black, brightness, RGB565 LE.
static void rgbaToRgb565(const uint8_t *rgba, uint32_t sw, uint32_t sh,
                         uint8_t brightness, uint8_t *out) {
  const uint32_t tw = TL_PANEL_WIDTH;
  const uint32_t th = TL_PANEL_HEIGHT;
  const uint32_t scale = ((uint32_t)brightness * 257u) / 100u;
  uint8_t *dst = out;
  for (uint32_t ty = 0; ty < th; ty++) {
    uint32_t sy0 = ty * sh / th;
    uint32_t sy1 = ((ty + 1) * sh + th - 1) / th;
    for (uint32_t tx = 0; tx < tw; tx++) {
      uint32_t sx0 = tx * sw / tw;
      uint32_t sx1 = ((tx + 1) * sw + tw - 1) / tw;
      uint32_t sr = 0, sg = 0, sb = 0, sa = 0, count = 0;
      for (uint32_t sy = sy0; sy < sy1; sy++) {
        const uint8_t *p = rgba + (sy * sw + sx0) * 4;
        for (uint32_t sx = sx0; sx < sx1; sx++, p += 4) {
          uint32_t a = p[3];
          sr += p[0] * a;
          sg += p[1] * a;
          sb += p[2] * a;
          sa += a;
          count++;
        }
      }
      uint32_t r = 0, g = 0, b = 0;
      if (sa != 0 && count != 0) {
        uint32_t div = count * 255u;
        r = ((sr / div) * scale) >> 8;
        g = ((sg / div) * scale) >> 8;
        b = ((sb / div) * scale) >> 8;
        if (r > 255) r = 255;
        if (g > 255) g = 255;
        if (b > 255) b = 255;
      }
      uint16_t c = packRgb565(r, g, b);
      *dst++ = (uint8_t)c;
      *dst++ = (uint8_t)(c >> 8);
    }
  }
}

// ---- libwebp memory accounting -------------------------------------------
// The vendored libwebp calls these for every allocation and free
// (WEBP_ALLOC_HOOKS, see lib/libwebp/README.vendored.md). libwebp only ever
// runs in one task at a time: the integrity pass while the slot is BUILDING,
// GET_FRAME decodes only while it is READY (both under gLock), so plain
// counters are enough.
static uint32_t gLibLive = 0;         // bytes libwebp holds right now
static uint32_t gSessionPeak = 0;     // highest gLibLive in this decode
static uint32_t gSessionMinFree = 0;  // lowest free heap in this decode
static uint32_t gAllocFailures = 0;   // libwebp allocations that returned NULL
static uint32_t gLastFailedSize = 0;  // size of the most recent one

extern "C" void WebPAllocHookNote(void *ptr, size_t size) {
  if (!ptr) {
    gAllocFailures++;
    gLastFailedSize = (uint32_t)size;
    return;
  }
  gLibLive += (uint32_t)heap_caps_get_allocated_size(ptr);
  if (gLibLive > gSessionPeak) gSessionPeak = gLibLive;
  if (size > gDecoderMem.largestAlloc) gDecoderMem.largestAlloc = (uint32_t)size;
  uint32_t freeNow = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_8BIT);
  if (freeNow < gSessionMinFree) gSessionMinFree = freeNow;
}

extern "C" void WebPAllocHookFree(void *ptr) {
  uint32_t n = (uint32_t)heap_caps_get_allocated_size(ptr);
  gLibLive = gLibLive > n ? gLibLive - n : 0;
}

// One decode: an integrity pass, or one SAMD51 pull (decoder open..closed).
struct DecodeSession {
  uint32_t failuresAtStart;
  uint32_t liveAtStart;
  uint32_t freeBefore;     // heap right before WebPAnimDecoderNew
  uint32_t largestBefore;  // largest free block right before WebPAnimDecoderNew
};
static DecodeSession gPull;  // the link task's current pull
static DecodeSession *pullSession() { return &gPull; }

static void sessionBegin(DecodeSession *s) {
  s->failuresAtStart = gAllocFailures;
  s->liveAtStart = gLibLive;
  s->freeBefore = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_8BIT);
  s->largestBefore = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  gSessionPeak = gLibLive;
  gSessionMinFree = s->freeBefore;
}

static uint32_t sessionPeak(const DecodeSession *s) {
  return gSessionPeak > s->liveAtStart ? gSessionPeak - s->liveAtStart : 0;
}

static void sessionEnd(const DecodeSession *s) {
  uint32_t peak = sessionPeak(s);
  gDecoderMem.lastPeak = peak;
  if (peak > gDecoderMem.maxPeak) gDecoderMem.maxPeak = peak;
  if (gDecoderMem.minFree == 0 || gSessionMinFree < gDecoderMem.minFree)
    gDecoderMem.minFree = gSessionMinFree;
}

static bool sessionOutOfMemory(const DecodeSession *s) {
  return gAllocFailures != s->failuresAtStart;
}

const char *animErrorName(AnimError err) {
  switch (err) {
    case ERR_NONE: return "ok";
    case ERR_WIFI_DOWN: return "wifi down";
    case ERR_HTTP_CONNECT: return "http connect";
    case ERR_HTTP_STATUS: return "http status";
    case ERR_BODY_TOO_LARGE: return "too large";
    case ERR_NO_MEMORY: return "no memory for body";
    case ERR_EMPTY_BODY: return "empty body";
    case ERR_WEBP_DECODE: return "corrupt webp";
    case ERR_BAD_DIMENSIONS: return "bad dimensions";
    case ERR_TOO_MANY_FRAMES: return "too many frames";
    case ERR_BODY_READ: return "body read";
    case ERR_WS_CONNECT: return "ws connect";
    case ERR_SERVER_ERROR: return "server error";
    case ERR_TOO_SLOW: return "too slow to decode";
    case ERR_DECODER_NO_MEMORY: return "decoder out of memory";
    case ERR_SOURCE_TOO_LARGE: return "source larger than 64x32";
  }
  return "?";
}

// Logs why a decode failed and returns true if it was libwebp running out of
// memory (as opposed to a corrupt bitstream). `frame` is the source frame
// GetNext failed on, or -1 if WebPAnimDecoderNew itself failed. Call before
// deleting `dec`: the demuxer belongs to it.
static bool reportDecodeFailure(const char *where, const DecodeSession *s,
                                WebPAnimDecoder *dec, int frame) {
  const uint32_t freeNow = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_8BIT);
  const uint32_t largestNow = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  char at[24];
  if (frame < 0) {
    snprintf(at, sizeof(at), "WebPAnimDecoderNew");
  } else {
    snprintf(at, sizeof(at), "source frame %d", frame);
  }
  if (sessionOutOfMemory(s)) {
    Serial.printf("[anim] %s: OUT OF MEMORY at %s: libwebp asked for %u B "
                  "(%u failed allocs). Before WebPAnimDecoderNew: free %u, largest %u; "
                  "now free %u, largest %u; libwebp held %u, peak %u\n",
                  where, at, (unsigned)gLastFailedSize,
                  (unsigned)(gAllocFailures - s->failuresAtStart),
                  (unsigned)s->freeBefore, (unsigned)s->largestBefore,
                  (unsigned)freeNow, (unsigned)largestNow,
                  (unsigned)(gLibLive - (gLibLive > s->liveAtStart ? s->liveAtStart : gLibLive)),
                  (unsigned)sessionPeak(s));
    return true;
  }
  // No allocation failed: the bitstream itself is bad. Say what the frame
  // claims to be (header parse only, allocates nothing).
  const char *format = "?";
  int headerStatus = -1;
  unsigned fragmentBytes = 0;
  if (dec && frame >= 0) {
    WebPIterator iter;
    if (WebPDemuxGetFrame(WebPAnimDecoderGetDemuxer(dec), frame + 1, &iter)) {
      WebPBitstreamFeatures features;
      headerStatus = (int)WebPGetFeatures(iter.fragment.bytes, iter.fragment.size,
                                          &features);
      if (headerStatus == VP8_STATUS_OK) {
        format = features.format == 1 ? "VP8" : features.format == 2 ? "VP8L" : "mixed";
      }
      fragmentBytes = (unsigned)iter.fragment.size;
      WebPDemuxReleaseIterator(&iter);
    }
  }
  if (frame < 0) {
    Serial.printf("[anim] %s: CORRUPT container: the demuxer rejected the RIFF/ANMF "
                  "or a frame header; no allocation failed (free %u, largest %u "
                  "before WebPAnimDecoderNew)\n",
                  where, (unsigned)s->freeBefore, (unsigned)s->largestBefore);
  } else {
    Serial.printf("[anim] %s: CORRUPT bitstream at %s (%s, %u bytes, header status %d); "
                  "no allocation failed (free %u, largest %u before WebPAnimDecoderNew)\n",
                  where, at, format, fragmentBytes, headerStatus,
                  (unsigned)s->freeBefore, (unsigned)s->largestBefore);
  }
  return false;
}

static bool newDecoder(size_t length, WebPAnimDecoder **out) {
  WebPAnimDecoderOptions options;
  if (!WebPAnimDecoderOptionsInit(&options)) return false;
  options.color_mode = MODE_RGBA;  // non-premultiplied, like the relay
  options.use_threads = 0;
  WebPData data;
  data.bytes = gWebp;
  data.size = length;
  *out = WebPAnimDecoderNew(&data, &options);
  return *out != nullptr;
}

AnimError animPrepare(size_t length, uint32_t dwellMs, uint8_t brightness) {
  if (length == 0 || length > WEBP_BUFFER_BYTES) return ERR_BODY_TOO_LARGE;

  // Header-only peek (allocates nothing) so oversized canvases are skipped
  // before the decoder allocates two full-size RGBA canvases.
  int peekW = 0, peekH = 0;
  if (!WebPGetInfo(gWebp, length, &peekW, &peekH)) return ERR_WEBP_DECODE;
  if (peekW <= 0 || peekH <= 0) return ERR_BAD_DIMENSIONS;
  if ((uint32_t)peekW > MAX_SOURCE_WIDTH || (uint32_t)peekH > MAX_SOURCE_HEIGHT) {
    Serial.printf("[anim] skip %dx%d source: only up to %ux%u is supported "
                  "(no decoder allocated)\n",
                  peekW, peekH, (unsigned)MAX_SOURCE_WIDTH, (unsigned)MAX_SOURCE_HEIGHT);
    return ERR_SOURCE_TOO_LARGE;
  }

  DecodeSession session;
  sessionBegin(&session);
  WebPAnimDecoder *decoder = nullptr;
  if (!newDecoder(length, &decoder)) {
    bool oom = reportDecodeFailure("check pass", &session, nullptr, -1);
    sessionEnd(&session);
    return oom ? ERR_DECODER_NO_MEMORY : ERR_WEBP_DECODE;
  }
  WebPAnimInfo info;
  if (!WebPAnimDecoderGetInfo(decoder, &info)) {
    WebPAnimDecoderDelete(decoder);
    sessionEnd(&session);
    return ERR_WEBP_DECODE;
  }
  const uint32_t sw = info.canvas_width;
  const uint32_t sh = info.canvas_height;
  const uint32_t count = info.frame_count;
  if (sw == 0 || sh == 0 || sw > MAX_SOURCE_WIDTH || sh > MAX_SOURCE_HEIGHT) {
    WebPAnimDecoderDelete(decoder);
    sessionEnd(&session);
    return ERR_BAD_DIMENSIONS;
  }
  if (count == 0 || count > MAX_SOURCE_FRAMES) {
    WebPAnimDecoderDelete(decoder);
    sessionEnd(&session);
    return ERR_TOO_MANY_FRAMES;
  }

  // Per-frame durations straight from the container (exact for the final
  // frame too, unlike timestamp deltas). Clamp like the relay: 10..10000 ms.
  uint16_t *durations = (uint16_t *)malloc(count * sizeof(uint16_t));
  if (!durations) {
    WebPAnimDecoderDelete(decoder);
    sessionEnd(&session);
    return ERR_NO_MEMORY;
  }
  const WebPDemuxer *demux = WebPAnimDecoderGetDemuxer(decoder);
  for (uint32_t i = 0; i < count; i++) {
    WebPIterator iter;
    uint32_t d = 100;
    if (WebPDemuxGetFrame(demux, (int)i + 1, &iter)) {
      d = (uint32_t)(iter.duration < 0 ? 0 : iter.duration);
      WebPDemuxReleaseIterator(&iter);
    }
    durations[i] = clampU16(d, 10, 10000);
  }

  Kept kept[TL_MAX_FRAMES];
  uint16_t loops = 1;
  uint32_t totalMs = 0;
  uint16_t keptCount = planFrames(durations, (uint16_t)count, dwellMs, kept,
                                  &loops, &totalMs);
  free(durations);
  if (keptCount == 0) {
    WebPAnimDecoderDelete(decoder);
    sessionEnd(&session);
    return ERR_WEBP_DECODE;
  }

  // Integrity pass: decode every frame (pixels discarded), so a corrupt or
  // truncated image is rejected here, before the SAMD51 ever sees it, and
  // measure the per-frame decode time the link will have to absorb.
  uint32_t slowestUs = 0;
  int64_t passStart = esp_timer_get_time();
  for (uint32_t i = 0; i < count; i++) {
    uint8_t *canvas = nullptr;
    int timestamp = 0;
    int64_t t0 = esp_timer_get_time();
    if (!WebPAnimDecoderHasMoreFrames(decoder) ||
        !WebPAnimDecoderGetNext(decoder, &canvas, &timestamp)) {
      bool oom = reportDecodeFailure("check pass", &session, decoder, (int)i);
      WebPAnimDecoderDelete(decoder);
      sessionEnd(&session);
      return oom ? ERR_DECODER_NO_MEMORY : ERR_WEBP_DECODE;
    }
    uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
    if (us > slowestUs) slowestUs = us;
    if ((i & 7) == 7) vTaskDelay(1);  // let the idle task and WiFi breathe
  }
  uint32_t passMs = (uint32_t)((esp_timer_get_time() - passStart) / 1000);
  WebPAnimDecoderDelete(decoder);
  sessionEnd(&session);

  // Worst single GET_FRAME: the largest run of source frames that must be
  // decoded to reach one kept frame (from frame 0 for the first request).
  uint32_t worstRun = 0;
  int32_t prev = -1;
  for (uint16_t k = 0; k < keptCount; k++) {
    uint32_t run = (uint32_t)(kept[k].sourceIndex - prev);
    if (run > worstRun) worstRun = run;
    prev = kept[k].sourceIndex;
  }
  // + 2 ms per request for conversion and decoder setup.
  uint32_t worstGetMs = (worstRun * slowestUs + 999) / 1000 + 2;
  // Whole pull: every source frame up to the last kept one, at the average
  // rate of the check pass.
  uint32_t avgUs = (uint32_t)((uint64_t)passMs * 1000u / count);
  uint32_t pullMs = (uint32_t)((uint64_t)(prev + 1) * avgUs / 1000u) + 2u * keptCount;
  if (worstGetMs > LINK_FRAME_BUDGET_MS || pullMs > LINK_PULL_BUDGET_MS) {
    Serial.printf("[anim] reject: worst GET_FRAME ~%u ms (%u frames x %u us, budget %u), "
                  "pull ~%u ms (budget %u)\n",
                  (unsigned)worstGetMs, (unsigned)worstRun, (unsigned)slowestUs,
                  (unsigned)LINK_FRAME_BUDGET_MS, (unsigned)pullMs,
                  (unsigned)LINK_PULL_BUDGET_MS);
    return ERR_TOO_SLOW;
  }

  gAnim.frameCount = keptCount;
  gAnim.loops = loops;
  gAnim.totalMs = totalMs;
  gAnim.brightness = brightness;
  gAnim.webpLength = length;
  gAnim.sourceWidth = (uint16_t)sw;
  gAnim.sourceHeight = (uint16_t)sh;
  gAnim.worstGetFrameMs = worstGetMs;
  for (uint16_t k = 0; k < keptCount; k++) {
    gAnim.durations[k] = kept[k].durationMs;
    gAnim.sourceIndex[k] = kept[k].sourceIndex;
  }
  Serial.printf("[anim] %ux%u, %u src frames -> %u kept, %u loops, %u ms; "
                "check pass %u ms, slowest frame %u us, worst GET_FRAME ~%u ms, pull ~%u ms\n",
                (unsigned)sw, (unsigned)sh, (unsigned)count, keptCount, loops,
                (unsigned)totalMs, (unsigned)passMs, (unsigned)slowestUs,
                (unsigned)worstGetMs, (unsigned)pullMs);
  Serial.printf("[anim] decoder memory: before WebPAnimDecoderNew free %u, largest %u; "
                "libwebp peak %u B, min free during decode %u\n",
                (unsigned)session.freeBefore, (unsigned)session.largestBefore,
                (unsigned)sessionPeak(&session), (unsigned)gSessionMinFree);
  return ERR_NONE;
}

uint8_t animFillInfo(TlAnimInfoResp *info) {
  uint8_t status = TL_OK;
  lock();
  if (gAnim.state != TL_ANIM_READY) {
    status = TL_ERR_NOT_READY;
  } else {
    memset(info, 0, sizeof(*info));
    info->anim_id = gAnim.id;
    info->width = TL_PANEL_WIDTH;
    info->height = TL_PANEL_HEIGHT;
    info->frame_count = gAnim.frameCount;
    info->loops = gAnim.loops;
    info->total_ms = gAnim.totalMs;
    info->brightness = gAnim.brightness;
    memcpy(info->durations_ms, gAnim.durations, sizeof(info->durations_ms));
  }
  unlock();
  return status;
}

static uint8_t renderLocked(uint32_t id, uint16_t index, uint8_t *pixels) {
  for (auto &c : gCache) {
    if (c.id == id && c.index == (int32_t)index) {
      memcpy(pixels, c.pixels, TL_FRAME_BYTES);
      return TL_OK;
    }
  }

  const uint16_t target = gAnim.sourceIndex[index];
  if (gDec && gDecNext > target) {
    WebPAnimDecoderReset(gDec);  // backwards: start over from frame 0
    gDecNext = 0;
  }
  if (!gDec) {
    // Heap is sampled here, right before WebPAnimDecoderNew, and printed
    // only if the decode fails (the link task stays quiet on success; the
    // numbers are in /status "decoder").
    sessionBegin(&gPull);
    if (!newDecoder(gAnim.webpLength, &gDec)) {
      gDec = nullptr;
      bool oom = reportDecodeFailure("GET_FRAME", &gPull, nullptr, -1);
      sessionEnd(&gPull);
      return oom ? TL_ERR_NO_MEMORY : TL_ERR_DECODE;
    }
    gDecNext = 0;
  }

  uint8_t *canvas = nullptr;
  while (gDecNext <= target) {
    int timestamp = 0;
    if (!WebPAnimDecoderHasMoreFrames(gDec) ||
        !WebPAnimDecoderGetNext(gDec, &canvas, &timestamp)) {
      bool oom = reportDecodeFailure("GET_FRAME", &gPull, gDec, (int)gDecNext);
      closeDecoderLocked();  // frees the decoder: a retry starts clean
      return oom ? TL_ERR_NO_MEMORY : TL_ERR_DECODE;
    }
    gDecNext++;
  }

  CacheEntry &c = gCache[gCacheNext];
  gCacheNext = (uint8_t)((gCacheNext + 1) % 2);
  rgbaToRgb565(canvas, gAnim.sourceWidth, gAnim.sourceHeight, gAnim.brightness,
               c.pixels);
  c.id = id;
  c.index = index;
  memcpy(pixels, c.pixels, TL_FRAME_BYTES);

  // Last frame of a forward pass: free the decoder's canvases now rather
  // than at RELEASE.
  if (index + 1u == gAnim.frameCount) closeDecoderLocked();
  return TL_OK;
}

uint8_t animRenderFrame(uint32_t id, uint16_t index, uint8_t *pixels,
                        uint16_t *durationMs) {
  uint8_t status;
  lock();
  if (gAnim.state != TL_ANIM_READY) {
    status = TL_ERR_NOT_READY;
  } else if (gAnim.id != id) {
    status = TL_ERR_STALE;
  } else if (index >= gAnim.frameCount) {
    status = TL_ERR_INDEX;
  } else {
    *durationMs = gAnim.durations[index];
    status = renderLocked(id, index, pixels);
  }
  unlock();
  return status;
}
