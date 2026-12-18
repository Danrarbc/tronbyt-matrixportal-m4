// Port of settingsParseTronbytUrl() / settingsValidDeviceId() from
// esp32/src/settings.cpp, so the installer accepts exactly what the setup
// portal accepts. Limits are in bytes, as on the ESP32.

const URL_MAX = 128;
const DEVICE_MAX = 64;
const enc = new TextEncoder();
const blen = (s) => enc.encode(s).length;

export function validDeviceId(id) {
  return id.length > 0 && blen(id) <= DEVICE_MAX && /^[A-Za-z0-9._-]+$/.test(id);
}

// -> { base, device } (device may be "") or throws Error with the portal's message.
export function parseTronbytUrl(input) {
  const lead = String(input).replace(/^[ \t]+/, "");
  let s = lead.replace(/[ \t\r\n]+$/, "");
  if (!s) throw new Error("the Tronbyt URL is empty");
  if (blen(lead) >= URL_MAX + DEVICE_MAX + 32) throw new Error("the Tronbyt URL is too long");
  const cut = s.search(/[?#]/);
  if (cut >= 0) s = s.slice(0, cut);

  let scheme, rest;
  const lower = s.toLowerCase();
  if (lower.startsWith("http://")) [scheme, rest] = ["http://", s.slice(7)];
  else if (lower.startsWith("https://")) [scheme, rest] = ["https://", s.slice(8)];
  else if (lower.startsWith("ws://")) [scheme, rest] = ["http://", s.slice(5)];
  else if (lower.startsWith("wss://")) [scheme, rest] = ["https://", s.slice(6)];
  else if (s.includes("://")) throw new Error("the Tronbyt URL must start with http://, https://, ws:// or wss://");
  else [scheme, rest] = ["http://", s];

  const slash = rest.indexOf("/");
  const host = slash >= 0 ? rest.slice(0, slash) : rest;
  if (!host) throw new Error("the Tronbyt URL has no host name");
  if (/[ @\\"<>]/.test(host)) throw new Error("the host name in the Tronbyt URL contains invalid characters");

  let path = slash >= 0 ? rest.slice(slash) : "";
  path = path.replace(/\/+$/, "");

  let prefix, device = "";
  const last = path.lastIndexOf("/");
  const tail = last >= 0 ? path.slice(last) : "";
  if (tail === "/ws" || tail === "/next") {
    const before = path.slice(0, last);
    const idStart = before.lastIndexOf("/") + 1;
    device = before.slice(idStart);
    if (idStart === 0 || !device) throw new Error("no device id before /ws or /next in the Tronbyt URL");
    if (blen(device) > DEVICE_MAX) throw new Error("the device id in the Tronbyt URL is too long");
    if (!validDeviceId(device)) throw new Error("the device id in the Tronbyt URL contains invalid characters");
    prefix = before.slice(0, idStart - 1);
  } else {
    prefix = path;
  }
  if (blen(prefix) >= URL_MAX) throw new Error("the Tronbyt URL is too long");
  const base = scheme + host + prefix;
  if (blen(base) > URL_MAX) throw new Error("the Tronbyt URL is too long");
  return { base, device };
}

// Same checks as the portal's form (portal.cpp handleSave).
export function validWifiPassword(p) {
  if (p.length >= 8 && p.length <= 63) return /^[\x20-\x7e]+$/.test(p);
  if (p.length === 64) return /^[0-9A-Fa-f]{64}$/.test(p);
  return false;
}

export function validApiKey(k) {
  return k.length > 0 && k.length <= 128 && /^[\x21-\x7e]+$/.test(k);
}
