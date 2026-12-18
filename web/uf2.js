// Turn a SAMD51 UF2 (as written by uf2conv.py / build_release.py) back into
// one contiguous binary. Accepts only family 0x55114460 blocks that form a
// single run starting at or above the application start (0x4000).

export const SAMD51_FAMILY = 0x55114460;

export class Uf2Error extends Error {}

export function parseUf2(bytes, minAddr = 0x4000) {
  if (bytes.length === 0 || bytes.length % 512 !== 0) throw new Uf2Error("not a UF2 file (size)");
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const blocks = [];
  for (let off = 0; off < bytes.length; off += 512) {
    const m0 = view.getUint32(off, true);
    const m1 = view.getUint32(off + 4, true);
    const end = view.getUint32(off + 508, true);
    if (m0 !== 0x0a324655 || m1 !== 0x9e5d5157 || end !== 0x0ab16f30) {
      throw new Uf2Error(`not a UF2 file (bad magic in block ${off / 512})`);
    }
    const flags = view.getUint32(off + 8, true);
    if (flags & 0x1) continue; // "not main flash"
    const addr = view.getUint32(off + 12, true);
    const size = view.getUint32(off + 16, true);
    const family = view.getUint32(off + 28, true);
    if (!(flags & 0x2000) || family !== SAMD51_FAMILY) {
      throw new Uf2Error("UF2 is not for the SAMD51 (family 0x55114460)");
    }
    if (size === 0 || size > 476) throw new Uf2Error("bad UF2 block size");
    blocks.push({ addr, data: bytes.subarray(off + 32, off + 32 + size) });
  }
  if (!blocks.length) throw new Uf2Error("UF2 has no flash blocks");
  blocks.sort((a, b) => a.addr - b.addr);
  const base = blocks[0].addr;
  if (base < minAddr) {
    throw new Uf2Error(`UF2 starts at 0x${base.toString(16)}, below 0x${minAddr.toString(16)} (would overwrite the bootloader)`);
  }
  let expect = base;
  for (const b of blocks) {
    if (b.addr !== expect) throw new Uf2Error(`UF2 is not contiguous at 0x${b.addr.toString(16)}`);
    expect += b.data.length;
  }
  const out = new Uint8Array(expect - base);
  for (const b of blocks) out.set(b.data, b.addr - base);
  return { base, data: out };
}
