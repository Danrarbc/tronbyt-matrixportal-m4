#include "ota.h"

#include <Arduino.h>
#include <WiFi.h>
#include <esp_app_desc.h>
#include <esp_app_format.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_ota_ops.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "anim.h"
#include "config.h"
#include "link_slave.h"
#include "restart.h"
#include "samd_image.h"
#include "tbl_link.h"

volatile uint8_t gOtaPercent = 0;

// ---- "this is our firmware" marker ----
// Placed by the linker script right after esp_app_desc_t, so it sits at a
// fixed offset at the start of the file. Tronbyt Manager has no type for
// this board yet, and offers images for other boards (some of them plain
// ESP32 too): those must be refused before anything is written.
#define IMAGE_MARK_MAGIC 0x344D4254u  // "TBM4"
struct ImageMark {
  uint32_t magic;
  uint32_t build;
  char type[32];
  char version[24];
};
extern "C" const __attribute__((section(".rodata_custom_desc"), used)) ImageMark gImageMark = {
    IMAGE_MARK_MAGIC, FW_BUILD, FIRMWARE_TYPE, FIRMWARE_VERSION};

static const size_t kDescAt = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
static const size_t kMarkAt = kDescAt + sizeof(esp_app_desc_t);
static const size_t kHeadBytes = kMarkAt + sizeof(ImageMark);
#define OTA_CHUNK_BYTES 4096u

static char *gUrl = nullptr;
static char gLast[64] = "none";

// Defer Arduino's "valid as soon as it boots" (esp32-hal-misc.c) to
// otaService().
extern "C" bool verifyRollbackLater() { return true; }

static void setLast(const char *text) {
  snprintf(gLast, sizeof(gLast), "%s", text);
  Serial.printf("[ota] %s\n", text);
}

void otaRequest(const char *url) {
  free(gUrl);
  gUrl = strdup(url);
  if (!gUrl) setLast("out of memory for the URL");
}

bool otaRequested() { return gUrl != nullptr; }

static bool privateAddress(const IPAddress &ip) {
  return ip[0] == 10 || ip[0] == 127 || (ip[0] == 172 && (ip[1] & 0xF0) == 16) ||
         (ip[0] == 192 && ip[1] == 168);
}

// Same rule as Tronbyt's own ESP32 firmware (main/ota.c): https anywhere
// (certificate checked), plain http only to a private address. For http the
// resolved address goes into the URL, so it cannot change between the check
// and the connection; `hostHeader` keeps the original host[:port].
static bool prepareUrl(const char *url, char *out, size_t cap, char *hostHeader, size_t hostCap,
                       const char **err) {
  hostHeader[0] = '\0';
  if (strncasecmp(url, "https://", 8) == 0) {
    if (snprintf(out, cap, "%s", url) >= (int)cap) {
      *err = "URL too long";
      return false;
    }
    return true;
  }
  if (strncasecmp(url, "http://", 7) != 0) {
    *err = "URL is not http(s)";
    return false;
  }
  const char *rest = url + 7;
  const size_t hostPort = strcspn(rest, "/?#");
  if (hostPort == 0 || hostPort >= hostCap || memchr(rest, '@', hostPort)) {
    *err = "bad host in URL";
    return false;
  }
  memcpy(hostHeader, rest, hostPort);
  hostHeader[hostPort] = '\0';
  char host[96];
  const size_t hostLen = strcspn(hostHeader, ":");
  if (hostLen == 0 || hostLen >= sizeof(host)) {
    *err = "bad host in URL";
    return false;
  }
  memcpy(host, hostHeader, hostLen);
  host[hostLen] = '\0';
  IPAddress ip;
  if (!WiFi.hostByName(host, ip)) {
    *err = "server name not found";
    return false;
  }
  if (!privateAddress(ip)) {
    *err = "plain http to a public address";
    return false;
  }
  int n = snprintf(out, cap, "http://%u.%u.%u.%u%s%s", ip[0], ip[1], ip[2], ip[3],
                   hostHeader + hostLen, rest + hostPort);
  if (n < 0 || n >= (int)cap) {
    *err = "URL too long";
    return false;
  }
  return true;
}

