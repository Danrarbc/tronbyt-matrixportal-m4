// Installing the display firmware that the ESP32 carries (0.5.0). See
// PROTOCOL.md, "Firmware updates".
#pragma once

#include <stdint.h>

#include "link_master.h"
#include "tbl_link.h"

enum FwResult : uint8_t {
  FW_OK = 0,
  FW_LINK,       // a chunk could not be fetched
  FW_BAD_IMAGE,  // size, CRC or vector table implausible
  FW_FLASH,      // erase/program/verify of the staging area failed
  FW_REFUSED,    // this board's flash is set up in a way we do not touch
};

// Fetch the image described by `info` over the link into the unused upper
// half of flash and verify it there. The running firmware is not touched.
// onProgress(percent) is called between chunks.
FwResult fwStage(LinkMaster &link, const TlFwInfoResp &info, void (*onProgress)(uint8_t));

// Copy the staged, verified image over the application and reset. Stop the
// display first. Never returns.
[[noreturn]] void fwApply(uint32_t size);
