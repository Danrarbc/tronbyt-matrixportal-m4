// Display firmware update from the ESP32.
//
// Flash map (512 KB, two 256 KB banks):
//   0x00000-0x03FFF  UF2 bootloader      never written (hardware-protected too)
//   0x04000-...      this application    ~50 KB
//   0x40000-0x7BFFF  staging area        written while the display keeps running
//
// 1. fwStage(): download to the staging area, read back, check the CRC.
// 2. fwApply(): a routine in RAM erases the application's first block, then
//    writes everything else, and the first page (with the start vector)
//    last. Until that page is written the bootloader sees no application
//    and stays in its USB update mode, so losing power at any point leaves a
//    board that can be installed over USB, never one that runs half an image.
//
// The bank swap command (BKSWRST) is not used: it would also swap the
// bootloader's region.

#include "fw_update.h"

#include <Arduino.h>
#include <string.h>

#define APP_START 0x4000u
#define STAGE_START 0x40000u
#define IMAGE_MAX (STAGE_START - APP_START)
#define BLOCK_BYTES 8192u
#define PAGE_BYTES 512u

static_assert(TL_FW_CHUNK_BYTES % PAGE_BYTES == 0, "chunks are whole pages");
static_assert(BLOCK_BYTES % TL_FW_CHUNK_BYTES == 0, "blocks are whole chunks");

// Runs from RAM: .data* is copied there at startup. Must not call anything
// in flash, including compiler-generated memcpy/memset.
#define RAMFUNC                                                            \
  __attribute__((section(".data.ramfunc"), noinline, long_call,            \
                 optimize("Os", "no-tree-loop-distribute-patterns")))

#define NVM_ERRORS                                                            \
  (NVMCTRL_INTFLAG_ADDRE | NVMCTRL_INTFLAG_PROGE | NVMCTRL_INTFLAG_LOCKE |    \
   NVMCTRL_INTFLAG_ECCSE | NVMCTRL_INTFLAG_ECCDE | NVMCTRL_INTFLAG_NVME)

// Always inlined, so they end up inside the RAM routine.
__attribute__((always_inline)) static inline void nvmWait() {
  while (!NVMCTRL->STATUS.bit.READY) {}
}

__attribute__((always_inline)) static inline void nvmCommand(uint32_t addr, uint16_t cmd) {
  nvmWait();
  NVMCTRL->ADDR.reg = addr;
  NVMCTRL->CTRLB.reg = NVMCTRL_CTRLB_CMDEX_KEY | cmd;
  nvmWait();
}

__attribute__((always_inline)) static inline void nvmWritePage(uint32_t addr, const uint32_t *src) {
  nvmWait();
  NVMCTRL->CTRLB.reg = NVMCTRL_CTRLB_CMDEX_KEY | NVMCTRL_CTRLB_CMD_PBC;
  nvmWait();
  volatile uint32_t *dst = (volatile uint32_t *)addr;
  for (uint32_t i = 0; i < PAGE_BYTES / 4; i++) dst[i] = src[i];
  __DSB();
  nvmCommand(addr, NVMCTRL_CTRLB_CMD_WP);
}

RAMFUNC static void applyFromRam(uint32_t size) {
  const uint32_t pages = (size + PAGE_BYTES - 1) / PAGE_BYTES;
  const uint32_t blocks = (size + BLOCK_BYTES - 1) / BLOCK_BYTES;
  for (uint32_t attempt = 0; attempt < 3; attempt++) {
    // Block 0 first: from here on the bootloader sees no application.
    for (uint32_t b = 0; b < blocks; b++) {
      nvmCommand(APP_START + b * BLOCK_BYTES, NVMCTRL_CTRLB_CMD_EB);
      if (!WDT->SYNCBUSY.bit.CLEAR) WDT->CLEAR.reg = WDT_CLEAR_CLEAR_KEY;
    }
    // Last page first, page 0 (start vector) last.
    for (uint32_t p = pages; p-- > 0;) {
      if (p == 0) {
        // Only if all the rest is right.
        bool ok = true;
        for (uint32_t a = PAGE_BYTES; a < pages * PAGE_BYTES; a += 4) {
          if (*(volatile uint32_t *)(APP_START + a) != *(volatile uint32_t *)(STAGE_START + a)) {
            ok = false;
            break;
          }
        }
        if (!ok) break;
      }
      nvmWritePage(APP_START + p * PAGE_BYTES, (const uint32_t *)(STAGE_START + p * PAGE_BYTES));
      if (!WDT->SYNCBUSY.bit.CLEAR) WDT->CLEAR.reg = WDT_CLEAR_CLEAR_KEY;
    }
    bool ok = true;
    for (uint32_t a = 0; a < PAGE_BYTES; a += 4) {
      if (*(volatile uint32_t *)(APP_START + a) != *(volatile uint32_t *)(STAGE_START + a)) ok = false;
    }
    if (ok) break;
    // Do not leave a start vector in front of a bad image.
    nvmCommand(APP_START, NVMCTRL_CTRLB_CMD_EB);
  }
  __DSB();
  SCB->AIRCR = (0x5FAu << SCB_AIRCR_VECTKEY_Pos) | SCB_AIRCR_SYSRESETREQ_Msk;
  __DSB();
  for (;;) {}
}