static const char *checkHead(const uint8_t *head) {
  const esp_image_header_t *h = (const esp_image_header_t *)head;
  if (h->magic != ESP_IMAGE_HEADER_MAGIC) return "not an ESP32 application image";
  if (h->chip_id != ESP_CHIP_ID_ESP32) return "image is for another chip";
  esp_app_desc_t desc;
  memcpy(&desc, head + kDescAt, sizeof(desc));
  ImageMark mark;
  memcpy(&mark, head + kMarkAt, sizeof(mark));
  if (desc.magic_word != ESP_APP_DESC_MAGIC_WORD || mark.magic != gImageMark.magic ||
      strncmp(mark.type, gImageMark.type, sizeof(mark.type)) != 0) {
    return "image is not for this board";
  }
  mark.version[sizeof(mark.version) - 1] = '\0';
  Serial.printf("[ota] image is %s, build %u (running %s, build %u)\n", mark.version,
                (unsigned)mark.build, FIRMWARE_VERSION, (unsigned)FW_BUILD);
  return nullptr;
}

// Returns nullptr when the new image is written, verified and selected.
static const char *download(const char *url, uint8_t *buf) {
  const esp_partition_t *slot = esp_ota_get_next_update_partition(nullptr);
  if (!slot || slot == esp_ota_get_running_partition()) {
    return "no second slot: update over USB once";
  }
  char finalUrl[512];
  char hostHeader[112];
  const char *err = nullptr;
  if (!prepareUrl(url, finalUrl, sizeof(finalUrl), hostHeader, sizeof(hostHeader), &err)) return err;

  esp_http_client_config_t cfg = {};
  cfg.url = finalUrl;
  cfg.timeout_ms = OTA_READ_TIMEOUT_MS;
  cfg.crt_bundle_attach = esp_crt_bundle_attach;
  esp_http_client_handle_t http = esp_http_client_init(&cfg);
  if (!http) return "out of memory";
  if (hostHeader[0]) esp_http_client_set_header(http, "Host", hostHeader);
  esp_http_client_set_header(http, "Accept-Encoding", "identity");
  esp_http_client_set_header(http, "X-Firmware-Version", FIRMWARE_VERSION);

  esp_ota_handle_t ota = 0;
  bool begun = false;
  do {
    if (esp_http_client_open(http, 0) != ESP_OK) {
      err = "cannot connect";
      break;
    }
    const int64_t total = esp_http_client_fetch_headers(http);
    const int status = esp_http_client_get_status_code(http);
    if (status != 200) {  // redirects are not followed
      Serial.printf("[ota] HTTP %d\n", status);
      err = "server did not answer 200";
      break;
    }
    if (total <= (int64_t)kHeadBytes) {
      err = "no usable Content-Length";
      break;
    }
    if (total > (int64_t)slot->size) {
      err = "image larger than the slot";
      break;
    }

    int64_t done = 0;
    const uint32_t startMs = millis();
    while (done < total) {
      size_t have = 0;
      const size_t want =
          total - done < (int64_t)OTA_CHUNK_BYTES ? (size_t)(total - done) : OTA_CHUNK_BYTES;
      while (have < want) {
        int r = esp_http_client_read(http, (char *)buf + have, (int)(want - have));
        if (r <= 0) break;
        have += (size_t)r;
      }
      if (have < want) {
        err = "download interrupted";
        break;
      }
      if (millis() - startMs > OTA_TOTAL_TIMEOUT_MS) {
        err = "download too slow";
        break;
      }
      if (!begun) {
        // First chunk: nothing is erased before the image is known to be ours.
        err = checkHead(buf);
        if (err) break;
        if (esp_ota_begin(slot, OTA_WITH_SEQUENTIAL_WRITES, &ota) != ESP_OK) {
          err = "cannot open the update slot";
          break;
        }
        begun = true;
      }
      if (esp_ota_write(ota, buf, want) != ESP_OK) {
        err = "flash write failed";
        break;
      }
      done += want;
      gOtaPercent = (uint8_t)(done * 100 / total);
      delay(2);
    }
  } while (false);
  esp_http_client_close(http);
  esp_http_client_cleanup(http);

  if (err) {
    if (begun) esp_ota_abort(ota);
    return err;
  }
  // Checks the image's own SHA-256.
  if (esp_ota_end(ota) != ESP_OK) return "image failed its checksum";
  if (esp_ota_set_boot_partition(slot) != ESP_OK) return "cannot select the new image";
  return nullptr;
}

