# Dual-chip firmware: Matrix Portal M4 → Tronbyt, no relay

> **Status: working, under test.** 0.3.1 ran a 24-hour unattended soak
> against a stock Tronbyt server with no resets, freezes or memory leak (see
> "Test status"). 0.4.0 adds a WiFi setup portal, so release images carry no
> WiFi or Tronbyt credentials and install from a browser; it has been
> installed from stock NINA and run through the portal and its failure
> paths on hardware. 0.5.0 adds over-the-air updates of both chips; going
> to it from 0.4.0 takes one more USB install.

The Matrix Portal M4 has two processors:

- **SAMD51** (Cortex-M4, 192 KB RAM). It drives the HUB75 panel.
- **ESP32-WROOM-32E** "AirLift" (dual-core Xtensa, 4 MB flash, no PSRAM).
  Adafruit ships it with NINA firmware, which turns it into a SPI WiFi modem.

With stock firmware the ESP32 is only a modem, and the SAMD51 can't decode
WebP, so Tronbyt can't drive this board directly. (This project started as a
relay on another machine that converted Tronbyt's images into raw frames; that
relay is no longer needed and is not part of this repository.)

This firmware puts **custom firmware on both chips**:

```
Tronbyt ──WS/HTTP─► ESP32 (esp32/)                   SAMD51 (samd51/)
                  WiFi, /{id}/ws or /next,   SPI     frame cache (24 x 4 KB),
                  WebP decode (libwebp),   ──TL──►   playback, watchdogs,
                  frames decoded on demand link      Protomatter → HUB75 panel
                  64x32 RGB565 frames
```

The SPI link protocol is specified in [PROTOCOL.md](PROTOCOL.md). In short:

- Fixed 4128-byte transactions.
- Magic, length and CRC32 on every frame.
- A READY handshake line, with a timeout on every wait.
- The SAMD51 resets the ESP32 through `ESP32_RESETN` if the ESP32 stops
  answering.

Flashing the ESP32 replaces Adafruit's NINA firmware; see "Rolling back" to
restore it.

## Layout

| Path | What |
|---|---|
| `PROTOCOL.md` | SPI link protocol (TL frames) |
| `common/tbl_link/` | Shared header and CRC32/framing code, used by both projects |
| `esp32/` | PlatformIO project for the AirLift ESP32: `env:airlift` (WebSocket, default) and `env:airlift_poll` (`/next` polling) |
| `esp32/src/ws_client.cpp` | Tronbyt WebSocket transport |
| `esp32/src/tronbyt.cpp` | Tronbyt `/next` polling transport |
| `esp32/src/settings.cpp` | WiFi / Tronbyt settings in NVS, Tronbyt URL parsing |
| `esp32/src/portal.cpp` | WiFi setup mode: access point, captive DNS, settings form |
| `scripts/build_release.py` | Builds credential-free release images and checks them |
| `web/` | Web installer (GitHub Pages); `web/tests.html` runs its unit tests |
| `web/vendor/esptool-js-0.6.0/` | Vendored esptool-js (Apache-2.0), see `NOTICE` |
| `scripts/pages_manifest.py` | Verifies release images and writes the installer's `firmware/manifest.json` |
| `scripts/make_nvs_fixtures.py` | Regenerates the NVS test fixtures with ESP-IDF's `nvs_partition_gen.py` |
| `.github/workflows/pages.yml` | Publishes the installer with one release's firmware to GitHub Pages |
| `esp32/lib/libwebp/` | Vendored libwebp 1.5.0, decoder + demux only (see `README.vendored.md`) |
| `esp32/scripts/merge_bin.py` | Post-build step that writes a single image to flash at offset 0 |
| `samd51/` | PlatformIO project for the SAMD51; two environments (below) |
| `samd51/src/main/` | Display firmware (`env:matrixportal`, the default), with a built-in ESP32 flashing bridge |
| `samd51/src/passthrough/` | Standalone USB ⇄ ESP32 UART bridge, fallback for flashing (`env:esp32_passthrough`) |

## Installing: the web installer (recommended)

Open **<https://danrarbc.github.io/tronbyt-matrixportal-m4/>** in desktop
Chrome or Edge, connect the Matrix Portal M4 with a USB data cable, and click
**Install**. No reset-button double-tap is needed if the board runs Arduino
firmware, CircuitPython or this firmware.

The page contains the firmware of one release (it shows the version) and
checks each image's SHA-256 in the browser before writing anything. It
installs both chips in one go:

1. Display firmware (SAMD51): the page opens the board's port at 1200 baud,
   which restarts it into its UF2 bootloader (the same trick PlatformIO
   uses), and writes the firmware through the bootloader's serial protocol,
   as bossac does: from 0x4000 on, verified with CRC-16 per 4 KB, never
   touching the bootloader below 0x4000. Chrome may ask once more for the
   port, because the bootloader is a different USB device. If the board does
   not restart into the bootloader, double-tap reset and pick the bootloader
   port when asked.
2. ESP32 firmware: through the display firmware's built-in bridge, with
   esptool-js (included in the page).
3. The board restarts by itself, joins WiFi and shows Tronbyt content, or
   shows SETUP if it has no WiFi settings yet (see "Setup portal").

**What to install** (selector at the top):

| Choice | Writes |
|---|---|
| First install / reinstall | display firmware + ESP32 merged image at 0x0; replaces the saved settings with the ones on the page (or none) |
| Update both chips, keep saved settings | SAMD51, then the ESP32 merged image around the saved settings (0x0-0x8fff and from 0xe000). Use this to go from 0.4.0 to 0.5.0 |
| Update the ESP32 firmware only, keep saved settings | the same ESP32 pieces; the saved settings are not touched unless "Replace the saved settings" is ticked. The partition table and boot slot are written too, not just the application: 0.5.0 changed the table, and a board that last updated over the air may be booting its other slot |
| Update the display firmware only | SAMD51 only |
| Reinstall the ESP32 firmware only | ESP32 merged image at 0x0 (needs this display firmware already running) |

**Settings on the page: all optional.** You can leave everything empty. The
board then starts its own setup network **Tronbyt-M4-XXXX** and the panel
shows **SETUP**: join that network with your phone and fill in WiFi and the
Tronbyt URL there (on an iPhone the setup page opens by itself). Fill in
only the Tronbyt device URL, and the board asks only for WiFi, with the
server already filled in. Fill in WiFi too, and it starts straight into
Tronbyt.

A line next to the Install button says what the current fields will do:

| Filled in | The page says |
|---|---|
| nothing | No settings: the board starts the setup network Tronbyt-M4-XXXX and shows SETUP; join it with your phone to set it up. |
| device URL | Server will be written; the board starts the setup network Tronbyt-M4-XXXX and asks only for WiFi. |
| WiFi and device URL | WiFi and server will be written; the board starts straight into Tronbyt. |
| WiFi only | WiFi will be written but no server: the board starts the setup network Tronbyt-M4-XXXX and asks only for the Tronbyt device URL. |

The fields:

- **Tronbyt device URL** as Tronbyt Manager shows it (`ws://host:8000/<id>/ws`
  or `http://host:8000/<id>/next`); the page shows the server and device ID
  it reads from it, which can be corrected. Parsed exactly like the setup
  portal parses it.
- **WiFi network name and password** (or "no password"), and an optional
  **API key**. These are typed into the page only, kept in memory, never
  logged or stored, and sent only to the board.

They are written as an ESP-IDF NVS partition image (namespace `tbm4`, the
same keys the portal saves: `ssid`, `pass`, `url`, `dev`, `key`, only the
ones filled in) into the nvs partition (0x9000, 0x5000 bytes, read from the
image's own partition table). For a first install it is placed into the
merged image's NVS area, which the image otherwise leaves erased, so there
is one write. With nothing filled in, no settings are written.
The generator is checked byte for byte against ESP-IDF's
`nvs_partition_gen.py` in `web/tests.html`.

**Link from Tronbyt Manager (hand-off).** The page takes the device URL
from the link's fragment, so a link can open it pre-filled:

```
https://danrarbc.github.io/tronbyt-matrixportal-m4/#url=<device URL, percent-encoded>
```

for example
`https://danrarbc.github.io/tronbyt-matrixportal-m4/#url=ws%3A%2F%2F192.168.1.10%3A8000%2Fabcd1234%2Fws`.
Only `url` is accepted (anything else in the fragment is ignored with a
note); the fragment is never sent to GitHub's servers. Never put a WiFi
password or API key into a link.

**Testing the page locally.** It needs `http://localhost` or https. Copy a
release's files into `web/firmware/` and write its manifest (`web/firmware/`
is gitignored):

```bash
mkdir -p web/firmware && cp releases/0.5.0/tronbyt-m4-* releases/0.5.0/SHA256SUMS web/firmware/
```

