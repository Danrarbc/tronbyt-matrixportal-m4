// Tronbyt Matrix Portal M4 web installer (prototype).
//
// 1. Display firmware (SAMD51): 1200-baud touch -> UF2 bootloader, then
//    SAM-BA over USB serial (what bossac does), verify, reset. No double-tap.
// 2. ESP32 firmware: esptool-js through the display firmware's built-in
//    bridge (an esptool SYNC frame switches it into USB <-> ESP32 mode).

import { Samba } from "./samba.js";
import { parseUf2 } from "./uf2.js";
import {
  ADAFRUIT_VID,
  PID_APP,
  PID_BOOTLOADER,
  PID_CIRCUITPY,
  SerialIO,
  pidOf,
  sleep,
  touch1200,
  waitForPort,
} from "./serial.js";

const ESPTOOL_URL = "https://unpkg.com/esptool-js@0.6.0/bundle.js";

const $ = (id) => document.getElementById(id);
const logEl = $("log");
function log(msg, cls = "") {
  const line = document.createElement("div");
  if (cls) line.className = cls;
  line.textContent = msg;
  logEl.appendChild(line);
  logEl.scrollTop = logEl.scrollHeight;
}
function progress(label, done, total) {
  $("bar").max = total || 1;
  $("bar").value = done;
  $("barlabel").textContent = label;
}

// ---- files ------------------------------------------------------------------
async function readFile(input) {
  const f = input.files && input.files[0];
  if (!f) return null;
  return { name: f.name, bytes: new Uint8Array(await f.arrayBuffer()) };
}

function espAddress(file) {
  const sel = $("espaddr").value;
  if (sel !== "auto") return parseInt(sel, 16);
  return /-app-/i.test(file.name) ? 0x10000 : 0x0;
}

// Both images start with the ESP32 image magic 0xE9: the merged image at
// 0x1000 (after the padding before the bootloader), the app image at 0.
function checkEspImage(bytes, addr) {
  if (addr === 0x0 && !(bytes.length > 0x1000 && bytes[0x1000] === 0xe9)) {
    throw new Error("this does not look like a merged image for 0x0 (no bootloader at 0x1000)");
  }
  if (addr === 0x10000 && bytes[0] !== 0xe9) {
    throw new Error("this does not look like an application image for 0x10000");
  }
  if (addr !== 0x0 && addr !== 0x10000) throw new Error("unexpected ESP32 address");
}

// ---- user port selection (needs a click: Web Serial permission) -----------
function userPick(text, filters) {
  return new Promise((resolve, reject) => {
    const box = $("pick");
    $("picktext").textContent = text;
    box.hidden = false;
    $("pickbtn").onclick = async () => {
      try {
        const port = await navigator.serial.requestPort({ filters });
        box.hidden = true;
        resolve(port);
      } catch (e) {
        box.hidden = true;
        reject(new Error("no port selected"));
      }
    };
  });
}

// ---- step 1: SAMD51 ---------------------------------------------------------
async function flashSamd(port, uf2) {
  const { base, data } = parseUf2(uf2.bytes);
  log(`display firmware: ${uf2.name}, ${data.length} bytes at 0x${base.toString(16)}`);

  let boot = port;
  if (pidOf(port) !== PID_BOOTLOADER) {
    log("asking the board to restart into its bootloader (1200-baud touch)...");
    await touch1200(port);
    boot = await waitForPort([PID_BOOTLOADER], 6000);
    if (!boot) {
      log("the bootloader port is not authorised yet (or the board ignored the touch).", "warn");
      boot = await userPick(
        "Select the board's bootloader port (\"Matrix Portal M4\", in bootloader mode). " +
          "If none is listed, double-tap the board's reset button, then click again.",
        [{ usbVendorId: ADAFRUIT_VID, usbProductId: PID_BOOTLOADER }],
      );
    }
  }

  const io = new SerialIO(boot);
  await io.open(115200);
  try {
    const sam = new Samba(io, log);
    await sam.connect();
    await sam.flash(base, data, (done, total, phase) => progress(`SAMD51 ${phase}`, done, total));
    log("display firmware written and verified; restarting the board", "ok");
    await sam.reset();
  } finally {
    await io.close();
  }
}

