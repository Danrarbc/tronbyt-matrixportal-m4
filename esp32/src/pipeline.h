// Shared by both transports (main.cpp /next polling, ws_client.cpp).
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "anim.h"

// Slot is BUILDING (caller called animBeginBuild()) and animWebpBuffer()
// holds `length` bytes: validate + plan, then publish READY(new id), or
// abort the build on failure. Updates the counters and the last error
// reported to the SAMD51. Returns ERR_NONE and the new id on success.
AnimError buildAndPublish(size_t length, uint32_t dwellMs, uint8_t brightness,
                          uint32_t *idOut);

// Count a failure that never reached the decoder (fetch/transport errors).
void noteFetchFailure(AnimError err);

void logHeap(const char *where);
