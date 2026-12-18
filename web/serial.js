// Small Web Serial helpers: a byte reader with timeouts (for samba.js), the
// 1200-baud "touch" that puts Adafruit SAMD boards into their bootloader,
// and waiting for a re-enumerated port.

export const ADAFRUIT_VID = 0x239a;
export const PID_BOOTLOADER = 0x00c9; // Matrix Portal M4 UF2 bootloader
export const PID_APP = 0x80c9; // Matrix Portal M4 Arduino application
export const PID_CIRCUITPY = 0x80ca; // Matrix Portal M4 CircuitPython

export const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

export function pidOf(port) {
  const i = port.getInfo();
  return i.usbVendorId === ADAFRUIT_VID ? i.usbProductId : -1;
}

export class SerialIO {
  constructor(port) {
    this.port = port;
    this.queue = new Uint8Array(0);
    this.pending = null;
  }

  async open(baudRate = 115200) {
    await this.port.open({ baudRate, bufferSize: 8192 });
    this.reader = this.port.readable.getReader();
    this.writer = this.port.writable.getWriter();
  }

  async write(data) {
    await this.writer.write(data);
  }

  async read(maxBytes, timeoutMs) {
    if (!this.queue.length) {
      if (!this.pending) this.pending = this.reader.read();
      let timer;
      const timeout = new Promise((r) => (timer = setTimeout(() => r(null), timeoutMs)));
      const res = await Promise.race([this.pending, timeout]);
      clearTimeout(timer);
      if (res === null) return new Uint8Array(0); // keep the pending read for next time
      this.pending = null;
      if (res.done || !res.value) return new Uint8Array(0);
      this.queue = res.value;
    }
    const out = this.queue.subarray(0, maxBytes);
    this.queue = this.queue.subarray(out.length);
    return out;
  }

  async close() {
    try {
      await this.reader.cancel();
    } catch {}
    try {
      this.reader.releaseLock();
    } catch {}
    try {
      this.writer.releaseLock();
    } catch {}
    try {
      await this.port.close();
    } catch {}
  }
}

// Open at 1200 baud and drop DTR: the Arduino SAMD core (and CircuitPython)
// then resets into the UF2 bootloader, like PlatformIO's upload does.
export async function touch1200(port) {
  await port.open({ baudRate: 1200 });
  try {
    await port.setSignals({ dataTerminalReady: true });
    await sleep(50);
    await port.setSignals({ dataTerminalReady: false });
    await sleep(150);
  } finally {
    try {
      await port.close();
    } catch {}
  }
}

// Wait for an already-permitted port with one of `pids` to appear.
export async function waitForPort(pids, timeoutMs) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    for (const p of await navigator.serial.getPorts()) {
      if (pids.includes(pidOf(p))) return p;
    }
    await sleep(250);
  }
  return null;
}
