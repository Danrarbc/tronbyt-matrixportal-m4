// Tronbyt Matrix Portal M4 web installer.
//
// 1. Display firmware (SAMD51): 1200-baud touch -> UF2 bootloader, then
//    SAM-BA over USB serial (what bossac does), verify, reset. No double-tap.
// 2. ESP32 firmware: esptool-js (vendored) through the display firmware's
//    built-in bridge (an esptool SYNC frame switches it into bridge mode).
// 3. Optional settings: an NVS partition image (nvs.js) written with the
//    ESP32 firmware, so the setup portal is only a fallback.
//
// Firmware comes from ./firmware/manifest.json (GitHub Pages deploy, see
// .github/workflows/pages.yml) and is SHA-256 checked here before anything
// is written; "Use local files" replaces it for testing.
//
// Privacy: the only thing read from the page address is the device URL in
// the fragment (#url=...), which browsers never send to the server. WiFi
// name/password and the API key are typed here, kept in memory only, never
// logged or stored.

import { Samba } from "./samba.js";
import { parseUf2 } from "./uf2.js";
import { buildEspFiles, modeSteps } from "./plan.js";
import { parseTronbytUrl, validApiKey, validDeviceId, validWifiPassword } from "./tronbyt-url.js";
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
import { ESPLoader, Transport } from "./vendor/esptool-js-0.6.0/bundle.js";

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
const hex = (n) => "0x" + n.toString(16);

async function sha256Hex(bytes) {
  const d = new Uint8Array(await crypto.subtle.digest("SHA-256", bytes));
  return [...d].map((b) => b.toString(16).padStart(2, "0")).join("");
}

// ---- device URL from the fragment -----------------------------------------
function readHandOff() {
  const params = new URLSearchParams(location.hash.slice(1));
  const ignored = [...params.keys()].filter((k) => k !== "url");
  if (ignored.length) {
    log(`ignored in the page link: ${ignored.join(", ")} (only #url= is accepted)`, "warn");
  }
  const url = params.get("url");
  if (url) {
    $("tburl").value = url;
    updateParsed();
    log("device URL taken from the page link; check the server and device ID below.");
  }
}

function updateParsed() {
  const v = $("tburl").value.trim();
  $("tberr").textContent = "";
  if (!v) return;
  try {
    const { base, device } = parseTronbytUrl(v);
    $("tbbase").value = base;
    if (device) $("tbdev").value = device;
  } catch (e) {
    $("tberr").textContent = e.message;
  }
}

// Collect the settings to write. Returns null when nothing is filled in.
// Throws with a user-facing message on invalid input.
function collectSettings() {
  const s = {};
  const ssid = $("ssid").value;
  const pass = $("pass").value;
  const open = $("open").checked;
  if (ssid) {
    if (new TextEncoder().encode(ssid).length > 32) throw new Error("the WiFi name is longer than 32 bytes");
    s.ssid = ssid;
    if (open) s.pass = "";
    else if (!pass) throw new Error('enter the WiFi password, or tick "This network has no password"');
    else if (!validWifiPassword(pass)) throw new Error("a WiFi password has 8 to 63 characters (or 64 hex digits)");
    else s.pass = pass;
  } else if (pass || open) {
    throw new Error("a WiFi password needs the WiFi name too");
  }

  // The URL field fills the two fields below as it is typed; what counts is
  // what those show now (the user may have corrected them).
  if ($("tburl").value.trim() && $("tberr").textContent) {
    throw new Error(`device URL: ${$("tberr").textContent}`);
  }
  const base = $("tbbase").value.trim();
  const dev = $("tbdev").value.trim();
  if (base || dev) {
    let parsedBase;
    try {
      parsedBase = parseTronbytUrl(base).base; // normalise and check like the portal
    } catch (e) {
      throw new Error(`server base URL: ${e.message}`);
    }
    if (!base) throw new Error("the server base URL is missing");
    if (!validDeviceId(dev)) throw new Error("the device ID may contain only letters, digits, '-', '_' and '.'");
    s.url = parsedBase;
    s.dev = dev;
  }

  const key = $("apikey").value.trim();
  if (key) {
    if (!validApiKey(key)) throw new Error("the API key must be at most 128 printable characters without spaces");
    s.key = key;
  }
  return Object.keys(s).length ? s : null;
}

