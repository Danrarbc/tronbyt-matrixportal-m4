# TL link: SAMD51 ⇄ ESP32 frame protocol

This is the protocol the dual-chip firmware uses on the Matrix Portal M4's
built-in SPI link between the SAMD51 (display) and the ESP32 AirLift (WiFi,
Tronbyt, WebP decode). It replaces the NINA/WiFiNINA command set entirely;
stock NINA firmware does not speak it.

How the ESP32 itself talks to the Tronbyt server (WebSocket or `/next`
polling) is described at the end, in "ESP32 ⇄ Tronbyt server". That choice
does not change anything on the SPI link.

The shared definitions are in `common/tbl_link/src/tbl_link.h`, which both
projects compile. That header is the source of truth; this document explains
it.

## Design goals

1. **No untimed waits.** Every wait on the other chip has a deadline. The
   stock WiFiNINA driver busy-waits on the ESP32's ready line with no timeout
   (`SpiDrv::waitForSlaveReady`), which froze the old client for good.
2. **Corruption is caught, not shown.** Every frame has a magic, a length and
   a CRC32. A frame that fails any check is dropped and retried. Stock
   WiFiNINA turns SPI read errors into stray bytes in the data.
3. **Fixed-size, symmetric transactions.** Each SPI transaction is the same
   length in both directions, so neither side can lose track of the other's
   state.
4. **The display never waits on the network.** The ESP32 fetches and decodes
   the next image while the SAMD51 plays the current one from its own RAM.

## Physical layer

| Signal | SAMD51 (variant.h) | ESP32 (nina-fw `boards/esp32/board.h`) |
|---|---|---|
| SCK | `PIN_SPI_SCK` 34 (SPIWIFI = `SPI`, SERCOM3) | GPIO18 |
| MOSI (SAMD → ESP) | `PIN_SPI_MOSI` 36 | GPIO14 |
| MISO (ESP → SAMD) | `PIN_SPI_MISO` 35 | GPIO23 |
| CS (active low) | `SPIWIFI_SS` 33 | GPIO5 |
| READY | `SPIWIFI_ACK` 31 (input, pulldown) | GPIO33 (output) |
| ESP32 reset | `ESP32_RESETN` 30 (output) | EN |
| Boot strap | `ESP32_GPIO0` 29 (output, held HIGH) | GPIO0 |
| UART | `Serial2` RX 27 / TX 28 | UART0 TX GPIO1 / RX GPIO3 |

- The SAMD51 is the SPI master and the ESP32 the slave: **SPI mode 0, MSB
  first, 8 MHz**. NINA uses the same mode and speed on these wires.
- **READY is active high in this protocol.** This is the opposite of NINA,
  where the line means "busy". The SAMD51 enables a pulldown, so a floating
  line (ESP32 in reset or booting) reads as "not ready".
- The ESP32 never drives GPIO0 or EN. The SAMD51 keeps GPIO0 HIGH and pulses
  EN low for 20 ms to reset the ESP32 into its application.
- The UART carries the ESP32's log at 115200 baud. The SAMD51 copies it to
  USB serial with an `[esp] ` prefix. It is also the path used to flash the
  ESP32: since 0.4.0 the display firmware switches into a USB ⇄ UART bridge
  (GPIO0 low, EN pulsed, link stopped) when the host sends an esptool SYNC
  frame, and resets both chips when the host goes quiet or closes the port
  (README, "How the built-in bridge works"). The link is not used in that
  mode.

## Transactions

Every transaction is exactly **`TL_XFER_BYTES` = 4128 bytes** in each
direction. 4128 is a multiple of 4, as ESP32 slave DMA requires, and it fits
one 64×32 RGB565 frame plus framing.

The **response to the request sent in transaction N comes back in transaction
N+1**. So a single command takes two transactions:

```
transaction N    SAMD → REQ(seq=s)        ESP → (answer to N-1, ignored)
transaction N+1  SAMD → NOP(seq=s+1)      ESP → RESP(seq=s)
```

