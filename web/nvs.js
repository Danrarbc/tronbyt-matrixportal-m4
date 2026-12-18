// ESP-IDF NVS partition image (format version 2), as written by
// nvs_partition_gen.py, for the firmware's settings namespace.
//
// Layout of one 4096-byte page:
//   0..31   header: state u32 (0xFFFFFFFE active), sequence u32, version u8
//           (0xFE = v2), 19 x 0xFF, crc32 over bytes 4..27
//   32..63  entry state bitmap, 2 bits per entry (0b10 = written)
//   64..    126 entries of 32 bytes:
//           ns u8, type u8, span u8, chunk u8 (0xFF), crc32 over the entry
//           without bytes 4..7, key[16] (NUL-padded), data[8]
// A string (type 0x21) is one header entry with data = size u16 (incl. the
// terminating NUL), 0xFFFF, crc32 of the bytes; the bytes follow in
// span-1 entries, the rest of the last one left 0xFF. The namespace is a
// u8 entry (type 0x01) in namespace 0 whose value is its index (1).
// Every crc32 is zlib.crc32(data, 0xFFFFFFFF), i.e. CRC-32 started from a
// register of 0. The generator leaves the remaining pages erased (0xFF);
// the last one is the reserved page NVS needs for garbage collection.

export const NVS_NAMESPACE = "tbm4"; // esp32/src/settings.cpp NVS_NAMESPACE
export const SETTING_KEYS = ["ssid", "pass", "url", "dev", "key"]; // same order as settingsSave()
// Limits from esp32/src/settings.h (bytes, without the NUL).
export const SETTING_MAX = { ssid: 32, pass: 64, url: 128, dev: 64, key: 128 };

const PAGE = 4096;
const ENTRIES = 126;
const TYPE_U8 = 0x01;
const TYPE_SZ = 0x21;

const CRC_TABLE = (() => {
  const t = new Uint32Array(256);
  for (let n = 0; n < 256; n++) {
    let c = n;
    for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    t[n] = c >>> 0;
  }
  return t;
})();

// zlib.crc32(data, 0xFFFFFFFF)
export function nvsCrc32(data) {
  let c = 0; // ~0xFFFFFFFF
  for (let i = 0; i < data.length; i++) c = CRC_TABLE[(c ^ data[i]) & 0xff] ^ (c >>> 8);
  return ~c >>> 0;
}

function putU32(buf, off, v) {
  new DataView(buf.buffer, buf.byteOffset).setUint32(off, v >>> 0, true);
}

function entryCrc(entry) {
  const d = new Uint8Array(28);
  d.set(entry.subarray(0, 4), 0);
  d.set(entry.subarray(8, 32), 4);
  return nvsCrc32(d);
}

class Page {
  constructor(seq) {
    this.buf = new Uint8Array(PAGE).fill(0xff);
    this.n = 0;
    putU32(this.buf, 0, 0xfffffffe);
    putU32(this.buf, 4, seq);
    this.buf[8] = 0xfe;
    putU32(this.buf, 28, nvsCrc32(this.buf.subarray(4, 28)));
  }

  add(bytes, count) {
    if (this.n + count > ENTRIES) throw new Error("NVS page full");
    this.buf.set(bytes, 64 + 32 * this.n);
    for (let i = 0; i < count; i++) {
      const bit = (this.n + i) * 2;
      this.buf[32 + (bit >> 3)] &= ~(1 << (bit & 7));
    }
    this.n += count;
  }
}

function header(ns, type, span, key) {
  const e = new Uint8Array(32).fill(0xff);
  e[0] = ns;
  e[1] = type;
  e[2] = span;
  e[3] = 0xff;
  const k = new TextEncoder().encode(key);
  if (k.length > 15) throw new Error(`NVS key too long: ${key}`);
  e.fill(0, 8, 24);
  e.set(k, 8);
  return e;
}

// settings: object with any of ssid/pass/url/dev/key (strings). Only the
// keys present are written, in SETTING_KEYS order. Returns the whole
// partition image (`size` bytes, multiple of 4096, >= 0x3000).
export function buildSettingsNvs(settings, size = 0x5000) {
  if (size % PAGE || size < 3 * PAGE) throw new Error("bad NVS partition size");
  const page = new Page(0);

  const ns = header(0, TYPE_U8, 1, NVS_NAMESPACE);
  ns[24] = 1; // first namespace gets index 1
  putU32(ns, 4, entryCrc(ns));
  page.add(ns, 1);

  const enc = new TextEncoder();
  for (const key of SETTING_KEYS) {
    if (!(key in settings) || settings[key] === undefined || settings[key] === null) continue;
    const value = enc.encode(String(settings[key]));
    if (value.length > SETTING_MAX[key]) throw new Error(`${key} is longer than ${SETTING_MAX[key]} bytes`);
    const data = new Uint8Array(value.length + 1); // + NUL
    data.set(value);
    const dataEntries = Math.ceil(data.length / 32);
    const e = header(1, TYPE_SZ, dataEntries + 1, key);
    e[24] = data.length & 0xff;
    e[25] = data.length >> 8;
    putU32(e, 28, nvsCrc32(data));
    putU32(e, 4, entryCrc(e));
    const block = new Uint8Array(32 * (dataEntries + 1)).fill(0xff);
    block.set(e, 0);
    block.set(data, 32);
    page.add(block, dataEntries + 1);
  }

  const image = new Uint8Array(size).fill(0xff);
  image.set(page.buf, 0);
  return image;
}

// Find a partition in an ESP32 partition table (0xAA50 entries of 32 bytes),
// e.g. at offset 0x8000 of a merged image. -> { offset, size } or null.
export function findPartition(table, name) {
  const dv = new DataView(table.buffer, table.byteOffset, table.byteLength);
  for (let off = 0; off + 32 <= table.length; off += 32) {
    if (table[off] !== 0xaa || table[off + 1] !== 0x50) break;
    let label = "";
    for (let i = 12; i < 28 && table[off + i]; i++) label += String.fromCharCode(table[off + i]);
    if (label === name) return { offset: dv.getUint32(off + 4, true), size: dv.getUint32(off + 8, true) };
  }
  return null;
}