void otaRun() {
  char *url = gUrl;
  gUrl = nullptr;
  if (!url) return;
  if (otaOnProbation()) {
    // The other slot holds the version to fall back to: do not overwrite it.
    setLast("refused: the running version is not confirmed yet");
    free(url);
    return;
  }
  // The decoder is idle and its 48 KB buffer free once the slot is claimed.
  animInvalidateReady();
  if (!animBeginBuild()) {
    setLast("refused: busy");
    free(url);
    return;
  }
  const uint8_t previousState = gLinkStatus.wifiState;
  gOtaPercent = 0;
  gLinkStatus.wifiState = TL_WIFI_UPDATING;
  Serial.printf("[ota] downloading %s\n", url);
  delay(600);  // let the SAMD51's status poll see it before flash erases stall the link
  const char *err = download(url, animWebpBuffer());
  free(url);
  animAbortBuild();
  if (!err) plannedRestart("update installed");
  gLinkStatus.wifiState = previousState;
  char line[sizeof(gLast)];
  snprintf(line, sizeof(line), "failed: %s", err);
  setLast(line);
}

// ---- probation ----
static int8_t gProbation = -1;  // -1 = not read yet

bool otaOnProbation() {
  if (gProbation < 0) {
    esp_ota_img_states_t state;
    gProbation = esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
                         state == ESP_OTA_IMG_PENDING_VERIFY
                     ? 1
                     : 0;
  }
  return gProbation == 1;
}

void otaService(bool serverOk, bool samdOk) {
  if (!otaOnProbation()) return;
#ifdef OTA_TEST_CRASH
  // build_release.py --crash-test: an update that dies before it is confirmed.
  if (millis() > 10000u) abort();
#endif
  if (serverOk && samdOk && millis() > OTA_CONFIRM_MIN_MS) {
    if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
      gProbation = 0;
      setLast("update confirmed");
    }
    return;
  }
  if (millis() > OTA_CONFIRM_TIMEOUT_MS) {
    Serial.printf("[ota] not confirmed (server %d, SAMD51 %d): going back to the previous version\n",
                  serverOk, samdOk);
    Serial.flush();
    gLinkStatus.wifiState = TL_WIFI_RESTARTING;
    delay(700);
    esp_ota_mark_app_invalid_rollback_and_reboot();
    gProbation = 0;  // only reached if there is nothing to go back to
    setLast("cannot go back: no previous version");
  }
}

int otaBuildJson(char *out, size_t cap) {
  const esp_partition_t *run = esp_ota_get_running_partition();
  const bool twoSlots = esp_ota_get_next_update_partition(nullptr) != run &&
                        esp_ota_get_next_update_partition(nullptr) != nullptr;
  return snprintf(out, cap,
                  "{\"build\":%u,\"slot\":\"%s\",\"ready\":%s,\"confirmed\":%s,"
                  "\"rolled_back\":%s,\"samd_image\":%u,\"last\":\"%s\"}",
                  (unsigned)FW_BUILD, run ? run->label : "?", twoSlots ? "true" : "false",
                  otaOnProbation() ? "false" : "true",
                  esp_ota_get_last_invalid_partition() ? "true" : "false",
                  (unsigned)samdImageSize(), gLast);
}