```bash
python3 scripts/pages_manifest.py web/firmware v0.5.0-local
```

```bash
python3 -m http.server 8000
```

Then open `http://localhost:8000/web/` (and `/web/tests.html` for the unit
tests). Without `web/firmware/` the page offers "Use local files" only.

**Hosting (maintainers).** `.github/workflows/pages.yml` publishes `web/`
to GitHub Pages with the firmware of the release named in
`web/release.json` (or the workflow's `tag` input). It downloads that
release's `tronbyt-m4-esp32-*.bin`, `tronbyt-m4-samd51-*.uf2` and
`SHA256SUMS`, verifies them with `sha256sum -c`, and writes
`firmware/manifest.json` (tag, version, file hashes, nvs location)
with `scripts/pages_manifest.py`. The images are served from the same site
because release downloads cannot be fetched by a web page (no CORS). It
runs on pushes to `main` that touch `web/` and by hand (Actions > Installer
on GitHub Pages > Run workflow). Repository settings: Settings > Pages >
Source **GitHub Actions**; the `github-pages` environment must allow the
branch the workflow runs from (by default `main`). The release must have
the assets `scripts/build_release.py` writes.

## Installing with Adafruit WebSerial ESPTool (alternative)

Without the web installer: copy the display firmware UF2 by hand and flash
the ESP32 with Adafruit's browser tool. Release images contain no WiFi
password, server address or API key; the board asks for them on first boot
through its setup portal.

You need a desktop Chrome or Edge (Web Serial), a USB data cable, and the
release files:

| File | What |
|---|---|
| `tronbyt-m4-samd51-<version>.uf2` | SAMD51 display firmware, with the ESP32 flashing bridge built in |
| `tronbyt-m4-esp32-<version>.bin` | ESP32 firmware, merged image for offset 0 (first install; erases saved settings) |
| `tronbyt-m4-esp32-app-<version>.bin` | over-the-air update for both chips (0.5.0+, see "Updating over the air"); not for USB |
| `tronbyt-m4-passthrough-<version>.uf2` | standalone USB ⇄ ESP32 bridge, only a fallback (see below) |
| `SHA256SUMS` | checksums (`shasum -a 256 -c SHA256SUMS`) |

Flashing the ESP32 replaces Adafruit's NINA firmware; see "Rolling back" to
restore it.

### First install (one double-tap)

1. **Display firmware.** Double-tap the Matrix Portal's reset button. A
   drive called `MATRIXBOOT` appears. Copy
   `tronbyt-m4-samd51-<version>.uf2` onto it. The board restarts, runs its
   red/green/blue self-test and, after about 10 s, shows **NO ESP32** with
   a scrolling hint: the ESP32 still runs Adafruit's NINA firmware, which
   does not speak this firmware's link. That is expected.
2. **ESP32 firmware.** Open
   <https://adafruit.github.io/Adafruit_WebSerial_ESPTool/>. Choose
   **115200** baud and tick **"No reset for Passthrough updates"**. Click
   Connect and pick the Matrix Portal's serial port. The display firmware
   sees the tool's first SYNC packets, switches into its built-in bridge
   (the panel shows **ESP32 UPDATE**) and puts the ESP32 into its serial
   loader; the tool connects within a second or two. Program
   `tronbyt-m4-esp32-<version>.bin` at offset **0x0**.
3. **Done.** When programming has finished, click Disconnect (or just wait
   30 s). The board resets both chips by itself and shows **SETUP** with the
   name of its setup network. Continue with "Setup portal".

### Upgrading the ESP32 (no buttons)

Same as step 2 above, with the board running normally: connect with
WebSerial ESPTool (115200, "No reset for Passthrough updates") and program
`tronbyt-m4-esp32-<version>.bin` at **0x0**. This also overwrites the
settings area (NVS), so the setup portal starts again.

To keep the saved settings, use the web installer ("Update both chips, keep
saved settings") or an over-the-air update. Do not write the app image at
0x10000 by hand: the partition table would stay old (no over-the-air
updates), and a board that last updated over the air may go on booting its
other slot.

Disconnect (or wait 30 s) and the board restarts into normal mode.

### Upgrading the display firmware (SAMD51)

Either double-tap reset and copy the new `tronbyt-m4-samd51-<version>.uf2`
onto `MATRIXBOOT`, or `pio run -d samd51 -e matrixportal -t upload`
(PlatformIO's 1200-baud touch puts the board into its bootloader; no button
needed).

### Fallback: the standalone bridge

If the board runs something else that cannot act as a bridge, or the
built-in bridge does not connect: double-tap reset and copy
`tronbyt-m4-passthrough-<version>.uf2` onto `MATRIXBOOT` (Adafruit's own
Matrix Portal M4 passthrough UF2 does the same), flash the ESP32 as in step
2 (if it does not sync, press reset once and connect again), then
double-tap again and copy the display firmware UF2.

### How the built-in bridge works

- **Entering.** While the display firmware runs (normal operation, setup
  mode, or with no ESP32 firmware), it watches the bytes the computer sends
  on USB for the start of the ESP32 ROM loader's SYNC packet
  (`C0 00 08 24 00 00 00 00 00 07 07 12 20`), which esptool and
  WebSerial ESPTool send repeatedly while connecting (esptool-js: up to
  7 × 5 SYNCs of ~100 ms, about 3.5 s). On a match it stops the SPI link,
  holds the ESP32's GPIO0 low, pulses its reset and then copies bytes
  between USB and the ESP32's UART, following the baud rate the computer
  sets, like the standalone bridge. The switch takes ~0.2 s, so the
  tool's later SYNCs get through.
- **Leaving.** Both chips are reset (ESP32 into its application, then the
  SAMD51) when:
  - nothing has passed in either direction for 10 s and the ESP32 loader
    never answered (a false start, or the tool gave up), or
  - nothing has passed for 30 s after it did answer (a full chip erase is
    silent for several seconds, so this is longer), or
  - the computer closed the port: DTR was high when the computer last sent
    data, and has been low for 1 s with no traffic.
  Pressing reset also leaves bridge mode at once.
- **While bridging** the SPI link, the status polls, the ESP32-reset
  escalation and the 60 s display watchdog are paused; the hardware
  watchdog is still fed. The panel shows ESP32 / UPDATE and the kilobytes
  sent so far.
- **What does not trigger it.** The ESP32's `[esp]` log goes from the
  board to the computer and is not looked at. A serial monitor typing text
  cannot produce the pattern (`0xC0` is not valid UTF-8 and `0x00` cannot
  be typed). The 1200-baud touch is handled by the USB core, not by data
  bytes, so PlatformIO uploads work as before. But any tool that probes
  serial ports for an ESP chip (for example `esptool` run without
  `--port`, or an IDE's board auto-detection that syncs with ESP chips)
  will find this board's ESP32 and could flash it: keep the board unplugged,
  or name the port explicitly, when working on other ESP devices.
- **Without "No reset".** If the box is not ticked, the tool toggles DTR and
  RTS before each attempt. That does nothing to this board (the ESP32's
  pins are not wired to USB), the SYNCs still switch it into the bridge,
  and only the "port closed" exit is not used (the idle exits are). "No
  reset" is still the documented setting.

## Setup portal

While the board is in setup mode the panel shows **SETUP**, then scrolls
`WiFi: Tronbyt-M4-XXXX - then open http://192.168.4.1`, with the reason
below (**NEW**, **NO WIFI**, **NO SERVER** or **BUTTON**). `XXXX` comes from the ESP32's
MAC address, so it is the same every time.

1. Join the WiFi network `Tronbyt-M4-XXXX` with a phone or laptop. It is an
   open network (see "Known limitations"). Most phones then open the setup
   page by themselves; otherwise browse to <http://192.168.4.1/>.
2. Pick your WiFi network from the list (or type its name; "Scan again"
   refreshes the list), and enter its password. Tick "This network has no
   password" for an open network.
3. Paste the device URL Tronbyt Manager shows for this device, for example
   `ws://192.168.1.10:8000/abcd1234/ws` or
   `http://192.168.1.10:8000/abcd1234/next`. The firmware takes the server
   address and the device ID from it. A path prefix
   (`http://host/tronbyt/abcd1234/next`) and `wss://` / `https://` work
   too. If you only have the server address and the device ID, open "Or
   enter the server and the device ID separately".
4. Enter the API key only if your server requires one.
5. **Save and restart.** The board restarts, joins your network and shows
   Tronbyt content within about a minute.

Saved passwords and the API key are never shown on the page again. Leaving
the password or key blank keeps the saved one (the password only if the
network name is unchanged); "Remove the saved API key" clears it. "Forget
saved settings" erases everything and restarts into setup mode.

**When the board enters setup mode:**

- **No WiFi network configured** (nothing saved and nothing compiled in):
  at every boot, until settings are saved.
- **WiFi is configured but the Tronbyt server or device ID is not**
  (0.5.0+, **NO SERVER**): at every boot, until it is filled in. The page is
  on the setup network as always, not on your home network, with the saved
  WiFi filled in. The board does not try to join the saved network meanwhile.
- **The configured network was not joined within 3 minutes of boot**: the
  ESP32 restarts into setup mode. There it tries the saved network again
  once a minute (each try lasts up to 20 s, and only while nobody is
  connected to the setup network, because a try makes the access point
  change channel). As soon as it joins, it restarts into normal mode. So
  a router that is off for a while does not strand the board; it just
  shows SETUP until the router is back.
- **On request: hold the UP or DOWN button and press reset**, and keep
  holding the button until the self-test (red, green, blue) has finished,
  about 2 s. The SAMD51 then asks the ESP32 for setup mode. If you leave it
  alone, setup mode entered this way returns to normal mode after 10
  minutes without anyone on the setup network (only when WiFi and the
  server are both configured).

Once the board has joined WiFi, a later WiFi drop does not open the portal
right away: after 5 minutes without WiFi the ESP32 restarts (as before), and
the 3-minute rule above applies to that boot.

**Where settings live and which win.** The portal stores the WiFi SSID and
password, the Tronbyt base URL, the device ID and the API key in the
ESP32's NVS (namespace `tbm4`). For each of them the firmware uses the NVS
value if one is saved, otherwise the value compiled in from
`esp32/src/secrets.h` (developer builds only), otherwise nothing. A portal
save writes all five, so it overrides every compiled-in value, including an
empty API key. `/status` field `config` says `nvs`, `compiled` or `mixed`.

**Security.** The form exists only in setup mode and only on the setup
access point's own address. The normal-mode `/status` server has no way to
change settings.

## Building from source (developers)

Commands below use [PlatformIO](https://platformio.org/) (`pio`) and are run
from the repository root.

1. Optional: compiled-in settings, so a freshly flashed board joins your
   network without the portal:

   ```bash
   cp esp32/src/secrets.h.example esp32/src/secrets.h
   ```

   Edit `secrets.h` with the WiFi SSID and password, `TRONBYT_BASE_URL`
   (for example `http://192.168.1.10:8000`), `TRONBYT_DEVICE_ID` and
   `TRONBYT_API_KEY` (or `""`). Values saved through the portal take
   precedence. `secrets.h` is in `.gitignore`; never share an image built
   with it. Without it the build has no credentials and starts the portal.

2. Build the ESP32 firmware:

   ```bash
   pio run -d esp32
   ```

   That builds `env:airlift`, which talks to Tronbyt over the WebSocket
   (`ws://{base}/{device_id}/ws`). For the older `/next` polling, build
   `env:airlift_poll` instead (`pio run -d esp32 -e
   airlift_poll`), or set `#define TRONBYT_TRANSPORT_WS 0` in `secrets.h`.

   The image to flash is
   `esp32/.pio/build/airlift/tronbyt-airlift-merged.bin` (or
   `.../airlift_poll/...`). It combines:
   - the bootloader at 0x1000
   - the partition table at 0x8000
   - `boot_app0` at 0xe000
   - the app at 0x10000

   This is the same layout as Adafruit's `NINA_ADAFRUIT-esp32-*.bin`, so it
   is written at offset 0. A plain `pio run` build carries no display
   firmware for over-the-air updates; `scripts/build_release.py` adds it.

3. Build the SAMD51 firmware and the passthrough bridge:

   ```bash
   pio run -d samd51
   ```

   ```bash
   pio run -d samd51 -e esp32_passthrough
   ```

   Panel options are in `samd51/src/main/config.h`: `BIT_DEPTH`,
   `ADDR_PIN_COUNT` and `COLOR_ORDER`. The SAMD51 needs no WiFi settings.

4. Release images (no `secrets.h`, checked for leaked credentials):

   ```bash
   python3 scripts/build_release.py
   ```

   It builds with `-DTRONBYT_NO_SECRETS` in separate build directories,
   writes the files listed under "Installing" plus `SHA256SUMS` to
   `releases/<version>/` (gitignored), converts the SAMD51 binaries to UF2
   (family 0x55114460, base 0x4000; `uf2conv.py` if it finds one, else an
   identical built-in converter), and fails if any value defined in your
   local `secrets.h` (or a file it includes) occurs in an image. Values are
   compared whole and never printed; values shorter than 6 characters are
   skipped because they match by chance.

Build results at the time of writing (0.4.0; 0.3.1 in brackets):

| Image | RAM | Flash |
|---|---|---|
| ESP32, WebSocket (`airlift`) | 54,816 B static (54,592) | 1.31 MB of the 3 MB app partition (1.25 MB) |
| ESP32, polling (`airlift_poll`) | 54,104 B static (53,888) | 1.26 MB (1.21 MB) |
| SAMD51 (with the built-in bridge) | 112,120 B of 192 KB static, including the 96 KB frame cache (111,696) | 46 KB (32 KB) |
| Passthrough bridge | 3,432 B | 12 KB |

The +224 B on the ESP32 are the out-of-memory snapshot and counters
(~170 B) and a few library statics. The setup portal's web server, DNS
server, scan list and form exist only in setup mode (heap, created there);
the extra flash is their code.

## Flashing with PlatformIO and esptool (developers)

The ESP32 has no USB port of its own. Its UART0 is wired to the SAMD51's
`Serial2`, and the SAMD51 controls its `EN` and `GPIO0` pins. To flash the
ESP32, the SAMD51 first runs a bridge sketch.

### 1. Put a bridge on the SAMD51

With the display firmware on the SAMD51 there is nothing to do: esptool's
SYNC switches it into its built-in bridge (see "How the built-in bridge
works"). Use `--before no-reset --after no-reset` as below; when esptool
exits and closes the port, the board restarts both chips.

Otherwise use the standalone bridge, by either method:

- `pio run -d samd51 -e esp32_passthrough -t upload`
- Double-tap reset, then copy the passthrough UF2 onto `MATRIXBOOT` (from a
  release, or convert `samd51/.pio/build/esp32_passthrough/firmware.bin`
  with `uf2conv.py -f 0x55114460 -b 0x4000`).

On start, the bridge does three things:

1. Holds ESP32 `GPIO0` low.
2. Pulses `EN`, so the ESP32 boots into its ROM serial bootloader.
3. Copies bytes between USB and `Serial2`. It follows the host's baud rate,
   and the red LED flickers on traffic.

The bridge source is `samd51/src/passthrough/main.cpp`:

<details><summary>passthrough sketch</summary>

```cpp
#include <Arduino.h>

static uint32_t currentBaud = 115200;
static uint32_t lastActivityMs = 0;

static void enterEspBootloader() {
  pinMode(SPIWIFI_SS, OUTPUT);
  digitalWrite(SPIWIFI_SS, HIGH);
  pinMode(ESP32_GPIO0, OUTPUT);
  pinMode(ESP32_RESETN, OUTPUT);
  digitalWrite(ESP32_GPIO0, LOW);  // strap: download mode
  digitalWrite(ESP32_RESETN, LOW);
  delay(100);
  digitalWrite(ESP32_RESETN, HIGH);
  delay(100);
  pinMode(ESP32_GPIO0, INPUT);     // strap is only sampled at reset
}

void setup() {
  pinMode(LED_BUILTIN, OUTPUT);
  Serial.begin(currentBaud);
  Serial2.begin(currentBaud);
  enterEspBootloader();
}

void loop() {
  uint32_t baud = Serial.baud();
  if (baud != 0 && baud != currentBaud) {
    currentBaud = baud;
    Serial2.end();
    Serial2.begin(currentBaud);
  }
  uint8_t buf[256];
  int n = Serial.available();
  if (n > 0) {
    if (n > (int)sizeof(buf)) n = sizeof(buf);
    n = Serial.readBytes((char *)buf, n);
    Serial2.write(buf, n);
    lastActivityMs = millis();
  }
  n = Serial2.available();
  if (n > 0) {
    if (n > (int)sizeof(buf)) n = sizeof(buf);
    n = Serial2.readBytes((char *)buf, n);
    Serial.write(buf, n);
    lastActivityMs = millis();
  }
  digitalWrite(LED_BUILTIN, millis() - lastActivityMs < 50 ? HIGH : LOW);
}
```
</details>

### 2. Flash the ESP32 with esptool (or the browser tool, see "Installing")

esptool can't toggle the ESP32's reset or boot pins through the bridge,
because the bridge already did that. So disable its reset sequences, and stay
at 115200:

```bash
esptool --port /dev/cu.usbmodemXXXX --baud 115200 --before no-reset --after no-reset write-flash 0 esp32/.pio/build/airlift/tronbyt-airlift-merged.bin
```

Notes:

- `esptool` is the Python package (`pip3 install --user esptool`, v5 syntax
  shown). Older v4 releases spell the options `--before no_reset --after
  no_reset write_flash`.
- If it fails to sync, press the Matrix Portal's reset button once. The
  bridge then restarts and puts the ESP32 back into its bootloader. Then
  rerun the command.
- To erase everything first (optional), run `erase-flash` with the same port
  and reset options.

### 3. Put the display firmware back on the SAMD51

```bash
pio run -d samd51 -e matrixportal -t upload
```

You can also use the release UF2 (or a UF2 of
`samd51/.pio/build/matrixportal/firmware.bin`). On boot, the display
firmware holds `GPIO0` high and pulses `EN`, so the ESP32 boots the new
application.

Open the SAMD51's USB serial at 115200 to see both chips' logs. ESP32 lines
are prefixed `[esp] `.

## What you should see

1. Red, green and blue self-test.
2. **NO ESP32** with a scrolling hint, if the ESP32 has not answered since
   boot (still NINA, or no firmware): flash the ESP32 (see "Installing").
   **SETUP** with the setup network's name, if the board has no WiFi
   settings yet (or could not join), see "Setup portal". **ESP32 UPDATE**
   while the built-in bridge is flashing the ESP32.
3. A status screen until the first image arrives. It is a rectangle outline
   with a moving dot:
   - **dim red**: no valid answer from the ESP32
   - **dim blue**: the ESP32 is up but WiFi isn't connected yet
   - **teal**: WiFi is up, waiting for the first image
4. Tronbyt content.

   The ESP32 fetches the next image as soon as the SAMD51 has pulled the
   current one, so changes are seamless. The panel freezes for about 120 ms
   at each change while frames transfer.

   If no new image arrives for 3 minutes, the bottom-right pixel turns dim
   red and the cached image keeps playing.

### What to look for in the serial log (WebSocket build)

All ESP32 lines arrive on the SAMD51's USB serial prefixed `[esp] `. A good
start looks like this (ids, counters and sizes will differ):

```
[esp] [boot] MatrixPortal-M4-DualChip 0.4.0+dual-chip, transport websocket
[esp] [boot] settings: nvs; WiFi "MyNetwork"; Tronbyt http://192.168.1.10:8000, device abcd1234, API key none
[esp] [heap] after init: free ..., min ..., largest ...
[esp] [wifi] connected, IP 192.168.x.y, RSSI -5x
[esp] [ws] connecting to ws://192.168.1.10:8000/abcd1234/ws
[esp] [ws] connected (#1)
[esp] [ws] <- {"dwell_secs":15}
[esp] [ws] <- {"brightness":...}            (only when it changes)
[esp] [anim] 64x32, 1 src frames -> 1 kept, 150 loops, 15000 ms; check pass 1 ms, slowest frame 900 us, worst GET_FRAME ~3 ms, pull ~4 ms
[esp] [anim] decoder memory: before WebPAnimDecoderNew free 8xxxx, largest 6xxxx; libwebp peak 4xxxx B, min free during decode 3xxxx
[esp] [anim] id 123456789 ready (dwell 15000 ms, brightness ...%, 2345 bytes)
[esp] [heap] after build: free ..., min ..., largest ...
[esp] [ws] -> {"queued":1}
Image 123456789: 1 frames, 15000 ms dwell, ...        (SAMD51 pulled it)
[esp] [ws] -> {"displaying":1}
[esp] [ws] <- {"dwell_secs":...}                       (next image arrives
[esp] [anim] id 123456790 ready ...                     right away and waits)
[esp] [ws] -> {"queued":2}
...                                                     (~dwell later)
Image 123456790: ...
[esp] [ws] -> {"displaying":2}
```

What each part proves:

- `[ws] connected` right after WiFi: upgrade accepted (device id and API key
  are right). `connect failed (rc -1, HTTP 404) - wrong device id?` means
  the server does not know `TRONBYT_DEVICE_ID`; HTTP 401/403 means the key.
- A `{"displaying":n}` after each SAMD51 `Image ...` line, and the next
  `<- {"dwell_secs"...}` shortly after it: the v1 ACK flow works. On the
  server, the device page should show protocol WS with firmware
  `0.4.0+dual-chip`.
- The `Image ...` lines about one dwell apart: images change on time.
- `[heap] after build ... min` staying above ~10 KB over several images.
- `[anim] decoder memory: ... libwebp peak P B, min free during decode M`:
  P is what this image's decoder really took (expect ~45–60 KB for
  Tronbyt's lossless 64×32), M how close the heap came to empty while it
  ran (want it above ~15 KB). `/status` `decoder` keeps the worst of both.
- Once a minute: `[ws] up, N images (M dropped), counter n, awaiting ...`.

Warning signs:

- `[ws] image #n dropped: X bytes, over WS_MAX_CHUNK_BYTES (cap 49152)`: the
  server sent an image bigger than the receive buffer. It is ACKed and
  skipped. Set `TRONBYT_MAX_CHUNK_SIZE_ESP=40000` on the server (see
  "Memory" below).
- `[anim] skip WxH source: only up to 64x32 is supported`: a 2× or other
  oversized render. ACKed and skipped (error 15) before any decoding.
- `[anim] reject: worst GET_FRAME ~N ms ... budget 600` or `pull ~N ms
  (budget 4000)`: an image that would take too long to decode frame by
  frame for the SAMD51. ACKed and skipped.
- A failed decode prints one line saying which of two things happened.
  Since 0.3.1 every libwebp allocation goes through a hook, so the firmware
  knows whether one failed:
  - `[anim] check pass: OUT OF MEMORY at source frame N: libwebp asked for
    X B ... Before WebPAnimDecoderNew: free F, largest L; now free ...,
    largest ...; libwebp held H, peak P`: the heap ran out. Error 14
    (`decoder out of memory`, `/status` `decoder_no_memory`); in a GET_FRAME
    the SAMD51 gets `TL_ERR_NO_MEMORY` (9) and retries. Since 0.4.0 the
    ESP32 first retries by itself (see "Out of memory: retry and snapshot")
    and prints this line only for the first failure. `X` says what failed:
    ~8 KB is a canvas, ~12.5 KB the VP8L pixel/row buffer, 15–24 KB the VP8L
    Huffman tables.
  - `[anim] check pass: CORRUPT bitstream at source frame N (VP8L, B bytes,
    header status S); no allocation failed ...` or `CORRUPT container: the
    demuxer rejected ...`: the file really is bad. Error 7 (`corrupt webp`);
    in a GET_FRAME, `TL_ERR_DECODE` (8).
  `[ws] image #n (...) not shown: error E (name); ACKing` follows either one.
- `[ws] disconnected: ...` followed by `[ws] connecting ...` with growing
  gaps (2 s, 4 s ... 60 s): the socket keeps dropping; the reason is in the
  disconnect line.
- `silent too long (no pong)`: nothing came back for 75 s, not even a pong.
- `[ws] replacing not-yet-shown image`: a pushed/immediate image arrived;
  normal for previews, suspicious if it happens on every image.

## Unattended monitoring: `GET /status`

Without a serial connection (USB power brick), the ESP32 reports its health
over the network:

```bash
curl -s http://tronbyt-m4/status
```

Use the IP address if your router doesn't register DHCP hostnames. The ESP32
announces itself to DHCP as **`tronbyt-m4`** (`DEVICE_HOSTNAME` in
`esp32/src/config.h`; override it in `secrets.h`), so a DHCP reservation
keeps the address stable. The URL is also printed at boot:
`[health] serving http://<ip>/status`.

It answers on port 80 with one line of JSON. All counters are since the
ESP32 booted:

| Field | Meaning |
|---|---|
| `fw`, `hostname`, `transport`, `config` | firmware version, DHCP name, `"ws"` or `"next"`, where the settings came from (`nvs`, `compiled`, `mixed`) |
| `esp32.uptime_s`, `reset_reason` (+ `_code`) | ESP32 uptime and `esp_reset_reason()`: `poweron`, `software`, `panic`, `task_wdt`, `int_wdt`, `brownout`, ... |
| `esp32.free_heap`, `min_free_heap`, `largest_block` | heap now, lowest ever, largest allocatable block |
| `wifi.rssi`, `wifi.ip` | signal strength (dBm) and address |
| `ws.connected`, `connects`, `disconnects` | WebSocket state; `connects` − 1 = reconnects |
| `images.received` | WebP images that arrived from Tronbyt |
| `images.ready` | of those, decoded successfully |
| `images.shown` | pulled by the SAMD51 (started showing) |
| `images.decode_errors`, `oversize_skips`, `too_slow_skips`, `frame_decode_errors`, `source_too_large`, `decoder_no_memory`, `nomem_skips`, `fetch_fail` | failures by kind: corrupt (rejected by the integrity pass); bigger than the 48 KB buffer; GET_FRAME would be too slow; a GET_FRAME decode found a corrupt frame; source canvas over 64×32; libwebp ran out of heap (check pass or GET_FRAME); (unused since 0.3.0); `fetch_fail` counts all of them plus HTTP/WS errors |
| `images.oom_events`, `oom_retry_ok`, `oom_retry_failed` | decodes that ran out of memory (counted once each), of those decoded on a retry, of those given up after retrying. `decoder_no_memory` still counts only decodes that were given up (0.4.0+) |
| `images.last_ready_age_s`, `last_shown_age_s` | seconds since the last decoded / shown image (`-1` = never) |
| `images.slot_state`, `last_error`, `last_http_status` | 0 empty, 1 building, 2 ready; ESP32 error code (`anim.h`); last `/next` HTTP status |
| `decoder.last_peak`, `max_peak`, `largest_alloc`, `min_free` | heap held by libwebp in the last decode and the worst since boot, its largest single request, and the lowest free heap seen while any decode ran (bytes; 0 = no decode yet) |
| `link.transactions`, `link.rx_errors`, `link.slowest_frame_ms` | SPI transactions with the SAMD51, requests that failed framing/CRC on the ESP32 side, and the slowest on-demand frame decode since boot (must stay well under the SAMD51's 1000 ms) |
| `last_oom` | snapshot of the most recent out-of-memory event, or `null`; see below |
| `samd51.*` | the SAMD51's own telemetry from its last status poll (every 250 ms): `uptime_s`, `reset_cause` (RCAUSE bits: 0x01 power-on, 0x10 reset button, 0x20 watchdog, 0x40 software), `resets`, `link_errors` (its failed exchanges), `esp_resets` (times it reset the ESP32), `anims_shown`, `last_error`, and `telemetry_age_s` (a large value means the SAMD51 stopped polling) |

`/status` exists only in normal mode. In setup mode the ESP32 serves the
setup form on its own access point instead (see "Setup portal").

For a 24-hour test, poll it every minute or so, e.g.
`while sleep 60; do curl -s -m 5 http://tronbyt-m4/status; done >> m4-health.jsonl`.

What to watch:

- `last_shown_age_s` should stay below the dwell plus a few seconds.
- `samd51.uptime_s` and `esp32.uptime_s` only go up; a drop means a reset,
  and `reset_reason` / `samd51.reset_cause` say which kind.
- `min_free_heap` and `largest_block` should level off, not trend down.
- `ws.disconnects`, `link.rx_errors` and `samd51.link_errors` should grow
  slowly or not at all.

Cost: one listening socket and a 3 KB stack buffer while a request is
answered. It is a raw `WiFiServer`, not the `WebServer` library. It is
served from `loop()` between images (a request during a decode waits tens of
ms) and never touches the SPI link task. Only `/status` and `/` exist; there
is no authentication, and nothing can be changed through it.

**0.5.0 adds:**

| Field | Meaning |
|---|---|
| `mem.wifi`, `wifi_blocks`, `wifi_peak` | bytes in packet buffers (512 B and up) held by the WiFi driver now, how many, and the most since boot |
| `mem.lwip`, `lwip_peak` | heap held by lwIP now and at most |
| `mem.rx_limit` | receive buffers the WiFi driver may hold (`WIFI_DYNAMIC_RX_BUFFERS`, 8; the SDK's default is 32). Each takes 2,420 B, on top of ~19 KB `mem.wifi` always shows |
| `mem.low.*` | the lowest free heap seen during any decode, and what the decoder, WiFi and lwIP held at that moment |
| `last_oom.wifi_bytes`, `wifi_blocks`, `lwip_bytes` | the same at the failed allocation |
| `ota.*` | see "Updating over the air" |
| `samd51.build` | build number of the display firmware, reported every 30 s (0 = not yet) |

`samd51.resets` works since 0.5.0; before, startup cleared the counter and it
always read 0. `samd51.link_errors` no longer counts failures around planned
ESP32 restarts and updates.

### Out of memory: retry and snapshot (0.4.0)

In the 0.3.1 soak, three Perlin Noise chunks were skipped because libwebp
could not allocate: free heap was briefly ~16 KB lower than usual during a
decode, while the decoder's own peak stayed at ~59 KB and the heap did not
leak. The leading guess is WiFi/lwIP receive buffering of the next chunk
while the ESP32 is busy decoding; that is not proven. 0.4.0 retries instead
of skipping and records what the heap looked like.

**Retry.** When a libwebp allocation fails, the decode is retried up to 4
more times, waiting 25, 50, 75 and 100 ms (250 ms in total) before the
retries; each retry starts a fresh decoder.

- Integrity pass (in `loop()`, right after an image arrived): the received
  WebP occupies the one receive buffer, so the socket is not read during the
  waits (there is nowhere to put a next message); the waits let the WiFi and
  lwIP tasks run.
- GET_FRAME (link task): the decoder lock is released during each wait, so
  `loop()` keeps reading the WebSocket. A retry decodes from source frame 0
  again, so it is only attempted if the time spent so far, the wait and the
  estimated re-decode (frames × slowest frame of the integrity pass) fit in
  800 ms; the SAMD51 waits at most 1000 ms. Otherwise the frame is answered
  `TL_ERR_NO_MEMORY` as before and the SAMD51 retries it.

Only when the retries fail does the old behaviour follow (image skipped and
ACKed, `decoder_no_memory` and `fetch_fail` counted).

**Snapshot.** At the first failed allocation of each event the firmware
records, without allocating, the fields below (`/status` `last_oom`) and
prints the same as one `[oom]` line on the serial log when the outcome is
known:

| Field | Meaning |
|---|---|
| `event`, `uptime_s` | event number (`images.oom_events`), ESP32 uptime |
| `context` | `check` (integrity pass) or `get_frame` (SAMD51 pull) |
| `image`, `anim_id`, `source_frame`, `kept_index`, `webp_bytes` | which image (`images.received` number), anim id (pulls only), the source frame being decoded (-1 = creating the decoder), the kept frame requested (-1 in the check pass), WebP size |
| `free_heap`, `largest_block` | `esp_get_free_heap_size()` and the largest 8-bit block at the failed allocation |
| `free_before`, `largest_before` | the same right before this decode created its decoder |
| `request_bytes`, `decoder_bytes` | what libwebp asked for; what it already held in this decode |
| `ws_rx_active`, `ws_rx_buffered`, `ws_rx_total`, `ws_rx_age_ms` | whether a WebSocket binary message was arriving at that moment; bytes of it (or of the last one, if none was arriving) already received vs. its length from the frame header; ms since it started arriving |
| `socket_pending` | bytes waiting unread in lwIP for the WebSocket (-1 = no socket) |
| `retries`, `outcome`, `retry_ms` | retries made; `ok`, `gave_up`, `no_time` (GET_FRAME deadline), `aborted` (image replaced while waiting) or `pending`; ms from the failure to the outcome |

How to read it:

- `free_before − free_heap` ≈ `decoder_bytes`: nothing else grew during the
  decode; the heap was already short when it started. Compare
  `free_before` with the usual ~91 KB idle free heap: the gap is what other
  code held then.
- `free_before − free_heap` much larger than `decoder_bytes`: something
  else took memory while the decoder ran. With `ws_rx_active` true or
  `socket_pending` > 0, the next chunk was arriving: network buffering.
  `socket_pending` counts only what lwIP queued for the socket (the TCP
  window is 5,760 B); WiFi driver buffers not yet handed to lwIP do not
  show there, so a large gap with a small `socket_pending` while a chunk
  was arriving still points at the WiFi receive path.
- `ws_rx_active` true in a `get_frame` event with `ws_rx_buffered` growing
  towards `ws_rx_total`: the next image was being received into the 48 KB
  buffer, which is allocated at boot and costs no heap; the cost is lwIP's.
- `largest_block` < `request_bytes` while `free_heap` is well above it:
  fragmentation, not a shortage.
- `outcome` `ok` with a small `retry_ms`: the shortage was transient.

The 0.4.0 soak (24 h) had three such events, all fixed by the first retry.
In all three the chunk was already complete, `socket_pending` was 0, and
~45 KB was in use outside the decoder. That rules out the next chunk and
points at the WiFi driver's receive buffers. 0.5.0 records the owner (`mem`,
above) and limits the buffers. A 56-hour soak with a limit of 12 confirmed
it: no out-of-memory event, and at the lowest free heap during a decode
(7.8 KB) the WiFi driver held 43 KB. `mem.wifi_peak` was exactly the ~19 KB
it always holds plus 12 buffers. The limit is now 8: in a 24-hour
soak the lowest free heap was 13.1 KB, against 5.4 KB with 12.

## Updating over the air (0.5.0)

> Tested on hardware: a normal update of both chips, refusing a file marked
> for another chip (ESP32-S3), and going back to the previous version after an
> update that crashed 10 s after booting.

One file updates both chips: `tronbyt-m4-esp32-app-<version>.bin` is the
ESP32 application with the SAMD51 firmware of the same release inside. The
Tronbyt server takes it as a custom firmware upload for the device, and then
sends the board `{"ota_url": "..."}` (or the `Tronbyt-OTA-URL` header with
`/next` polling).

**Sending it from Tronbyt Manager.** Manager hides its custom firmware
upload for this board, because it shows it only for device types it knows
to support updates, running Tronbyt's own firmware 1.4.6 or later. The
server accepts the upload all the same. On the device's page in Manager,
open the browser's JavaScript console, paste this, and use the form that
appears at the top of the page:

```js
document.body.insertAdjacentHTML('afterbegin', '<form method="post" enctype="multipart/form-data" action="/devices/' + location.pathname.split('/')[2] + '/ota"><input type="file" name="firmware_file" accept=".bin"> <button>Send update</button></form>')
```

Choose the file, click **Send update**, and leave the board powered until it
shows images again (about two minutes).

**Needs 0.5.0 installed over USB once**, with the installer page: 0.4.0 and
older have a single application slot (`ota.ready` in `/status` is false).

**Do not pick one of Manager's own firmware versions.** Manager has no
Matrix Portal M4 type yet and would send the image of whichever board the
device is registered as. The board refuses such a file before writing
anything (`ota.last`: "image is for another chip" or "image is not for this
board") and carries on.

1. The ESP32 closes its connection, checks the start of the file (chip type
   and this project's marker), writes it to the unused slot, and checks the
   image's SHA-256. The panel shows UPDATE / ESP32 and a bar. Plain `http`
   is accepted only from a private address, `https` with a valid
   certificate, as in Tronbyt's own firmware. Images are not signed: whoever
   controls the Tronbyt server can install firmware.
2. It restarts into the new version **on probation**. It is confirmed once it
   has reached both Tronbyt and the SAMD51. If it crashes, is reset, or does
   not manage that within 5 minutes, the previous version comes back
   (`ota.rolled_back`).
3. Once confirmed, it offers the SAMD51 the display firmware it carries. The
   SAMD51 installs it only if its build number (`common/tbl_link/src/fw_version.h`)
   is higher than its own. The panel shows UPDATE / DISPLAY, goes dark for
   a second or two, and the board restarts.

The SAMD51 has no second slot to fall back to, so it downloads the image to
unused flash and verifies it before touching the running firmware. During
the final copy the start vector is erased first and written last: if power
is lost in those seconds, the board stays in its USB bootloader (the
MATRIXBOOT drive appears) and the installer page can install it again. The
bootloader itself is never written.

`/status` `ota`: `build`, `slot` (running), `ready` (a second slot exists),
`confirmed`, `rolled_back`, `samd_image` (bytes of display firmware carried;
0 in `pio run` builds), `last` (result of the last update since boot).

## Rolling back to stock NINA firmware

This restores Adafruit's stock firmware, so WiFiNINA sketches and
CircuitPython's `adafruit_esp32spi` work again.

1. Note your current NINA version before switching (a WiFiNINA sketch can
   print it with `WiFi.firmwareVersion()`).
2. Download the matching `NINA_ADAFRUIT-esp32-<version>.bin` from
   <https://github.com/adafruit/nina-fw/releases>. The latest at the time of
   writing is 3.4.0. That file is also a merged image for offset 0.
3. With this display firmware still on the SAMD51, use its built-in
   bridge: in WebSerial ESPTool (115200, "No reset for Passthrough
   updates") program `NINA_ADAFRUIT-esp32-<version>.bin` at 0x0, or run:

   ```bash
   esptool --port /dev/cu.usbmodemXXXX --baud 115200 --before no-reset --after no-reset write-flash 0 NINA_ADAFRUIT-esp32-<version>.bin
   ```

   After the board restarts, the panel shows NO ESP32 (NINA does not speak
   this firmware's link); that is expected. If the display firmware is no
   longer on the board, use the standalone bridge (step 1 above).
4. Double-tap reset and flash your usual SAMD51 sketch or CircuitPython
   back onto the board.

Writing at offset 0 replaces the bootloader, the partition table and the app,
so nothing of this firmware remains. The merged image also overwrites the
NVS area, which removes the settings saved by the setup portal (namespace
`tbm4`); the WiFi driver itself is used with `WiFi.persistent(false)` and
writes nothing there. Run `erase-flash` first if you want a clean slate.

## Design notes

### ESP32: Arduino framework, not ESP-IDF

`framework = arduino` on `espressif32@9.0.0` (arduino-esp32 on ESP-IDF 5).
Arduino gives a working WiFi, HTTP and TLS client in a few lines. All the
IDF pieces this firmware needs are still called directly:

- the `spi_slave` driver, with interrupt callbacks driving READY
- `heap_caps`
- pinned FreeRTOS tasks

The cost is about 20–30 KB more RAM than a bare IDF app. Static RAM is
54.8 KB, and that budget is spelled out below. If heap turns out too tight on
hardware, the code ports to plain ESP-IDF almost unchanged: only `HTTPClient`
and `WiFi` would need replacing, with `esp_http_client` and `esp_wifi`.

### Memory budget on the ESP32 (no PSRAM)

Since 0.3.0 there is **no frame store**: the ESP32 keeps only the received
WebP and a plan of which frames to show, and decodes a frame when the SAMD51
asks for it.

How an image flows:

1. The WebP is received into **one 48 KB buffer allocated at boot**
   (`WS_MAX_CHUNK_BYTES`), for both the WebSocket and `/next`. Allocating it
   once, while the heap is still unfragmented, means a later
   fragmentation-induced allocation failure can't make an image
   unreceivable. That failure is what dropped every 42–45 KB Perlin Noise
   chunk on 0.2.0 ("no memory").
2. **Integrity pass** (`animPrepare`): the whole animation is decoded once,
   with the pixels discarded. A truncated or corrupt image is rejected here,
   before the SAMD51 is offered it. The same pass reads frame durations from
   the demuxer, works out which ≤ 24 frames to keep (sampling, fit-to-dwell,
   repeats, ported from the original relay), and times every frame.
3. **On demand** (`TL_GET_FRAME`, in the link task): one `WebPAnimDecoder`
   stays open while the SAMD51 walks frames 0..n-1. It decodes forward to
   the requested source frame and converts it to 64×32 RGB565. The last two
   converted frames are cached, so a retried frame never rewinds the
   decoder; a request that goes backwards resets it. The decoder is closed
   after the last frame. A decode failure is answered with `TL_ERR_DECODE`
   (corrupt) or `TL_ERR_NO_MEMORY` (libwebp could not allocate), never with
   pixels.
4. **Time budget.** From the integrity pass the ESP32 knows the worst single
   GET_FRAME: the longest run of source frames between two kept frames
   × the slowest frame. Images over **600 ms** per GET_FRAME, or **4 s** for
   the whole pull, are rejected (`too_slow_skips`). The SAMD51 waits up to
   **1000 ms** for READY during frame downloads
   (`LINK_FRAME_READY_TIMEOUT_MS`), and still 50 ms for everything else.

The pull now takes as long as decoding up to the last kept frame. Tronbyt
64×32 frames decode in roughly 1–3 ms each on the ESP32 (estimate; the real
number is `slowest frame` in the `[anim]` log line and `slowest_frame_ms` in
`/status`). A 24-frame image therefore takes about 50–150 ms; long sampled
animations take longer. The panel holds the previous frame meanwhile.

| Item | Size | Lifetime |
|---|---|---|
| WebP receive buffer (`WS_MAX_CHUNK_BYTES`) | 48 KB | permanent, one block, allocated at boot |
| Last-two-frames RGB565 cache | 8 KB | permanent |
| Link DMA buffers: 2 × 4128 B | 8 KB | permanent |
| Link task stack (libwebp runs in it now) | 8 KB (was 4) | permanent |
| WS transport + socket (`ws://`) | ~3 KB | while connected |
| Unread data in lwIP (TCP window 5760 B) | ≤ 6 KB | transient |
| `WebPAnimDecoder` (one at a time), 64×32 only | **VP8L (lossless): 45–60 KB peak**, largest block 12.5–23.6 KB; VP8 (lossy): 31–51 KB. Table below | integrity pass, then again during the SAMD51's pull |
| TLS: `https://` polling / `wss://` | ~40 KB | per request / **whole connection** |

Static RAM: 54.8 KB (WebSocket build) / 54.1 KB (polling), 0.4.0.

**Decoder memory, measured.** 0.2.0 failed every Perlin Noise chunk at
`TRONBYT_MAX_CHUNK_SIZE_ESP=24000` with error 7 while `min_free_heap` fell
from ~54 KB to 1.3 KB. That was libwebp running out of heap, not bad files.
Tronbyt sends lossless (VP8L) WebP, and for noisy content its decoder state
is larger than the ~20–40 KB assumed for lossy VP8 before.

These numbers come from running the firmware's own libwebp 1.5.0 on a Mac,
with every allocation counted, on 64×32 animations of 2–32 frames (smooth
and fine Perlin-style noise and random RGB, encoder methods 0/4/6). They are
peaks for one decoder, allocator overhead included:

| Per decoder (64×32) | VP8L (lossless) | VP8 (lossy) |
|---|---|---|
| 2 RGBA canvases (whole time the decoder is open) | 16 KB | 16 KB |
| Demuxer, per-frame state | ~1–2 KB | ~1–3 KB |
| Huffman tables (one block) | 12.5–23.6 KB | — |
| ARGB pixels + row cache (one block) | 12.5 KB | — |
| Transforms, Huffman groups, colour cache | ~5–8 KB | — |
| VP8 decoder state + YUV work buffers | — | ~15–35 KB |
| **Peak** | **45–60 KB** | **31–51 KB** |
| Largest single block | 23.6 KB | 11.8 KB |

The peak barely depends on file size or frame count, because frames are
decoded one at a time. A 53 KB peak for fine noise matches the 0.2.0 drop to
1.3 KB from ~54 KB free. Only 64×32 sources are accepted (see "Known
limitations"), so this table is the whole decoder budget.
On the board the real figure is the `[anim] decoder memory` log line and
`/status` `decoder.max_peak`.

**Expected heap with WebSocket connected** (estimate from the 0.2.0
measurements: 111 KB free after init with the 96 KB frame store, 51 KB free
and a 49 KB largest block with WiFi + WS up):

| | 0.2.0 (measured) | 0.3.1 (expected) | 0.3.1 (measured, 24 h soak) |
|---|---|---|---|
| Free after init | 111 KB | ~147 KB (+96 KB frame store, −48 KB buffer, −8 KB cache, −4 KB stack) | |
| Free, WS connected and idle | 51 KB | ~87 KB | ~91.3–91.5 KB, flat |
| Largest block, WS connected | 49 KB | ~70–80 KB | 90,100 B (55–90 KB between images) |
| Lowest free while decoding 64×32 VP8L | 1.3 KB (failed) | ~27–40 KB | 11.5 KB in decodes that worked; `min_free_heap` 6,116 B; 3 decodes ran out |

0.4.0 has 224 B more static RAM than 0.3.1 and allocates nothing more in
normal mode, so expect about 0.2 KB less free heap; not yet measured.

The receive buffer is outside these numbers' variability: it is already
allocated. `wss://` would take ~40 KB of that headroom for the whole
connection, so use `ws://` on the LAN.

**Tronbyt server setting: `TRONBYT_MAX_CHUNK_SIZE_ESP=40000`** (the test
server runs this since 2026-12-18; it was 48000 during the 0.3.1 soak).
From 0.5.0 the board also reports `"max_chunk_size": 40000` in its
`client_info`. A server that honours that field (proposed for
tronbyt/server) needs no server-wide setting, so the board can be
registered as **Other**; current servers ignore the field.

The ESP32 accepts any chunk up to 49 152 bytes, and the server splits longer
animations into chunks below the setting; each chunk is shown as its own
image. In the 0.3.1 soak at 48000, three times a ~48 KB chunk arrived while
the ESP32 was decoding the previous one (~59 KB decoder) and the decode ran
out of heap (`min_free_heap` 6,116 B). 40000 keeps chunks smaller for the
same animations, at the cost of more chunks. Anything bigger than the
buffer is received in 1 KB pieces, discarded, and ACKed so the server
continues; the panel keeps showing the previous image meanwhile. The
setting applies to every ESP-class device on that server (Tidbyts
included). 24000 also works, with more chunks. Don't go above 48000: those
chunks would be dropped.

**Why 48 KB and not 64 KB.** With WiFi + WS up there are ~87 KB left once
the 48 KB buffer is taken, and a lossless decode takes up to 60 KB of it.
That leaves ~27 KB at the worst moment for WiFi RX bursts and the
reconnect dip (`min_free_heap` hit 8.6 KB at a reconnect on 0.2.0). A
64 KB buffer would leave ~10–15 KB, about what killed 0.2.0. A chunk that
is too big just costs one more chunk on the server; a heap that runs dry
costs the image.

Other limits:

- **Source size is checked from the header** (`WebPGetInfo`, allocates
  nothing) before the decoder exists. Anything wider than 64 or taller than
  32 is skipped and ACKed: error 15, log `[anim] skip WxH source: only up
  to 64x32 is supported (no decoder allocated)`, `/status`
  `images.source_too_large`. Smaller sources are scaled up as before.
- **Dropping 2× support freed no memory.** No buffer was ever sized for
  128×64; a 2× lossless image would simply have run out of heap (~130 KB
  needed). The real budget was always the 64×32 VP8L case above, and the
  48 KB buffer is already as large as that case allows with ~27 KB to
  spare on paper (the soak showed less in practice, see the server setting
  above).
- **Out of memory is reported as such**, never as a corrupt file. Error 14
  appears in the log and in `/status` `decoder_no_memory`, and the SAMD51
  gets `TL_ERR_NO_MEMORY` during a pull. The integrity pass is the same
  decode as the pull, so an image that passed it is unlikely to run out
  later unless the heap shrank in between.
- **To trade capacity for headroom**, change these knobs:
  - `WS_MAX_CHUNK_BYTES` and `MAX_SOURCE_PIXELS` in `esp32/src/config.h`.
  - `TL_MAX_FRAMES` in `tbl_link.h`. It must change on both chips.
  - `LINK_FRAME_BUDGET_MS` / `LINK_PULL_BUDGET_MS` (ESP32) together with
    `LINK_FRAME_READY_TIMEOUT_MS` (SAMD51).

### WebSocket client choice

`esp_transport_ws` from ESP-IDF's `tcp_transport` component, which is
compiled into the prebuilt Arduino SDK (`CONFIG_WS_TRANSPORT=y`). It reads a
frame's payload in pieces of whatever size we ask for, so binary messages go
straight into our own exactly-sized buffer, or through a 1 KB scratch buffer
when they are too big. It answers pings itself and runs in `loop()` without
a task of its own. Rejected:

- `esp_websocket_client`: not included in this SDK build, and it adds its own
  task plus RX and TX buffers.
- links2004 `arduinoWebSockets`: allocates every received message whole
  before handing it over, so a 450 KB chunk could not be refused safely.

The protocol details are in [PROTOCOL.md](PROTOCOL.md), "ESP32 ⇄ Tronbyt
server".

### Behaviour kept from the original relay and Arduino client

Tronbyt request, polling build (as the relay did it):

- `GET {base}/{device_id}/next`, with `X-Firmware-Version`,
  `X-Firmware-Type` and an optional `Authorization: Bearer`.
- `Tronbyt-Dwell-Secs` is clamped to 1–60 s, default 15 s.
- `Tronbyt-Brightness` is clamped to 0–100, default 100.

Conversion (ported from the relay):

- Frame durations clamped to 10–10 000 ms.
- Sampling down to 24 frames, with durations folded into the kept frames.
- `fit_to_dwell`, and whole-loop repeats with the leftover added to the last
  frame.
- Area-average resize, alpha composited over black, brightness scaling, and
  RGB565 little-endian packing. Packing rounds every channel to 5 bits and
  copies green's top bit into its sixth bit (`packRgb565`, same as the
  relay's `pack_rgb565`). Truncating instead gave green one more bit than
  red and blue, so dark greys such as dimmed grey lines turned pure green.

There is one deliberate difference. When sampling, the relay keeps frame
`start + (end - 1)`. The comment there says it means the group's midpoint,
but the expression isn't one. This port keeps `(start + end - 1) / 2`.

SAMD51 behaviour (from the earlier Arduino client):

- Protomatter setup and the `COLOR_ORDER` handling.
- The hardware watchdog (~16 s) and the 60 s software progress watchdog.
- Reset-cause and reset counting.
- Telemetry, now sent to the ESP32 and passed on as `X-M4-*` headers on the
  Tronbyt request.

## Known limitations

- **Settings come from the setup portal or the installer.** WiFi and Tronbyt
  settings are entered on the setup network and kept in NVS (0.4.0+);
  compiled-in values from `secrets.h` are only a developer fallback.
  Writing the merged image by hand at 0x0 erases them.
- **Over-the-air images are not signed**, and Tronbyt Manager does not know
  this board yet; see "Updating over the air".
- **The setup network is open.** Anyone in range while the board is in
  setup mode can join it and submit settings, and the WiFi password travels
  unencrypted from the phone to the board during that minute. A fixed
  password is possible (`SETUP_AP_PASSWORD` in `secrets.h`, 8–63
  characters) but that means a custom build. Setup mode only runs when no
  network is configured, when the configured one could not be joined, or
  when requested with the button.
- **Wrong Tronbyt settings do not open the portal by themselves.** If WiFi
  works but the server or device ID is wrong, the board stays in normal mode
  (the serial log and `/status` show the WebSocket errors). Hold UP or DOWN
  at reset to get back to the portal.
- **HTTPS certificates are not verified** (`setInsecure()`). Plain HTTP on
  the LAN is the expected setup.
- **64×32 only, for sources too.** The frame size is part of the link
  format, and the ESP32 accepts only sources up to 64×32: Tronbyt's 2×
  (128×64) renders are skipped (error 15, `source_too_large`). Tronbyt
  sends this device type 64×32, and decoding a 128×64 lossless image takes
  ~130 KB of heap, more than the ESP32 has free next to WiFi and the receive
  buffer.
- **Brightness is applied by scaling pixel values**, as the relay did.
  Protomatter has no global brightness, so low brightness loses colour depth.
- **Prefetching shifts timing.** In polling mode `/next` is called as soon as
  the previous image has been pulled, so an image is fetched up to one dwell
  before it is shown. Over WebSocket the server sends the next image right
  after the `displaying` ACK, the same way. Tronbyt's own devices prefetch
  like this too.
- **`immediate` is not immediate.** The SAMD51 only pulls a new image at the
  end of its current dwell (at most 60 s), and the TL link has no way to
  interrupt it without changing the SAMD51 firmware. A pushed image replaces
  any not-yet-pulled one, so it is the next thing shown.
- **Brightness changes apply to the next image.** Brightness is baked into
  the pixels at decode time; a `{"brightness"}` message sent mid-dwell takes
  effect when the next image is decoded.
- **Dwell is capped at 60 s** (SAMD51 limit). Longer `dwell_secs` values,
  e.g. for multi-chunk apps, are clamped; the SAMD51 then keeps looping the
  image until the next one is ready.
- **`wss://`** keeps a TLS session open (~40 KB) and validates only against
  public CAs in the ESP-IDF bundle (no self-signed certificates). Use
  `ws://` on the LAN.
- **Replacing during a pull.** If a pushed image replaces the READY one in
  the ~50 ms while the SAMD51 is pulling it, that download fails and the
  SAMD51 shows the status screen for up to one dwell. Rare; only with
  pushes.
- **A failed download blanks the content.** If a download fails halfway, the
  cache is invalid. The panel keeps the last frame for 5 s, then shows the
  status screen until the next image. There is a single cache because a
  second 96 KB copy doesn't fit in the SAMD51's RAM.
- **The ESP32 loses NINA's features:**
  - WiFiNINA sketches
  - CircuitPython's `adafruit_esp32spi`
  - BLE

  Roll back to NINA to get them back.
- **SPI mode 0 with slave DMA.** ESP-IDF documents a MISO timing caveat for
  ESP32 slave DMA in modes 0 and 2. NINA runs exactly this configuration
  (mode 0, DMA, 8 MHz) on these pins, so it should be fine. If CRC errors
  show up in the logs, set `LINK_SPI_MODE` to mode 1 on both sides (in
  `esp32/src/config.h` and `samd51/src/main/config.h`), or lower
  `LINK_SPI_HZ`.

## Test status

Verified on hardware (Matrix Portal M4, 64x32 panel):

- Boot from the merged image at offset 0, flashing through the passthrough
  bridge with esptool v5 at 115200.
- WiFi, `/next` polling and the WebSocket transport against a
  stock Tronbyt server: `client_info`, `queued` / `displaying` flow, and
  multi-chunk apps at `TRONBYT_MAX_CHUNK_SIZE_ESP=48000`.
- The SPI link: over 100,000 transactions with 0 CRC errors.
- On-demand decoding of lossy and lossless renders, including a
  7-chunk animation; 128x64 sources are skipped as designed.
- **24-hour soak of 0.3.1** (2026-12-17 10:05 to 2026-12-18 10:18 CST, USB
  power, WebSocket, Perlin Noise in rotation as the stress case,
  `TRONBYT_MAX_CHUNK_SIZE_ESP=48000`): 0 resets, 0 freezes, 0 WebSocket
  disconnects, no memory leak (free heap flat at ~91.3 KB, largest block
  90,100 B every hour). It ended with `decoder_no_memory` 3 and
  `fetch_fail` 2 (three Perlin Noise chunks skipped when a 48 KB chunk
  arrived during a ~59 KB decode), one SAMD51 `link_error`, and ESP32
  `min_free_heap` 6,116 B. Recommended server setting since then:
  `TRONBYT_MAX_CHUNK_SIZE_ESP=40000`; 0.4.0 retries such decodes and
  records a snapshot (see "Out of memory: retry and snapshot").

Two hardware fixes came out of testing and must be kept: the SPI slave
interrupt is not flagged IRAM (`bus.intr_flags = 0` in
`esp32/src/link_slave.cpp`), and the SAMD51 transfers byte by byte instead of
with DMA (`samd51/src/main/link_master.cpp`).

**0.4.0 on hardware** (2026-12-18), installed from stock NINA with the
browser installer (commit 7da39a7):

- First install from NINA through the installer: display firmware via the
  1200-baud touch and the bootloader, ESP32 through the built-in bridge,
  then the setup portal. Chrome's Disconnect drops DTR, so the board left
  bridge mode through the 1 s "port closed" rule and restarted at once.
- Setup portal: on iOS the captive-portal page opened by itself when
  joining `Tronbyt-M4-XXXX`; saving restarted into normal mode.
- Failure paths: a wrong WiFi password led to setup mode with **NO WIFI**;
  re-entering setup with the button; a Tronbyt server restart was followed
  by a WebSocket reconnect; after unplugging, the saved settings were
  still there.
- An ESP32 application update at 0x10000 with no buttons (built-in
  bridge), keeping the saved settings.
- PlatformIO upload to the SAMD51 through the 1200-baud touch.
- 24-hour soak (2026-12-18/19): 1,441 of 1,441 minutes answered, no resets,
  35,407 images, none skipped; three out-of-memory decodes, each fixed by
  the first retry.
- Known cosmetic issue (mostly fixed in 0.5.0; one update there still counted 3): the SAMD51 counts `link_errors` while the ESP32
  restarts on purpose (8 after a portal save in this test), so that
  counter is not zero after setup.

**0.5.0**, tested on hardware: the move from 0.4.0 to the two-slot layout
with the settings kept (written with esptool), an over-the-air update of both
chips, and a 56-hour soak with 12 WiFi buffers (84,152 images, no resets,
disconnects, link errors or out-of-memory events). Refusing a file for another
chip and going back after an update that crashes work too. The released build
(502, 8 WiFi buffers) then passed a 24-hour soak (2026-12-23/24): 1,441 of
1,441 minutes answered, 35,395 images, no resets, skipped images, disconnects
or out-of-memory events, and never less than 13.1 KB of free heap (5.4 KB
with 12 buffers). Not yet tested: the **NO SERVER** setup screen, and the
installer page's "Update both chips, keep saved settings".

Not yet run on hardware (0.4.0):

- The hosted installer with built-in images (SHA-256 checks), settings
  written as NVS (a board that boots straight into WiFi, and URL-only
  settings that open the portal pre-filled), "Replace the saved settings"
  on an app-only update, the `#url=` hand-off, and the Pages workflow. The
  NVS images match `nvs_partition_gen.py` byte for byte and the offline
  tests pass in Chrome.
- The setup portal on Android, and rejoining the saved network from setup
  mode by the once-a-minute background retry (after a router outage).
- The built-in bridge's idle exits (10 s / 30 s), esptool on the command
  line through it, WebSerial ESPTool without "No reset", and the
  **NO ESP32** screen.

Not yet exercised on purpose:

- Recovery paths: `ESP32_RESETN` recovery, the `NVIC_SystemReset`
  escalation, the WiFi-down restart and the 120 s READY-but-not-pulled
  discard.
- WiFi drop reconnects over WebSocket (a server restart was tested with
  0.4.0), pushed `immediate` images, and `wss://`.
- Rollback to NINA by flashing `NINA_ADAFRUIT-esp32-*.bin` at offset 0.

## License

Apache License 2.0 (see `LICENSE`). The vendored libwebp in `esp32/lib/libwebp`
keeps its own BSD-style license (see `NOTICE`).

Much of this firmware was written with the help of Claude (Claude Code) and
tested on real hardware.