function describeSettings(s) {
  if (!s) return "none (the setup portal will ask on first boot)";
  const parts = [];
  if ("ssid" in s) parts.push(`WiFi set${s.pass ? " with password" : " (open network)"}`);
  if (s.url) parts.push(`server ${s.url}, device ${s.dev}`);
  if (s.key) parts.push("API key set");
  return parts.join("; ");
}

function clearSecrets() {
  $("pass").value = "";
  $("apikey").value = "";
}

// ---- firmware sources --------------------------------------------------------
let manifest = null;

async function loadManifest() {
  try {
    const res = await fetch("./firmware/manifest.json", { cache: "no-store" });
    if (!res.ok) throw new Error(String(res.status));
    manifest = await res.json();
    $("version").textContent = `Firmware ${manifest.version} (release ${manifest.tag})`;
  } catch {
    manifest = null;
    $("version").textContent = "No built-in firmware on this page: use local files.";
    $("uselocal").checked = true;
    $("uselocal").disabled = true;
  }
  toggleLocal();
}

function toggleLocal() {
  $("localfiles").hidden = !$("uselocal").checked;
}

async function builtIn(kind) {
  const f = manifest && manifest.files && manifest.files[kind];
  if (!f) throw new Error(`this page has no built-in ${kind} image`);
  log(`downloading ${f.name}...`);
  const res = await fetch(`./firmware/${encodeURIComponent(f.name)}`, { cache: "no-store" });
  if (!res.ok) throw new Error(`download of ${f.name} failed (${res.status})`);
  const bytes = new Uint8Array(await res.arrayBuffer());
  const sum = await sha256Hex(bytes);
  if (sum !== f.sha256) throw new Error(`${f.name}: SHA-256 mismatch (got ${sum}, expected ${f.sha256})`);
  log(`${f.name}: ${bytes.length} bytes, SHA-256 ok`);
  return { name: f.name, bytes };
}

async function localFile(input, what) {
  const f = input.files && input.files[0];
  if (!f) throw new Error(`choose the ${what} file`);
  const bytes = new Uint8Array(await f.arrayBuffer());
  log(`${f.name}: ${bytes.length} bytes, SHA-256 ${await sha256Hex(bytes)} (local file, not checked)`);
  return { name: f.name, bytes };
}

// Both ESP32 images start with the image magic 0xE9: the merged image at
// 0x1000 (after the padding before the bootloader), the app image at 0.
function checkEspImage(bytes, addr) {
  if (addr === 0x0 && !(bytes.length > 0x1000 && bytes[0x1000] === 0xe9)) {
    throw new Error("this does not look like a merged ESP32 image for 0x0");
  }
  if (addr === 0x10000 && bytes[0] !== 0xe9) throw new Error("this does not look like an ESP32 application image");
}

// ---- user port selection (needs a click: Web Serial permission) -------------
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
      } catch {
        box.hidden = true;
        reject(new Error("no port selected"));
      }
    };
  });
}