// ---- step 2: ESP32 ----------------------------------------------------------
async function flashEsp(port, file) {
  const addr = espAddress(file);
  checkEspImage(file.bytes, addr);
  log(`ESP32 firmware: ${file.name}, ${file.bytes.length} bytes at 0x${addr.toString(16)}`);

  let app = port;
  if (!app || pidOf(app) !== PID_APP) {
    log("waiting for the display firmware's USB port...");
    app = await waitForPort([PID_APP], 15000);
    if (!app) {
      app = await userPick("Select the board's serial port (\"Matrix Portal M4\").", [
        { usbVendorId: ADAFRUIT_VID, usbProductId: PID_APP },
      ]);
    }
    await sleep(1500); // the SAMD51 is in its self-test; the bridge listens already
  }

  log("loading esptool-js...");
  const { ESPLoader, Transport } = await import(ESPTOOL_URL);
  const terminal = {
    clean() {},
    writeLine(s) {
      log(s);
    },
    write(s) {
      if (s && s.trim()) log(s.trim());
    },
  };
  const transport = new Transport(app, false);
  try {
    const loader = new ESPLoader({ transport, baudrate: 115200, terminal });
    log("connecting to the ESP32 through the board's built-in bridge...");
    const chip = await loader.main("no_reset");
    log(`connected: ${chip}`);
    await loader.writeFlash({
      fileArray: [{ data: file.bytes, address: addr }],
      flashSize: "keep",
      flashMode: "keep",
      flashFreq: "keep",
      eraseAll: false,
      compress: true, // esptool-js 0.6.0 only implements compressed writes
      reportProgress: (_i, written, total) => progress("ESP32 write", written, total),
    });
    log("ESP32 firmware written", "ok");
  } finally {
    try {
      await transport.disconnect();
    } catch {}
  }
  log("port closed: the board leaves bridge mode and restarts by itself (at most 30 s).", "ok");
}

// ---- install ------------------------------------------------------------
async function install() {
  const btn = $("install");
  btn.disabled = true;
  logEl.textContent = "";
  try {
    if (!("serial" in navigator)) {
      throw new Error("this browser has no Web Serial: use desktop Chrome or Edge (over https or localhost)");
    }
    const doSamd = $("dosamd").checked;
    const doEsp = $("doesp").checked;
    if (!doSamd && !doEsp) throw new Error("nothing to do");
    if (doSamd && !$("samdfile").files.length) throw new Error("choose the display firmware (.uf2)");
    if (doEsp && !$("espfile").files.length) throw new Error("choose the ESP32 firmware (.bin)");

    // The port prompt comes first, while the click still counts as a user
    // gesture; the files are read and checked right after.
    const port = await navigator.serial.requestPort({ filters: [{ usbVendorId: ADAFRUIT_VID }] });
    const uf2 = doSamd ? await readFile($("samdfile")) : null;
    const esp = doEsp ? await readFile($("espfile")) : null;
    if (doSamd) parseUf2(uf2.bytes); // fail early on a bad file
    if (doEsp) checkEspImage(esp.bytes, espAddress(esp));
    const pid = pidOf(port);
    log(
      `selected: USB PID 0x${pid.toString(16).padStart(4, "0")} (${
        pid === PID_BOOTLOADER ? "bootloader" : pid === PID_APP ? "Arduino/display firmware" :
        pid === PID_CIRCUITPY ? "CircuitPython" : "other"
      })`,
    );
    if (doSamd) await flashSamd(port, uf2);
    else if (pid !== PID_APP) throw new Error("for an ESP32-only update the display firmware must be running");
    if (doEsp) await flashEsp(doSamd ? null : port, esp);
    progress("done", 1, 1);
    log("Done.", "ok");
  } catch (e) {
    log(`Error: ${e && e.message ? e.message : e}`, "err");
  } finally {
    btn.disabled = false;
  }
}

$("install").addEventListener("click", install);
if (!("serial" in navigator)) {
  log("This browser has no Web Serial. Use desktop Chrome or Edge.", "err");
}
