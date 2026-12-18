// SAM-BA client for the Adafruit UF2 bootloader (uf2-samdx1) over USB CDC,
// as used by bossac. Transport-agnostic: give it an object with
//   write(Uint8Array) -> Promise
//   read(maxBytes, timeoutMs) -> Promise<Uint8Array>  (empty on timeout)
//
// Behaviour of this bootloader (from adafruit/uf2-samdx1 src/sam_ba_monitor.c):
//  - commands are ASCII, hex numbers, ',' between address and size, '#' runs
//  - "N#" (binary mode) sends no reply in this build
//  - "V#" -> "v1.1 [Arduino:XYZ] <date> <time>\n\r\0"
//  - "S<addr>,<size>#" then exactly <size> raw bytes into RAM, no reply. The
//    header and the payload must arrive in separate USB transfers.
//  - "X<addr>#" erases from the 8 KB block containing addr to the end of
//    flash -> "X\n\r". There is NO protection of the bootloader (0..0x3FFF):
//    this client refuses any flash address below APP_START.
//  - "Y<src>,0#" sets the RAM source, "Y<dst>,<size>#" programs size bytes
//    (no erase) -> "Y\n\r" each
//  - "Z<addr>,<size>#" -> "Z%08X#\n\r", CRC-16/XMODEM over flash
//  - "W<addr>,<value>#" writes a word; AIRCR <- 0x05FA0004 resets (no reply)
// Baud rate is irrelevant to the bootloader.

import { crc16xmodem } from "./crc16.js";

export const APP_START = 0x4000;
export const FLASH_SIZE = 512 * 1024; // ATSAMD51J19
export const PAGE = 512;
export const CHUNK = 4096; // bossac's writeBufferSize / checksumBufferSize
// RAM buffer for S/Y. The bootloader's main.c notes "bossac writes at
// 0x20005000" and keeps its own data below it.
export const SRAM_BUFFER = 0x20005000;

const enc = new TextEncoder();
const hex8 = (n) => (n >>> 0).toString(16).toUpperCase().padStart(8, "0");
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

export class SambaError extends Error {}

export class Samba {
  constructor(io, log = () => {}) {
    this.io = io;
    this.log = log;
  }

  async cmd(text) {
    await this.io.write(enc.encode(text));
  }

  // Read until `pattern` (string) has arrived or the timeout passes.
  async expect(pattern, timeoutMs) {
    const want = enc.encode(pattern);
    const deadline = Date.now() + timeoutMs;
    let got = new Uint8Array(0);
    while (Date.now() < deadline) {
      const chunk = await this.io.read(64, Math.max(1, deadline - Date.now()));
      if (chunk.length) {
        const merged = new Uint8Array(got.length + chunk.length);
        merged.set(got);
        merged.set(chunk, got.length);
        got = merged;
        if (indexOf(got, want) >= 0) return got;
      }
    }
    throw new SambaError(
      `timeout waiting for ${JSON.stringify(pattern)} (got ${JSON.stringify(new TextDecoder().decode(got))})`,
    );
  }

  async drain(ms) {
    const deadline = Date.now() + ms;
    while (Date.now() < deadline) {
      const c = await this.io.read(64, Math.max(1, deadline - Date.now()));
      if (!c.length) break;
    }
  }

  // Returns the version string; throws if this is not a bootloader with the
  // X/Y/Z extensions.
  async connect() {
    await this.cmd("N#");
    await this.drain(100); // no reply expected
    await this.cmd("V#");
    const raw = await this.expect("\n\r", 1000);
    const version = new TextDecoder().decode(raw).replace(/\0/g, "").trim();
    if (!/\[Arduino:[A-Z]*X[A-Z]*\]/.test(version) || !/Y/.test(version) || !/Z/.test(version)) {
      throw new SambaError(`bootloader without the X/Y/Z commands: ${version}`);
    }
    await this.drain(20);
    this.log(`bootloader: ${version}`);
    return version;
  }

  checkRange(addr, size) {
    if (addr < APP_START || addr + size > FLASH_SIZE || addr % PAGE !== 0) {
      throw new SambaError(
        `refusing flash range 0x${hex8(addr)}+${size}: must be page-aligned inside 0x${hex8(APP_START)}..0x${hex8(FLASH_SIZE)}`,
      );
    }
  }

  async erase(addr) {
    this.checkRange(addr, 0);
    await this.cmd(`X${hex8(addr)}#`);
    await this.expect("X\n\r", 30000);
  }

  async writeRam(addr, data) {
    await this.cmd(`S${hex8(addr)},${hex8(data.length)}#`);
    await sleep(5); // header and payload in separate USB transfers
    await this.io.write(data);
  }

  async program(dst, size) {
    await this.cmd(`Y${hex8(SRAM_BUFFER)},0#`);
    await this.expect("Y\n\r", 1000);
    await this.cmd(`Y${hex8(dst)},${hex8(size)}#`);
    await this.expect("Y\n\r", 5000);
  }

  async checksum(addr, size) {
    await this.cmd(`Z${hex8(addr)},${hex8(size)}#`);
    const raw = new TextDecoder().decode(await this.expect("#\n\r", 5000));
    const m = /Z([0-9A-Fa-f]{8})#/.exec(raw);
    if (!m) throw new SambaError(`bad checksum reply ${JSON.stringify(raw)}`);
    return parseInt(m[1], 16) & 0xffff;
  }

  // Erase from `base`, write `image` in 4 KB chunks, verify each chunk's
  // CRC. progress(doneBytes, totalBytes, phase).
  async flash(base, image, progress = () => {}) {
    const size = Math.ceil(image.length / PAGE) * PAGE;
    this.checkRange(base, size);
    const padded = new Uint8Array(size).fill(0xff);
    padded.set(image);

    progress(0, size, "erase");
    await this.erase(base);
    for (let off = 0; off < size; off += CHUNK) {
      const chunk = padded.subarray(off, Math.min(off + CHUNK, size));
      await this.writeRam(SRAM_BUFFER, chunk);
      await this.program(base + off, chunk.length);
      progress(off + chunk.length, size, "write");
    }
    for (let off = 0; off < size; off += CHUNK) {
      const chunk = padded.subarray(off, Math.min(off + CHUNK, size));
      const want = crc16xmodem(chunk);
      const got = await this.checksum(base + off, chunk.length);
      if (got !== want) {
        throw new SambaError(
          `verify failed at 0x${hex8(base + off)}: flash CRC ${got.toString(16)}, expected ${want.toString(16)}`,
        );
      }
      progress(off + chunk.length, size, "verify");
    }
  }

  async reset() {
    await this.cmd("WE000ED0C,05FA0004#"); // AIRCR SYSRESETREQ, as bossac -R
  }
}

function indexOf(hay, needle) {
  outer: for (let i = 0; i + needle.length <= hay.length; i++) {
    for (let j = 0; j < needle.length; j++) if (hay[i + j] !== needle[j]) continue outer;
    return i;
  }
  return -1;
}