// ---- SAMD51 ------------------------------------------------------------------
async function flashSamd(port, uf2) {
  const { base, data } = parseUf2(uf2.bytes);
  log(`display firmware: ${data.length} bytes at ${hex(base)}`);
  let boot = port;
  if (pidOf(port) !== PID_BOOTLOADER) {
    log("asking the board to restart into its bootloader (1200-baud touch)...");
    await touch1200(port);
    boot = await waitForPort([PID_BOOTLOADER], 6000);
    if (!boot) {
      log("the bootloader port is not authorised yet (or the board ignored the touch).", "warn");
      boot = await userPick(
        'Select the board\'s bootloader port ("Matrix Portal M4" in bootloader mode). ' +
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
    await sam.flash(base, data, (done, total, phase) => progress(`display firmware: ${phase}`, done, total));
    log("display firmware written and verified; restarting the board", "ok");
    await sam.reset();
  } finally {
    await io.close();
  }
}

// ---- ESP32 -------------------------------------------------------------------
async function flashEsp(port, fileArray) {
  let app = port;
  if (!app || pidOf(app) !== PID_APP) {
    log("waiting for the display firmware's USB port...");
    app = await waitForPort([PID_APP], 15000);
    if (!app) {
      app = await userPick('Select the board\'s serial port ("Matrix Portal M4").', [
        { usbVendorId: ADAFRUIT_VID, usbProductId: PID_APP },
      ]);
    }
    await sleep(1500); // the SAMD51 is in its self-test; the bridge listens already
  }
  const terminal = {
    clean() {},
    writeLine: (s) => log(s),
    write: (s) => s && s.trim() && log(s.trim()),
  };
  const transport = new Transport(app, false);
  try {
    const loader = new ESPLoader({ transport, baudrate: 115200, terminal });
    log("connecting to the ESP32 through the board's built-in bridge...");
    log(`connected: ${await loader.main("no_reset")}`);
    await loader.writeFlash({
      fileArray,
      flashSize: "keep",
      flashMode: "keep",
      flashFreq: "keep",
      eraseAll: false,
      compress: true, // esptool-js 0.6.0 only implements compressed writes
      reportProgress: (i, written, total) => progress(`ESP32 image ${i + 1}/${fileArray.length}`, written, total),
    });
    log("ESP32 written", "ok");
  } finally {
    try {
      await transport.disconnect();
    } catch {}
  }
  log("port closed: the board leaves bridge mode and restarts by itself (at most 30 s).", "ok");
}

// ---- install ------------------------------------------------------------------
async function install() {
  const btn = $("install");
  btn.disabled = true;
  logEl.textContent = "";
  try {
    if (!("serial" in navigator)) {
      throw new Error("this browser has no Web Serial: use desktop Chrome or Edge (over https or localhost)");
    }
    const mode = $("mode").value;
    const steps = modeSteps(mode);
    const local = $("uselocal").checked;
    const replace = $("replace").checked;
    const settings = collectSettings(); // synchronous: keeps the click's user activation
    if (steps.espApp && !replace && settings) {
      log("settings are filled in but not written: tick \"Replace the saved settings\" to write them", "warn");
    }

    // The port prompt first, while the click still counts as a user gesture.
    const port = await navigator.serial.requestPort({ filters: [{ usbVendorId: ADAFRUIT_VID }] });
    const pid = pidOf(port);
    log(`selected: USB PID 0x${pid.toString(16).padStart(4, "0")} (${
      pid === PID_BOOTLOADER ? "bootloader" : pid === PID_APP ? "display firmware / Arduino" :
      pid === PID_CIRCUITPY ? "CircuitPython" : "other"})`);

    const uf2 = steps.samd ? (local ? await localFile($("samdfile"), "display firmware (.uf2)") : await builtIn("samd51")) : null;
    if (uf2) parseUf2(uf2.bytes);
    let merged = null;
    let app = null;
    if (steps.espMerged) {
      merged = local ? await localFile($("espfile"), "ESP32 merged image (.bin)") : await builtIn("esp32");
      checkEspImage(merged.bytes, 0x0);
    } else if (steps.espApp) {
      app = local ? await localFile($("appfile"), "ESP32 application image (.bin)") : await builtIn("esp32_app");
      checkEspImage(app.bytes, 0x10000);
    }
    const { fileArray, notes } = buildEspFiles({
      mode, settings, replace, manifest,
      merged: merged && merged.bytes,
      app: app && app.bytes,
    });
    notes.forEach((n) => log(n));
    if (steps.espMerged || (steps.espApp && replace)) log(`settings: ${describeSettings(settings)}`);

    if (steps.samd) await flashSamd(port, uf2);
    else if (pid !== PID_APP) throw new Error("for an ESP32-only update the display firmware must be running (choose a full install)");
    if (fileArray) await flashEsp(steps.samd ? null : port, fileArray);
    clearSecrets();
    progress("done", 1, 1);
    log(settings || !steps.espMerged ? "Done." : "Done. The board starts its setup portal (SETUP on the panel).", "ok");
  } catch (e) {
    log(`Error: ${e && e.message ? e.message : e}`, "err");
  } finally {
    btn.disabled = false;
  }
}

const MODE_HELP = {
  full: "Writes the display firmware and the complete ESP32 firmware. Saved settings are replaced by the ones below (or none).",
  "esp-app": "Writes only the ESP32 application; needs this display firmware already on the board. Settings are kept unless you tick Replace.",
  samd: "Writes only the display firmware. The ESP32 and its saved settings are not touched.",
  "esp-full": "Writes the complete ESP32 firmware; needs this display firmware already on the board. Saved settings are replaced by the ones below (or none).",
};

// One line saying what the current fields will do (README uses the same words).
function summarize() {
  const mode = $("mode").value;
  const steps = modeSteps(mode);
  const box = $("summarybox");
  let text;
  let warn = false;
  if (steps.samd && !steps.espMerged) {
    text = "Only the display firmware will be written; the ESP32 and its saved settings stay as they are.";
  } else if (steps.espApp && !$("replace").checked) {
    text = "The ESP32 firmware will be updated; the saved WiFi and server settings are kept.";
  } else {
    let s;
    try {
      s = collectSettings();
    } catch (e) {
      s = undefined;
      text = `Not ready: ${e.message}.`;
      warn = true;
    }
    if (s === null) {
      text = steps.espApp
        ? "Saved settings will be erased: the board starts the setup network Tronbyt-M4-XXXX and shows SETUP."
        : "No settings: the board starts the setup network Tronbyt-M4-XXXX and shows SETUP; join it with your phone to set it up.";
    } else if (s) {
      const wifi = "ssid" in s;
      const server = !!s.url;
      const key = s.key ? " and API key" : "";
      if (wifi && server) text = `WiFi and server${key} will be written; the board starts straight into Tronbyt.`;
      else if (server) text = `Server${key} will be written; the board starts the setup network Tronbyt-M4-XXXX and asks only for WiFi.`;
      else {
        text = `WiFi${key} will be written but no server: the board joins WiFi and waits. Add the Tronbyt device URL, or hold UP at reset later to open the setup network.`;
        warn = true;
      }
    }
  }
  $("summary").textContent = text;
  box.classList.toggle("warn", warn);
}

function updateModeUi() {
  const mode = $("mode").value;
  const steps = modeSteps(mode);
  $("replacebox").hidden = !steps.espApp;
  $("settings").hidden = !(steps.espMerged || steps.espApp);
  $("samdfilebox").hidden = !steps.samd;
  $("espfilebox").hidden = !steps.espMerged;
  $("appfilebox").hidden = !steps.espApp;
  $("modehelp").textContent = MODE_HELP[mode] || "";
  summarize();
}

// Theme: the CSS follows the system by itself (dark unless the system asks
// for light). The button overrides it for this visit; nothing is stored.
const prefersLight = window.matchMedia("(prefers-color-scheme: light)");
function isDark() {
  const chosen = document.documentElement.dataset.theme;
  return chosen ? chosen === "dark" : !prefersLight.matches;
}
function labelThemeButton() {
  $("theme").textContent = isDark() ? "Light theme" : "Dark theme";
}
$("theme").addEventListener("click", () => {
  document.documentElement.dataset.theme = isDark() ? "light" : "dark";
  labelThemeButton();
});
prefersLight.addEventListener("change", labelThemeButton);
labelThemeButton();

$("install").addEventListener("click", install);
$("tburl").addEventListener("input", updateParsed);
$("uselocal").addEventListener("change", toggleLocal);
$("mode").addEventListener("change", updateModeUi);
for (const id of ["tburl", "tbbase", "tbdev", "ssid", "pass", "open", "apikey", "replace"]) {
  $(id).addEventListener("input", summarize);
  $(id).addEventListener("change", summarize);
}
window.addEventListener("hashchange", () => { readHandOff(); summarize(); });
readHandOff();
updateModeUi();
loadManifest();
if (!("serial" in navigator)) log("This browser has no Web Serial. Use desktop Chrome or Edge.", "err");
