// Memory ownership accounting and the WiFi RX buffer cap (see memwatch.h).
//
// The prebuilt SDK has heap task tracking and heap hooks disabled, so the
// two subsystems that can grow by tens of KB are measured at their own
// allocation entry points instead:
//  - the WiFi driver allocates through the g_wifi_osi_funcs table; its
//    malloc/free entries are replaced before esp_wifi_init() runs
//    (-Wl,--wrap=esp_wifi_init, platformio.ini);
//  - lwIP allocates through mem_malloc()/mem_calloc()/mem_free(), wrapped
//    the same way.
// The wrapped esp_wifi_init() also lowers the number of dynamic RX buffers:
// Arduino's WiFi library passes the SDK's 32 and offers no setting for it.

#include "memwatch.h"

#include <esp_heap_caps.h>
#include <esp_private/wifi_os_adapter.h>
#include <esp_wifi.h>

#include "config.h"

MemWatch gMem;

static inline void raisePeak(volatile int32_t *peak, int32_t value) {
  if (value > *peak) *peak = value;  // a lost race only loses one sample
}

static void wifiAdd(void *p) {
  if (!p) return;
  const int32_t n = (int32_t)heap_caps_get_allocated_size(p);
  if (n < (int32_t)MEMWATCH_WIFI_MIN_BYTES) return;
  raisePeak(&gMem.wifiPeakBytes, __atomic_add_fetch(&gMem.wifiBytes, n, __ATOMIC_RELAXED));
  __atomic_add_fetch(&gMem.wifiBlocks, 1, __ATOMIC_RELAXED);
}

static void wifiSub(void *p) {
  if (!p) return;
  const int32_t n = (int32_t)heap_caps_get_allocated_size(p);
  if (n < (int32_t)MEMWATCH_WIFI_MIN_BYTES) return;
  __atomic_sub_fetch(&gMem.wifiBytes, n, __ATOMIC_RELAXED);
  __atomic_sub_fetch(&gMem.wifiBlocks, 1, __ATOMIC_RELAXED);
}

static wifi_osi_funcs_t gReal;  // the SDK's own functions

#define ALLOC1(name) \
  static void *name(size_t n) { void *p = gReal._##name(n); wifiAdd(p); return p; }
#define ALLOC2(name) \
  static void *name(size_t c, size_t n) { void *p = gReal._##name(c, n); wifiAdd(p); return p; }
// A failed realloc leaves the old block alive.
#define REALLOC(name)                          \
  static void *name(void *old, size_t n) {     \
    wifiSub(old);                              \
    void *p = gReal._##name(old, n);           \
    wifiAdd(p ? p : (n ? old : nullptr));      \
    return p;                                  \
  }
ALLOC1(malloc_internal)
ALLOC1(zalloc_internal)
ALLOC1(wifi_malloc)
ALLOC1(wifi_zalloc)
ALLOC2(calloc_internal)
ALLOC2(wifi_calloc)
REALLOC(realloc_internal)
REALLOC(wifi_realloc)
static void *osiMalloc(size_t n) { void *p = gReal._malloc(n); wifiAdd(p); return p; }
static void osiFree(void *p) { wifiSub(p); gReal._free(p); }

extern "C" esp_err_t __real_esp_wifi_init(const wifi_init_config_t *config);
extern "C" esp_err_t __wrap_esp_wifi_init(const wifi_init_config_t *config) {
  wifi_init_config_t cfg = *config;
  if (cfg.osi_funcs && gReal._malloc == nullptr) {
    gReal = *cfg.osi_funcs;
    wifi_osi_funcs_t *f = cfg.osi_funcs;
    f->_malloc = osiMalloc;
    f->_free = osiFree;
    f->_malloc_internal = malloc_internal;
    f->_zalloc_internal = zalloc_internal;
    f->_calloc_internal = calloc_internal;
    f->_realloc_internal = realloc_internal;
    f->_wifi_malloc = wifi_malloc;
    f->_wifi_zalloc = wifi_zalloc;
    f->_wifi_calloc = wifi_calloc;
    f->_wifi_realloc = wifi_realloc;
  }
  if (cfg.dynamic_rx_buf_num == 0 || cfg.dynamic_rx_buf_num > WIFI_DYNAMIC_RX_BUFFERS) {
    cfg.dynamic_rx_buf_num = WIFI_DYNAMIC_RX_BUFFERS;
  }
  gMem.rxBufferLimit = cfg.dynamic_rx_buf_num;
  return __real_esp_wifi_init(&cfg);
}

static void *lwipAdd(void *p) {
  if (p) {
    const int32_t n = (int32_t)heap_caps_get_allocated_size(p);
    raisePeak(&gMem.lwipPeakBytes, __atomic_add_fetch(&gMem.lwipBytes, n, __ATOMIC_RELAXED));
  }
  return p;
}

extern "C" {
void *__real_mem_malloc(size_t size);
void *__real_mem_calloc(size_t count, size_t size);
void __real_mem_free(void *p);

void *__wrap_mem_malloc(size_t size) { return lwipAdd(__real_mem_malloc(size)); }
void *__wrap_mem_calloc(size_t count, size_t size) { return lwipAdd(__real_mem_calloc(count, size)); }
void __wrap_mem_free(void *p) {
  if (p) {
    __atomic_sub_fetch(&gMem.lwipBytes, (int32_t)heap_caps_get_allocated_size(p), __ATOMIC_RELAXED);
  }
  __real_mem_free(p);
}
}

void memwatchDecoderLow(uint32_t freeHeap, uint32_t decoderBytes) {
  if (gMem.lowFree != 0 && freeHeap >= gMem.lowFree) return;
  gMem.lowFree = freeHeap;
  gMem.lowDecoder = decoderBytes;
  gMem.lowWifi = gMem.wifiBytes;
  gMem.lowLwip = gMem.lwipBytes;
}