Bulk transfers pipeline this: the request for frame *i+1* goes in the same
transaction that brings back frame *i* (see "Downloading an animation").

### Handshake (READY line)

ESP32 side (`esp32/src/link_slave.cpp`):

1. It builds the response into its TX buffer and arms a slave transaction
   (TX = response, RX = buffer for the next request).
2. The `post_setup_cb` interrupt callback sets READY **high** once the
   transaction is loaded into the SPI peripheral. (The callbacks are
   `IRAM_ATTR`, but the interrupt is not registered with
   `ESP_INTR_FLAG_IRAM`: the prebuilt Arduino SDK lacks
   `CONFIG_SPI_SLAVE_ISR_IN_IRAM`, so `spi_slave_initialize()` rejects that
   flag. During flash writes the callbacks can therefore be delayed; the
   master's timeouts cover that.)
3. The master clocks the transaction. The `post_trans_cb` interrupt sets
   READY **low**.
4. It parses the request, builds the answer, and goes back to step 1. READY
   is held low for at least `LINK_MIN_LOW_US` (25 µs) so the master can see
   the low pulse.

SAMD51 side (`samd51/src/main/link_master.cpp`, `LinkMaster::transfer`):

1. Wait for READY high, for at most **`LINK_READY_TIMEOUT_MS` = 50 ms**.
   On timeout the transaction fails and nothing is clocked.
2. Drive CS low, transfer 4128 bytes one `SPI.transfer(byte)` at a time,
   drive CS high. (The core's DMA `transfer(tx, rx, n, true)` never
   signalled completion on hardware and hung until the watchdog fired.)
3. Wait for READY low, for at most **2 ms**. This makes sure step 1 of the
   next transaction can't see a stale "high" left over from this one. If
   the pulse is missed, the master carries on. In the worst case the next
   transaction clocks an unarmed slave, its response fails the CRC/seq
   check, and the command is retried.

The ESP32 runs the link in a FreeRTOS task pinned to core 1 at high priority.
A WebP decode in `loop()` therefore doesn't delay link responses. Typical
turnaround is well under 1 ms.

## Frame format

All integers are little-endian. The structs are `#pragma pack(1)`.

```
offset  size  field
0       1     magic0   0x54 'T'
1       1     magic1   0x4C 'L'
2       1     type     request type, or request type | 0x80 for a response
3       1     status   TlStatus (0 = OK); always 0 in requests
4       2     seq      master's sequence number; echoed in the response
6       2     len      payload length, 0..TL_MAX_PAYLOAD (4116)
8       len   payload
8+len   4     crc32    over bytes [0, 8+len): zlib/IEEE CRC32
...           zero padding to 4128 bytes (ignored)
```

A receiver rejects the frame (`TL_ERR_FRAMING`) on a bad magic, or when
`len` doesn't fit within the transfer. It rejects with `TL_ERR_CRC` on a CRC
mismatch. All-zero and all-0xFF transfers, which is what a dead or absent
slave produces, fail the magic check.

When the ESP32 can't read even the header of a request, it answers with type
`0xFF` (`TL_IDLE`), status `TL_ERR_FRAMING` and seq `0xFFFF`. It also sends
`TL_IDLE` in the first transaction after boot.

### Status codes

| Code | Name | Meaning |
|---|---|---|
| 0 | `TL_OK` | success |
| 1 | `TL_ERR_CRC` | the request failed its CRC (master retries) |
| 2 | `TL_ERR_FRAMING` | bad magic/length or a short transfer |
| 3 | `TL_ERR_TYPE` | unknown request type |
| 4 | `TL_ERR_NOT_READY` | no animation is ready |
| 5 | `TL_ERR_STALE` | `anim_id` is not the ready animation |
| 6 | `TL_ERR_INDEX` | frame index out of range |
| 7 | `TL_ERR_LEN` | wrong payload length for this request |
| 8 | `TL_ERR_DECODE` | the ESP32 could not decode this frame on demand: corrupt bitstream (SAMD51 retries, then drops the image) |
| 9 | `TL_ERR_NO_MEMORY` | the ESP32's decoder ran out of heap for this frame; the decoder was freed, so a retry may succeed (SAMD51 retries like any other error) |

## Requests

| Type | Name | Request payload | Response payload |
|---|---|---|---|
| 0x00 | `TL_NOP` | none | none |
| 0x01 | `TL_STATUS` | `TlStatusReq` (SAMD51 telemetry, 24 B) | `TlStatusResp` (56 B) |
| 0x02 | `TL_ANIM_INFO` | none | `TlAnimInfoResp` (68 B) |
| 0x03 | `TL_GET_FRAME` | `TlFrameReq` {anim_id u32, index u16, reserved u16} | `TlFrameResp` {anim_id u32, index u16, duration_ms u16, pixels[4096]} |
| 0x04 | `TL_RELEASE` | `TlReleaseReq` {anim_id u32} | none |
| 0x05 | `TL_SKIP` | none | none (ESP32 drops the ready image and fetches a new one) |
| 0x06 | `TL_SETUP` | `TlSetupReq` {action u8, reserved[3]} | `TlSetupResp` (32 B), see "Setup mode" |

`TlStatusResp` reports:

- `proto_version`
- WiFi state (0 down, 1 connecting, 2 up, 3 setup mode)
- RSSI
- `anim_state` (EMPTY / BUILDING / READY)
- `anim_id`
- IP address
- uptime
- heap stats (free, minimum ever, largest block)
- fetch ok/fail counters
- last ESP32 error and last HTTP status
- firmware version string

The SAMD51's telemetry in `TlStatusReq` is logged by the ESP32 and sent to
Tronbyt as `X-M4-*` headers, the same names the relay used to log.

`TlAnimInfoResp`:

- `anim_id`
- `width` × `height` (always 64×32)
- `frame_count` (1..24)
- `loops`
- `total_ms` (the dwell, ≤ 60 000)
- `brightness` (already applied to the pixels)
- `durations_ms[24]`

Pixels are RGB565, little-endian, row-major, top-left first. That is the
layout of `Adafruit_Protomatter::getBuffer()`, so they are copied into it
directly.

## Setup mode (ESP32 0.4.0+)

An optional extension for the ESP32's WiFi setup portal. It adds one request
type and one WiFi state and changes no existing struct, so
`TL_PROTO_VERSION` stays 1 and old and new firmware still talk:

- An ESP32 in setup mode reports `wifi_state = TL_WIFI_SETUP` (3) in
  `TlStatusResp`, with `anim_state` EMPTY (it never offers images). SAMD51
  firmware older than 0.4.0 treats 3 as "not up" (dim blue status screen).
- `TL_SETUP` (0x06), payload `TlSetupReq`:

  | `action` | Meaning |
  |---|---|
  | 0 `TL_SETUP_QUERY` | report only |
  | 1 `TL_SETUP_ENTER` | restart into setup mode (no-op if already in it) |

  Response `TlSetupResp`:

  | Field | |
  |---|---|
  | `active` u8 | 1 while the portal runs |
  | `reason` u8 | 0 none, 1 no WiFi configured, 2 configured network not joined within 3 min of boot, 3 requested with `TL_SETUP_ENTER` |
  | `ap_secured` u8 | 1 if the access point has a password |
  | reserved u8 | |
  | `ap_ip` u32 | portal address (192.168.4.1), first octet in the lowest byte |
  | `ap_name[24]` | NUL-terminated access point name, `Tronbyt-M4-XXXX` |

  An ESP32 older than 0.4.0 answers `TL_ERR_TYPE`; the SAMD51 then stops
  asking.
- `TL_SETUP_ENTER` is answered `TL_OK` first; about 300 ms later the ESP32
  restarts (`ESP.restart()`, with the request kept in RTC memory) and boots
  into setup mode. The SAMD51 keeps sending ENTER until it gets `TL_OK` or
  sees `TL_WIFI_SETUP`, for at most 60 s.
- The SAMD51 sends ENTER when the UP or DOWN button is held from reset
  through its panel self-test (~2 s). While the ESP32 reports
  `TL_WIFI_SETUP`, the SAMD51 sends `TL_SETUP_QUERY` every 5 s and shows
  "SETUP", the access point name and the portal address instead of content.

## Planned restarts and firmware updates (0.5.0+)

`wifi_state` has two more values. Older SAMD51 firmware treats both as "not
up" and keeps playing.

- `TL_WIFI_RESTARTING` (5): the ESP32 restarts on purpose in under a second
  (it reports this for 700 ms, over two status polls). For up to 10 s, or
  until the ESP32 answers with a lower uptime, the SAMD51 counts failed
  exchanges separately and does not reset the ESP32. The same applies after
  the SAMD51 itself pulsed the reset line.
- `TL_WIFI_UPDATING` (4): the ESP32 is writing its own update. Flash erases
  stall its answers; each status answer extends the same tolerance by 15 s.

Two optional requests; an older ESP32 answers `TL_ERR_TYPE`:

| Request | Payload | Response |
|---|---|---|
| `TL_FW_INFO` (0x07) | `TlFwInfoReq`: the build the SAMD51 runs; may be left out | `TlFwInfoResp`: update progress in percent, and, if `TL_FW_AVAILABLE` is set, size, CRC32, build number and version of the SAMD51 image the ESP32 carries |
| `TL_FW_READ` (0x08) | `TlFwReadReq`: offset, a multiple of 4096 | `TlFwReadResp`: up to 4096 bytes |

The SAMD51 asks every 30 s and installs the image only if its build number
is higher than its own. The ESP32 does not offer it while it is on probation
after its own update, so a rollback never leaves mismatched chips. No
existing struct changed: `TL_PROTO_VERSION` stays 1.

`TlSetupResp.reason` can also be `TL_SETUP_REASON_NO_SERVER` (4).

## Animation lifecycle

The ESP32 holds **one** animation slot. It has three states:

```
          fetch+decode ok               SAMD51 sends RELEASE(id)
 EMPTY ──► BUILDING ──────────► READY(id) ──────────────────────► EMPTY ──► ...
   ▲          │ error (backoff 2 s → 30 s)    │ not pulled for 120 s, or SKIP
   └──────────┘                               └──────────────────► EMPTY
```

- `anim_id` is a 32-bit counter that starts from a random value at every
  ESP32 boot. A rebooted ESP32 therefore never re-announces an id that the
  SAMD51 already has cached. 0 means "none".
- The ESP32 writes frame memory only in EMPTY/BUILDING. It serves frames only
  in READY. Pixel data needs no lock because ownership passes with the state.

### SAMD51 main loop

The SAMD51 main loop is in `samd51/src/main/main.cpp`:

1. Play the cached animation from RAM, one frame per `duration_ms`, looping
   indefinitely.
2. Send `TL_STATUS` every 250 ms.
3. When the current dwell (`total_ms`) is over, check the status. If it shows
   READY with a new `anim_id`, download it:
   - `TL_ANIM_INFO`, then validate geometry, counts and durations.
   - `TL_GET_FRAME` × n, pipelined.
   - Check that each frame's `anim_id`/`index`/`duration_ms` match.
   - `TL_RELEASE(id)`. The ESP32 then starts fetching the *next* image right
     away, while this one plays.
4. If nothing new is ready, keep looping the cached animation. After
   `STALE_MS` (3 min) with no new image, the bottom-right pixel is drawn dim
   red.

### Downloading an animation

```
tx: GET_FRAME(0)         rx: (ignored)
tx: GET_FRAME(1)         rx: FRAME(0)
tx: GET_FRAME(2)         rx: FRAME(1)
...
tx: NOP                  rx: FRAME(n-1)
```

That is n+1 transactions of 4128 bytes. The first hardware test (byte-loop
transfer, 8 MHz, frames precomputed) reported 15–53 ms per image.

Since ESP32 firmware 0.3.0 frames are **decoded on demand**. The ESP32
decodes frame *i+1* between the transaction that carries `GET_FRAME(i+1)`
and raising READY for the next one. So during a download the SAMD51 waits
up to **`LINK_FRAME_READY_TIMEOUT_MS` = 1000 ms** for READY, instead of the
usual 50 ms.

The ESP32 guarantees the budget. Before publishing an image it measures the
worst single GET_FRAME (the longest run of source frames to decode between
two kept frames × the slowest frame), and rejects the image if that exceeds
600 ms or the whole pull exceeds 4 s. It keeps one decoder open across the
in-order walk, and caches the last two converted frames so the
retry-after-pipelining case (frame *i* re-requested after *i+1*) is
answered without rewinding. A frame that fails to decode is answered with
`TL_ERR_DECODE` (corrupt) or `TL_ERR_NO_MEMORY` (libwebp could not
allocate), never with pixels.

During the whole download the panel holds the last frame, because
Protomatter refreshes from its own buffer.

If frame *i* fails its check, the master asks for it again. The ESP32 still
answers the in-flight `GET_FRAME(i+1)` in the next transaction, and the
master ignores that answer because its seq is wrong. A frame gets up to
`LINK_RETRIES` (3) retries.

`TL_ERR_STALE` and `TL_ERR_NOT_READY` abort the download; there's no point
retrying them. In that case the cache is invalid. The panel keeps the last
frame, and after 5 s it shows the status screen until the next image arrives.

## Recovery

| Failure | Detection | Action |
|---|---|---|
| CRC/framing error | `tl_parse` | retry the command (×3) |
| ESP32 silent | READY not high within 50 ms | counted as a link failure |
| 12 failed status polls in a row (~5–7 s) | SAMD51 | pulse `ESP32_RESETN`, at most once per 30 s |
| 5 ESP32 resets with no success in between | SAMD51 | `NVIC_SystemReset()`, only if the ESP32 has answered at least once since boot (0.4.0) |
| ESP32 never answered since boot (no or foreign firmware, e.g. NINA) | SAMD51 (0.4.0) | reset it at most every 120 s, never reset the board; panel shows NO ESP32 |
| SAMD51 hang anywhere | hardware WDT (~16 s) | chip reset |
| Main loop alive but no panel update for 60 s | software watchdog | `NVIC_SystemReset()` |
| WiFi down for 5 min (after it had joined) | ESP32 | `ESP.restart()` |
| WiFi never joined within 3 min of boot | ESP32 (0.4.0+) | restart into setup mode; it retries the saved network once a minute while nobody is on the setup access point, and restarts into normal mode once it joins |
| Tronbyt error / bad WebP | ESP32 | stay EMPTY, retry with backoff from 2 s doubling to 30 s; SAMD51 keeps playing the cache |

## Versioning

`TL_PROTO_VERSION` (currently 1) is carried in both `TlStatusReq` and
`TlStatusResp`. The SAMD51 doesn't pull images from an ESP32 that reports a
different version. Any change to a payload struct must bump it. New request
types that an older peer can answer with `TL_ERR_TYPE` (such as `TL_SETUP`)
and new enum values that older code treats as a harmless default (such as
`TL_WIFI_SETUP`) do not.

## ESP32 ⇄ Tronbyt server

Selected at compile time by `TRONBYT_TRANSPORT_WS` in `esp32/src/config.h`
(default 1). `pio run -e airlift_poll` builds the polling variant. Both end
in the same place: an animation in the slot in state READY, which the SAMD51
pulls over the TL link as described above.

### WebSocket (`TRONBYT_TRANSPORT_WS 1`, `esp32/src/ws_client.cpp`)

Connection: `ws://{host}:{port}{prefix}/{device_id}/ws`, built from the
Tronbyt base URL setting (`https://` becomes `wss://`, verified against the
ESP-IDF CA bundle). `Authorization: Bearer {API key}` is sent in the upgrade
request when the key is non-empty. Since 0.4.0 the base URL, device id and
key come from NVS (setup portal), falling back to `secrets.h`. Anything but `101 Switching Protocols`
is a failed connect.

Server → ESP32, per image (Tronbyt `internal/server/websockets.go`):

| Message | Handling |
|---|---|
| text `{"dwell_secs": N}` | dwell for the next binary message, clamped to 1..60 s (SAMD51 `TL_MAX_TOTAL_MS`); reset to 15 s after each image |
| text `{"brightness": B}` | sticky (the server only sends it when it changes); applied to images decoded afterwards |
| binary (WebP) | decoded into the slot → READY, then `{"queued": n}` |
| text `{"immediate": true}` | logged; the SAMD51 picks the image up at the end of its current dwell (see below) |
| text `{"status": "error", "message": ...}` | logged, counted as a fetch failure |

ESP32 → server:

| Message | When |
|---|---|
| `{"client_info": {"firmware_version", "firmware_type", "protocol_version": 1, "mac", "max_chunk_size": 40000}}` (`max_chunk_size` since 0.5.0) | once after every connect |
| `{"queued": n}` | the image decoded and is READY (or was dropped, see below) |
| `{"displaying": n}` | the SAMD51 sent `TL_RELEASE` for it, i.e. it just pulled it and is starting to show it |

`n` is the ESP32's own counter, incremented per binary message. With
`protocol_version >= 1` the server sends the next image only after
`displaying` (10-minute safety cap). So the pipeline is:

```
server: image k ─────────────────────────────► image k+1 ──────────────►
ESP32:      decode → READY → queued(k)      decode → READY → queued(k+1)
SAMD51:   ...plays k-1... pulls k, RELEASE ──► displaying(k)  ...plays k... pulls k+1
```

Image k+1 is decoded while k plays, as with `/next` prefetching.

Receiving: frames are read with ESP-IDF's `esp_transport_ws`. The first read
of each frame goes into a 1 KB scratch buffer; once its opcode and length
are known, a binary message is written into the 48 KB WebP buffer that was
allocated at boot (`WS_MAX_CHUNK_BYTES`), and the rest of the frame is read
straight into it. A binary message larger than that buffer is drained through
the scratch buffer and never stored; it is logged and ACKed with both `queued` and
`displaying`, so the server moves on instead of waiting 10 minutes. The same
double ACK follows an image that fails to decode.

Other rules:

- **Replacement.** A binary message that arrives while the previous image is
  still READY (only happens for pushed / `immediate` images) replaces it.
  No ACK is sent for the replaced one, because the server would take it as
  the ACK of the new image.
- **Unshown images.** If a READY image leaves the slot without being pulled
  (`TL_SKIP`, or not pulled for `READY_MAX_AGE_MS` = 120 s), `displaying` is
  sent anyway so the server sends a fresh one.
- **Multi-chunk apps.** Each chunk is just another image with its own dwell.
- **Keepalive.** The ESP32 pings every 30 s (the server does not ping device
  sockets; gorilla answers pongs). Server pings are answered by the
  transport. No byte at all for 75 s, or a message stalled mid-frame for
  15 s, drops the connection.
- **Reconnect.** Backoff 2 s doubling to 60 s, reset on a successful
  upgrade. On reconnect a READY image stays READY (the SAMD51 still pulls
  it); its pending `displaying` ACK is dropped, since the new connection
  starts a fresh send cycle.

While the socket is down the SAMD51 keeps looping its cached animation;
after `STALE_MS` (3 min) without a new image it shows the dim red corner
pixel.

### `/next` polling (`TRONBYT_TRANSPORT_WS 0`, `esp32/src/tronbyt.cpp`)

`GET {base}/{device_id}/next` with `X-Firmware-Version`, `X-Firmware-Type`,
optional `Authorization: Bearer`, plus the SAMD51 telemetry as `X-M4-*`
headers. Dwell from `Tronbyt-Dwell-Secs` (1–60 s, default 15), brightness
from `Tronbyt-Brightness` (0–100, default 100). Fetched whenever the slot is
EMPTY, i.e. right after the SAMD51 released the previous image; failures back
off 2 s doubling to 30 s.