// Manual page writes, and no stale lines while flash changes underneath.
static uint16_t nvmPrepare() {
  nvmWait();
  const uint16_t saved = NVMCTRL->CTRLA.reg;
  NVMCTRL->CTRLA.reg = (saved & ~NVMCTRL_CTRLA_WMODE_Msk) | NVMCTRL_CTRLA_WMODE_MAN |
                       NVMCTRL_CTRLA_CACHEDIS0 | NVMCTRL_CTRLA_CACHEDIS1;
  NVMCTRL->INTFLAG.reg = NVM_ERRORS;
  return saved;
}

static void cpuCacheOff() {
  CMCC->CTRL.reg = 0;
  while (CMCC->SR.bit.CSTS) {}
  CMCC->MAINT0.reg = CMCC_MAINT0_INVALL;
}

static void cpuCacheOn() { CMCC->CTRL.reg = CMCC_CTRL_CEN; }

static bool vectorsPlausible(uint32_t base, uint32_t size) {
  const uint32_t sp = ((const uint32_t *)base)[0];
  const uint32_t pc = ((const uint32_t *)base)[1];
  return sp > 0x20000000u && sp <= 0x20030000u && (sp & 3u) == 0 && (pc & 1u) == 1u &&
         pc > APP_START && pc < APP_START + size;
}

static FwResult stageAll(LinkMaster &link, const TlFwInfoResp &info, void (*onProgress)(uint8_t)) {
  // Aligned copy of a chunk, so pages can be programmed word by word.
  static TlFwReadResp chunk;
  static uint32_t page[PAGE_BYTES / 4];
  for (uint32_t off = 0; off < info.size; off += TL_FW_CHUNK_BYTES) {
    TlFwReadReq req = {off};
    uint16_t len = 0;
    const uint32_t want =
        info.size - off < TL_FW_CHUNK_BYTES ? info.size - off : TL_FW_CHUNK_BYTES;
    if (link.command(TL_FW_READ, &req, sizeof(req), &chunk, sizeof(chunk), &len) != LINK_OK ||
        len != sizeof(chunk) || chunk.offset != off || chunk.len != want) {
      return FW_LINK;
    }
    if (off % BLOCK_BYTES == 0) nvmCommand(STAGE_START + off, NVMCTRL_CTRLB_CMD_EB);
    for (uint32_t p = 0; p < TL_FW_CHUNK_BYTES; p += PAGE_BYTES) {
      memcpy(page, chunk.data + p, PAGE_BYTES);
      nvmWritePage(STAGE_START + off + p, page);
    }
    if (NVMCTRL->INTFLAG.reg & NVM_ERRORS) return FW_FLASH;
    linkIdleHook();
    onProgress((uint8_t)((off + want) * 100u / info.size));
  }
  return FW_OK;
}

FwResult fwStage(LinkMaster &link, const TlFwInfoResp &info, void (*onProgress)(uint8_t)) {
  if (info.size < 1024 || info.size > IMAGE_MAX) return FW_BAD_IMAGE;
  // SmartEEPROM would live at the end of the staging bank; not used on this
  // board, but never overwrite it.
  if (NVMCTRL->SEESTAT.bit.SBLK != 0) return FW_REFUSED;

  const uint16_t saved = nvmPrepare();
  FwResult r = stageAll(link, info, onProgress);
  cpuCacheOff();
  if (r == FW_OK) {
    if (tl_crc32((const uint8_t *)STAGE_START, info.size) != info.crc32) r = FW_FLASH;
    else if (!vectorsPlausible(STAGE_START, info.size)) r = FW_BAD_IMAGE;
  }
  cpuCacheOn();
  nvmWait();
  NVMCTRL->CTRLA.reg = saved;
  return r;
}

void fwApply(uint32_t size) {
  __disable_irq();
  nvmPrepare();
  cpuCacheOff();
  applyFromRam(size);
  for (;;) {}
}
