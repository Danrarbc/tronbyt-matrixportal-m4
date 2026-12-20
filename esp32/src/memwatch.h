// Who holds the heap: live bytes of the WiFi driver's large buffers and of
// lwIP, so an out-of-memory snapshot can name the owner (0.5.0).
#pragma once

#include <stddef.h>
#include <stdint.h>

struct MemWatch {
  // WiFi driver allocations of at least MEMWATCH_WIFI_MIN_BYTES: packet
  // buffers. Smaller ones are ignored, because a few of those are freed
  // outside the driver and would make the figure drift.
  volatile int32_t wifiBytes;
  volatile int32_t wifiBlocks;
  volatile int32_t wifiPeakBytes;
  // Everything lwIP allocates (pbufs, segments, netconns).
  volatile int32_t lwipBytes;
  volatile int32_t lwipPeakBytes;
  // Lowest free heap seen during a decode, and who held what then.
  volatile uint32_t lowFree;  // 0 = no decode yet
  volatile uint32_t lowDecoder;
  volatile int32_t lowWifi;
  volatile int32_t lowLwip;
  int rxBufferLimit;          // dynamic RX buffers given to esp_wifi_init()
};
extern MemWatch gMem;

#define MEMWATCH_WIFI_MIN_BYTES 512u

// Called by the decoder's allocation hook with the current free heap.
void memwatchDecoderLow(uint32_t freeHeap, uint32_t decoderBytes);
