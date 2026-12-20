// What gets written to the ESP32 for each installer mode. Pure functions,
// tested in tests.html.
//
// modes: "full" (display + merged ESP32), "update" (display + ESP32, saved
// settings kept), "esp-app" (ESP32 only, saved settings kept), "esp-full"
// (merged ESP32 only), "samd" (display only).

import { buildSettingsNvs, findPartition } from "./nvs.js";

// The "nvs" entry of the partition table (the same in every release); only a
// fallback when neither a merged image nor the manifest says otherwise.
export const DEFAULT_NVS = { offset: 0x9000, size: 0x5000 };

export function modeSteps(mode) {
  return {
    samd: mode === "full" || mode === "update" || mode === "samd",
    espMerged: mode === "full" || mode === "esp-full",
    espKeep: mode === "update" || mode === "esp-app",
  };
}

export function nvsLocation(merged, manifest) {
  if (merged) {
    const nvs = findPartition(merged.subarray(0x8000, 0x8c00), "nvs");
    if (!nvs) throw new Error("no nvs partition in the image's partition table");
    return nvs;
  }
  if (manifest && manifest.nvs) return manifest.nvs;
  return DEFAULT_NVS;
}

// -> { fileArray: [{data, address}], notes: [string] } for esptool-js, or
// fileArray null when the mode writes nothing to the ESP32.
//  - merged install: settings (if any) are placed into the merged image's
//    NVS area, which the image fills with 0xFF; one write, no overlap.
//    Without settings the merged image is written unchanged.
//  - keeping settings: the merged image in two pieces, around the NVS area.
//    Not just the application: 0.5.0 changed the partition table (two OTA
//    slots), and the OTA data area must be reset, or a board that last
//    updated over the air would go on booting its other slot.
//    With `replace` the settings image (or an erased one if nothing is
//    filled in) is written in between.
export function buildEspFiles({ mode, settings, replace, merged, manifest }) {
  const steps = modeSteps(mode);
  const notes = [];
  if (steps.espMerged) {
    if (!merged) throw new Error("merged ESP32 image missing");
    if (!settings) return { fileArray: [{ data: merged, address: 0x0 }], notes };
    const nvs = nvsLocation(merged, manifest);
    if (merged.length < nvs.offset + nvs.size) throw new Error("merged image does not cover the nvs partition");
    if (!merged.subarray(nvs.offset, nvs.offset + nvs.size).every((b) => b === 0xff)) {
      throw new Error("the merged image's nvs area is not empty; refusing to patch it");
    }
    const out = merged.slice();
    out.set(buildSettingsNvs(settings, nvs.size), nvs.offset);
    notes.push(`settings go into NVS at 0x${nvs.offset.toString(16)} (${nvs.size} bytes)`);
    return { fileArray: [{ data: out, address: 0x0 }], notes };
  }
  if (steps.espKeep) {
    if (!merged) throw new Error("merged ESP32 image missing");
    const nvs = nvsLocation(merged, manifest);
    const end = nvs.offset + nvs.size;
    if (nvs.offset % 4096 || nvs.size % 4096 || merged.length <= end) {
      throw new Error("the merged image does not cover everything around the nvs partition");
    }
    const fileArray = [{ data: merged.slice(0, nvs.offset), address: 0x0 }];
    if (replace) {
      const image = settings ? buildSettingsNvs(settings, nvs.size) : new Uint8Array(nvs.size).fill(0xff);
      fileArray.push({ data: image, address: nvs.offset });
      notes.push(`replacing saved settings at 0x${nvs.offset.toString(16)}${settings ? "" : " (erased)"}`);
    } else {
      notes.push("saved settings are kept");
    }
    fileArray.push({ data: merged.slice(end), address: end });
    return { fileArray, notes };
  }
  return { fileArray: null, notes };
}
