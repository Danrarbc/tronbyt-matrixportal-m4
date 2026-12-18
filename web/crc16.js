// CRC-16/XMODEM (poly 0x1021, init 0, no reflection, no final XOR): the
// CRC the UF2 bootloader's "Z" command and bossac compute.
const TABLE = (() => {
  const t = new Uint16Array(256);
  for (let i = 0; i < 256; i++) {
    let c = i << 8;
    for (let k = 0; k < 8; k++) c = c & 0x8000 ? ((c << 1) ^ 0x1021) & 0xffff : (c << 1) & 0xffff;
    t[i] = c;
  }
  return t;
})();

export function crc16xmodem(data, crc = 0) {
  for (let i = 0; i < data.length; i++) {
    crc = ((crc << 8) & 0xffff) ^ TABLE[((crc >> 8) ^ data[i]) & 0xff];
  }
  return crc;
}
