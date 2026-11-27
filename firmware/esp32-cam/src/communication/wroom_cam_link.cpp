#include "communication/wroom_cam_link.h"
#include "app_config.h"
#include "core/logger.h"
#include "network/wifi_manager.h"
#include <WiFi.h>
#include <WiFiClient.h>
#include <HTTPClient.h>
#include <WiFiUdp.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <mbedtls/md.h>
#include <FS.h>
#include <SPIFFS.h>

#if BOARD_HAS_CAMERA
#include "camera/camera_manager.h"
#include <esp_camera.h>
#endif

#if defined(SYSTEM_MODE_WROOM_CAM)
static uint32_t s_sent_count = 0;
static uint32_t s_fail_count = 0;
static uint32_t s_spoof_blocked = 0;
static uint32_t s_tx_seq = 1;
static uint32_t s_last_espnow_seq = 0;
static uint32_t s_last_rx_seq_wroom = 0;
static uint32_t s_last_rx_seq_other = 0;
static QueueHandle_t s_link_queue = nullptr;

static bool s_espnow_ready = false;
static uint32_t s_last_err_bcast_ms = 0;
static const uint8_t BROADCAST_MAC[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
static const size_t ESPNOW_IMG_CHUNK = 220;
static const size_t MAX_SUPER_JPG_BYTES = 32768;

enum EspNowMsgType : uint8_t {
  ESPNOW_EVENT     = 1,
  ESPNOW_IMG_START = 2,
  ESPNOW_IMG_DATA  = 3,
  ESPNOW_IMG_END   = 4
};

struct __attribute__((packed)) EspNowEventPkt {
  uint8_t msg_type;   // ESPNOW_EVENT
  uint8_t event_type; // EventType or 250 = ERR_NO_WIFI
  int32_t value;
  uint32_t time_ms;
  char src[12];
  uint32_t seq;
  uint8_t hmac8[8];
};

static void computeClusterHmac8(const uint8_t* data, size_t len, uint8_t out8[8]) {
  uint8_t full[32] = {0};
  const char* key = SECRET_CLUSTER_HMAC_KEY;
  mbedtls_md_context_t ctx;
  mbedtls_md_init(&ctx);
  if (mbedtls_md_setup(&ctx, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1) == 0) {
    mbedtls_md_hmac_starts(&ctx, (const unsigned char*)key, strlen(key));
    mbedtls_md_hmac_update(&ctx, data, len);
    mbedtls_md_hmac_finish(&ctx, full);
  }
  mbedtls_md_free(&ctx);
  memcpy(out8, full, 8);
}

void computeClusterHmacHex(const char* msg, char out_hex[17]) {
  uint8_t h8[8] = {0};
  computeClusterHmac8((const uint8_t*)msg, strlen(msg), h8);
  for (int i = 0; i < 8; i++) {
    snprintf(out_hex + (i * 2), 3, "%02x", h8[i]);
  }
  out_hex[16] = '\0';
}

bool verifyClusterEventAuth(const char* event_name, const char* src, uint32_t seq, const char* sig_hex) {
  if (!event_name || !src || !sig_hex || strlen(sig_hex) != 16 || seq == 0) {
    s_spoof_blocked++;
    return false;
  }
  char canonical[96];
  snprintf(canonical, sizeof(canonical), "%s|%s|%u", event_name, src, (unsigned int)seq);
  char expected[17];
  computeClusterHmacHex(canonical, expected);

  uint8_t diff = 0;
  for (int i = 0; i < 16; i++) {
    char c = sig_hex[i];
    if (c >= 'A' && c <= 'F') c = (char)(c - 'A' + 'a');
    diff |= (uint8_t)(c ^ expected[i]);
  }
  if (diff != 0) {
    s_spoof_blocked++;
    return false;
  }
  bool is_wroom = (strncmp(src, "WROOM", 5) == 0 || strncmp(src, "REED", 4) == 0 || strncmp(src, "PIR", 3) == 0);
  uint32_t& last_seq = is_wroom ? s_last_rx_seq_wroom : s_last_rx_seq_other;
  if (seq <= last_seq) {
    s_spoof_blocked++;
    return false;
  }
  last_seq = seq;
  return true;
}

uint32_t getSpoofBlockedCount() {
  return s_spoof_blocked;
}

struct __attribute__((packed)) EspNowImgStartPkt {
  uint8_t msg_type; // ESPNOW_IMG_START
  uint32_t total_len;
  uint16_t total_chunks;
};

struct __attribute__((packed)) EspNowImgDataPkt {
  uint8_t msg_type; // ESPNOW_IMG_DATA
  uint16_t chunk_idx;
  uint8_t data_len;
  uint8_t data[ESPNOW_IMG_CHUNK];
};

struct __attribute__((packed)) EspNowImgEndPkt {
  uint8_t msg_type; // ESPNOW_IMG_END
  uint32_t total_len;
};

static volatile bool s_peer_no_wifi_rx = false;

#if BOARD_HAS_CAMERA
static volatile bool s_espnow_door_open_rx = false;
static volatile bool s_espnow_door_closed_rx = false;
static volatile bool s_espnow_motion_rx = false;
static bool s_door_snap_pending = false;
static uint32_t s_door_snap_due_ms = 0;
static bool s_auto_standby_pending = false;
static uint32_t s_auto_standby_due_ms = 0;
static volatile bool s_wroom_available = false;
static uint32_t s_last_wroom_seen_ms = 0;
static uint32_t s_last_wroom_probe_ms = 0;
static QueueHandle_t s_log_fwd_queue = nullptr;
#else
static bool s_wroom_spiffs_ready = false;
static uint8_t* s_rx_img_buf = nullptr;
static size_t s_rx_expected_len = 0;
static size_t s_rx_written_len = 0;
static volatile bool s_rx_img_ready = false;
#endif

static void onEspNowRecv(const uint8_t* mac, const uint8_t* data, int len) {
  (void)mac;
  if (!data || len < 1) return;
  uint8_t msg_type = data[0];

  if (msg_type == ESPNOW_EVENT && len >= (int)sizeof(EspNowEventPkt)) {
    const EspNowEventPkt* pkt = (const EspNowEventPkt*)data;
    uint8_t expected8[8];
    computeClusterHmac8((const uint8_t*)pkt, offsetof(EspNowEventPkt, hmac8), expected8);
    uint8_t diff = 0;
    for (int i = 0; i < 8; i++) diff |= (uint8_t)(expected8[i] ^ pkt->hmac8[i]);
    if (diff != 0 || pkt->seq == 0 || pkt->seq <= s_last_espnow_seq) {
      s_spoof_blocked++;
      return;
    }
    s_last_espnow_seq = pkt->seq;
#if BOARD_HAS_CAMERA
    notifyWroomPeerSeen();
#endif
    if (pkt->event_type == 250) {
      s_peer_no_wifi_rx = true;
      return;
    }
#if BOARD_HAS_CAMERA
    if (pkt->event_type == (uint8_t)EVENT_DOOR_OPEN) {
      s_espnow_door_open_rx = true;
    } else if (pkt->event_type == (uint8_t)EVENT_DOOR_CLOSED) {
      s_espnow_door_closed_rx = true;
    } else if (pkt->event_type == (uint8_t)EVENT_MOTION_START) {
      s_espnow_motion_rx = true;
    }
#endif
  }
#if !BOARD_HAS_CAMERA
  else if (msg_type == ESPNOW_IMG_START && len >= (int)sizeof(EspNowImgStartPkt)) {
    const EspNowImgStartPkt* pkt = (const EspNowImgStartPkt*)data;
    if (pkt->total_len > 0 && pkt->total_len <= MAX_SUPER_JPG_BYTES) {
      if (!s_rx_img_buf) s_rx_img_buf = (uint8_t*)malloc(MAX_SUPER_JPG_BYTES);
      if (s_rx_img_buf) {
        s_rx_expected_len = pkt->total_len;
        s_rx_written_len = 0;
        s_rx_img_ready = false;
      }
    }
  } else if (msg_type == ESPNOW_IMG_DATA && len >= 4) {
    const EspNowImgDataPkt* pkt = (const EspNowImgDataPkt*)data;
    if (s_rx_img_buf && pkt->data_len <= ESPNOW_IMG_CHUNK) {
      size_t offset = (size_t)pkt->chunk_idx * ESPNOW_IMG_CHUNK;
      if (offset + pkt->data_len <= MAX_SUPER_JPG_BYTES) {
        memcpy(s_rx_img_buf + offset, pkt->data, pkt->data_len);
        if (offset + pkt->data_len > s_rx_written_len) {
          s_rx_written_len = offset + pkt->data_len;
        }
      }
    }
  } else if (msg_type == ESPNOW_IMG_END && len >= (int)sizeof(EspNowImgEndPkt)) {
    const EspNowImgEndPkt* pkt = (const EspNowImgEndPkt*)data;
    if (s_rx_img_buf && s_rx_written_len >= pkt->total_len && pkt->total_len > 0) {
      s_rx_expected_len = pkt->total_len;
      s_rx_img_ready = true;
    }
  }
#endif
}

static bool ensureEspNowInit() {
  if (s_espnow_ready) return true;
  if (esp_now_init() != ESP_OK) {
    logError("ESPNOW", "esp_now_init failed");
    return false;
  }
  esp_now_register_recv_cb(onEspNowRecv);

  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, BROADCAST_MAC, 6);
  peer.channel = 0;
  peer.encrypt = false;
  if (!esp_now_is_peer_exist(BROADCAST_MAC)) {
    esp_now_add_peer(&peer);
  }
  s_espnow_ready = true;
  logInfo("ESPNOW", "ESP-NOW broadcast link initialized");
  return true;
}

static bool sendEspNowEvent(uint8_t ev_type, const char* src, int32_t val) {
  if (!ensureEspNowInit()) return false;
  EspNowEventPkt pkt = {};
  pkt.msg_type = ESPNOW_EVENT;
  pkt.event_type = ev_type;
  pkt.value = val;
  pkt.time_ms = millis();
  snprintf(pkt.src, sizeof(pkt.src), "%s", src ? src : "NODE");
  pkt.seq = ++s_tx_seq;
  computeClusterHmac8((const uint8_t*)&pkt, offsetof(EspNowEventPkt, hmac8), pkt.hmac8);
  return (esp_now_send(BROADCAST_MAC, (const uint8_t*)&pkt, sizeof(pkt)) == ESP_OK);
}

#if !BOARD_HAS_CAMERA
bool saveDoorImageToSpiffs(const uint8_t* data, size_t len) {
  if (!data || len == 0) return false;
  if (!s_wroom_spiffs_ready) {
    s_wroom_spiffs_ready = SPIFFS.begin(true);
  }
  if (!s_wroom_spiffs_ready) return false;

  if (SPIFFS.exists("/door_last.jpg")) {
    SPIFFS.remove("/door_prev.jpg");
    SPIFFS.rename("/door_last.jpg", "/door_prev.jpg");
  }
  File f = SPIFFS.open("/door_last.jpg", FILE_WRITE);
  if (!f) return false;
  size_t written = f.write(data, len);
  f.close();
  logInfo("WROOM", "Saved 1.2s door image to SPIFFS (/door_last.jpg, %u bytes)", (unsigned)written);
  return (written == len);
}

static void wroomLinkWorkerTask(void* param) {
  Event ev;
  for (;;) {
    if (xQueueReceive(s_link_queue, &ev, portMAX_DELAY) == pdTRUE) {
      sendEventToPeer(ev);
    }
  }
}

static void onLocalEvent(const Event& event) {
  if (event.type == EVENT_DOOR_OPEN || event.type == EVENT_DOOR_CLOSED || event.type == EVENT_MOTION_START) {
    if (s_link_queue) {
      xQueueSend(s_link_queue, &event, 0);
    }
  }
}
#else
bool saveDoorImageToSpiffs(const uint8_t*, size_t) { return false; }

void scheduleDoorCapture1200ms() {
  s_door_snap_due_ms = millis() + 1200;
  s_door_snap_pending = true;
}

void scheduleAutoStandby(uint32_t delay_ms) {
  s_auto_standby_due_ms = millis() + delay_ms;
  s_auto_standby_pending = true;
}

void cancelAutoStandby() {
  s_auto_standby_pending = false;
}

void notifyWroomPeerSeen() {
  s_last_wroom_seen_ms = millis();
  s_wroom_available = true;
}

bool isWroomPeerAvailable() {
  return s_wroom_available;
}

static void camLogFwdTask(void* param) {
  (void)param;
  char line[192];
  for (;;) {
    if (xQueueReceive(s_log_fwd_queue, line, portMAX_DELAY) == pdTRUE) {
      bool sent = false;
      if (s_wroom_available && isWiFiConnected()) {
        WiFiClient client;
        HTTPClient http;
        char url[96];
        snprintf(url, sizeof(url), "http://%s:%d/api/v1/logs/append", CFG_PEER_WROOM_IP, CFG_HTTP_PORT);
        http.setTimeout(500);
        if (http.begin(client, url)) {
          http.addHeader("Content-Type", "text/plain");
          http.addHeader("X-Cluster-Key", SECRET_CLUSTER_HMAC_KEY);
          int code = http.POST((uint8_t*)line, strlen(line));
          http.end();
          if (code == HTTP_CODE_OK) {
            sent = true;
          }
        }
      }
      if (!sent) {
        s_wroom_available = false;
        appendRawLogLineToSpiffs(line);
      }
    }
  }
}

void queueLogForWroomSpiffs(const char* line) {
  if (!line) return;
  if (!s_log_fwd_queue || !s_wroom_available) {
    appendRawLogLineToSpiffs(line);
    return;
  }
  char item[192];
  snprintf(item, sizeof(item), "%s", line);
  if (xQueueSend(s_log_fwd_queue, item, 0) != pdTRUE) {
    appendRawLogLineToSpiffs(line);
  }
}

bool fetchWroomSpiffsLogs(char* out, size_t max_len) {
  if (!out || max_len == 0 || !s_wroom_available || !isWiFiConnected()) return false;
  WiFiClient client;
  HTTPClient http;
  char url[96];
  snprintf(url, sizeof(url), "http://%s:%d/logs", CFG_PEER_WROOM_IP, CFG_HTTP_PORT);
  http.setTimeout(700);
  if (!http.begin(client, url)) return false;
  http.addHeader("X-Cluster-Key", SECRET_CLUSTER_HMAC_KEY);
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    http.end();
    return false;
  }
  String payload = http.getString();
  http.end();
  if (payload.length() == 0) return false;
  size_t copy_len = payload.length();
  if (copy_len >= max_len) copy_len = max_len - 1;
  memcpy(out, payload.c_str(), copy_len);
  out[copy_len] = '\0';
  return true;
}

static void sendSuperCompressedImageToWroom(const uint8_t* jpg, size_t len) {
  if (!jpg || len == 0 || len > MAX_SUPER_JPG_BYTES) return;

  if (isWiFiConnected()) {
    WiFiClient client;
    HTTPClient http;
    char url[96];
    snprintf(url, sizeof(url), "http://%s:%d/api/v1/image", CFG_PEER_WROOM_IP, CFG_HTTP_PORT);
    http.setTimeout(1500);
    if (http.begin(client, url)) {
      http.addHeader("Content-Type", "image/jpeg");
      http.addHeader("X-Cluster-Key", SECRET_CLUSTER_HMAC_KEY);
      int code = http.POST((uint8_t*)jpg, len);
      http.end();
      if (code == HTTP_CODE_OK) {
        logInfo("LINK", "Sent 1.2s compressed image (%u bytes) to WROOM via Wi-Fi", (unsigned)len);
        return;
      }
    }
  }

  // Fallback or Wi-Fi unavailable: send over ESP-NOW chunks
  if (!ensureEspNowInit()) return;
  uint16_t total_chunks = (uint16_t)((len + ESPNOW_IMG_CHUNK - 1) / ESPNOW_IMG_CHUNK);
  EspNowImgStartPkt start_pkt = { ESPNOW_IMG_START, (uint32_t)len, total_chunks };
  esp_now_send(BROADCAST_MAC, (const uint8_t*)&start_pkt, sizeof(start_pkt));
  delay(4);

  for (uint16_t idx = 0; idx < total_chunks; idx++) {
    size_t offset = (size_t)idx * ESPNOW_IMG_CHUNK;
    size_t clen = len - offset;
    if (clen > ESPNOW_IMG_CHUNK) clen = ESPNOW_IMG_CHUNK;
    EspNowImgDataPkt dpkt = {};
    dpkt.msg_type = ESPNOW_IMG_DATA;
    dpkt.chunk_idx = idx;
    dpkt.data_len = (uint8_t)clen;
    memcpy(dpkt.data, jpg + offset, clen);
    esp_now_send(BROADCAST_MAC, (const uint8_t*)&dpkt, 4 + clen);
    delay(4);
  }

  EspNowImgEndPkt end_pkt = { ESPNOW_IMG_END, (uint32_t)len };
  esp_now_send(BROADCAST_MAC, (const uint8_t*)&end_pkt, sizeof(end_pkt));
  logInfo("ESPNOW", "Sent 1.2s compressed image (%u bytes, %u chunks) to WROOM", (unsigned)len, (unsigned)total_chunks);
}

static void captureAndSend1200msFrame() {
  if (!isCameraSensorActive() || !isCameraReady()) return;
  if (!takeCameraMutex(500)) return;

  sensor_t* s = esp_camera_sensor_get();
  framesize_t orig_fs = FRAMESIZE_SVGA;
  int orig_q = 12;
  if (s) {
    orig_fs = s->status.framesize;
    orig_q = s->status.quality;
    s->set_framesize(s, FRAMESIZE_QVGA);
    s->set_quality(s, 42);
  }

  // Flush 1 stale frame and grab super-compressed QVGA JPEG
  camera_fb_t* flush_fb = esp_camera_fb_get();
  if (flush_fb) esp_camera_fb_return(flush_fb);
  camera_fb_t* fb = esp_camera_fb_get();

  uint8_t* copy_buf = nullptr;
  size_t copy_len = 0;
  if (fb && fb->len > 0 && fb->len <= MAX_SUPER_JPG_BYTES) {
    copy_buf = (uint8_t*)malloc(fb->len);
    if (copy_buf) {
      memcpy(copy_buf, fb->buf, fb->len);
      copy_len = fb->len;
    }
  }
  if (fb) esp_camera_fb_return(fb);

  if (s) {
    s->set_framesize(s, orig_fs);
    s->set_quality(s, orig_q);
  }
  giveCameraMutex();

  if (copy_buf && copy_len > 0) {
    sendSuperCompressedImageToWroom(copy_buf, copy_len);
    free(copy_buf);
  }
}
#endif

void initWroomCamLink() {
#if !BOARD_HAS_CAMERA
  s_wroom_spiffs_ready = SPIFFS.begin(true);
  s_link_queue = xQueueCreate(16, sizeof(Event));
  if (s_link_queue) {
    xTaskCreatePinnedToCore(wroomLinkWorkerTask, "wroom_link", 4096, nullptr, 3, nullptr, 0);
  }
  registerEventSubscriber(onLocalEvent);
  logInfo("LINK", "WROOM -> CAM Async Link active (Wi-Fi + ESP-NOW fallback, SPIFFS=%s)",
          s_wroom_spiffs_ready ? "OK" : "ERR");
#else
  logInfo("LINK", "CAM <- WROOM Inter-device Link ready (Wi-Fi + ESP-NOW fallback)");
  s_log_fwd_queue = xQueueCreate(16, 192);
  if (s_log_fwd_queue) {
    xTaskCreatePinnedToCore(camLogFwdTask, "cam_log_fwd", 4096, nullptr, 1, nullptr, 0);
  }
#endif
}

void updateWroomCamLink() {
  if (s_peer_no_wifi_rx) {
    s_peer_no_wifi_rx = false;
    logWarn("ESPNOW", "Peer reported ERR_NO_WIFI -> ESP-NOW peer communication active");
    postEvent(EVENT_CUSTOM, "ESPNOW", 250, "ERR_NO_WIFI");
  }

  if (isWifiFallbackActive()) {
    ensureEspNowInit();
    uint32_t now = millis();
    if (now - s_last_err_bcast_ms >= 15000) {
      s_last_err_bcast_ms = now;
      sendEspNowEvent(250, CFG_DEVICE_ID, 0); // ERR_NO_WIFI heartbeat
    }
  }

#if BOARD_HAS_CAMERA
  uint32_t link_now = millis();
  if (link_now - s_last_wroom_probe_ms >= 5000) {
    s_last_wroom_probe_ms = link_now;
    if (isWiFiConnected()) {
      if ((link_now - s_last_wroom_seen_ms) >= 4500 || !s_wroom_available) {
        WiFiClient probe;
        if (probe.connect(CFG_PEER_WROOM_IP, CFG_HTTP_PORT, 350)) {
          probe.print("GET /ping HTTP/1.0\r\n\r\n");
          probe.stop();
          notifyWroomPeerSeen();
        } else if (link_now > 10000 && (s_last_wroom_seen_ms == 0 || (link_now - s_last_wroom_seen_ms) > 12000)) {
          s_wroom_available = false;
        }
      }
    } else if (link_now > 12000 && (s_last_wroom_seen_ms == 0 || (link_now - s_last_wroom_seen_ms) > 15000)) {
      s_wroom_available = false;
    }
  }

  // Force camera awake whenever WROOM is unavailable
  if (!s_wroom_available && link_now > 4000) {
    s_auto_standby_pending = false;
    if (!isCameraSensorActive()) {
      requestCameraWakeAsync();
    }
  }

  if (s_espnow_door_open_rx) {
    s_espnow_door_open_rx = false;
    setCameraSensorActive(true);
    scheduleDoorCapture1200ms();
    scheduleAutoStandby(30000);
    postEvent(EVENT_DOOR_OPEN, "ESPNOW");
  }
  if (s_espnow_motion_rx) {
    s_espnow_motion_rx = false;
    postEvent(EVENT_MOTION_START, "ESPNOW");
  }
  if (s_espnow_door_closed_rx) {
    s_espnow_door_closed_rx = false;
    if (s_auto_standby_pending) {
      scheduleAutoStandby(8000);
    }
    postEvent(EVENT_DOOR_CLOSED, "ESPNOW");
  }
  if (s_door_snap_pending && (int32_t)(millis() - s_door_snap_due_ms) >= 0) {
    s_door_snap_pending = false;
    captureAndSend1200msFrame();
  }
  if (s_auto_standby_pending && (int32_t)(millis() - s_auto_standby_due_ms) >= 0) {
    s_auto_standby_pending = false;
    setCameraSensorActive(false);
    logInfo("CAM", "Auto-standby: returned camera to low-power mode");
  }
#else
  if (s_rx_img_ready && s_rx_img_buf && s_rx_expected_len > 0) {
    s_rx_img_ready = false;
    saveDoorImageToSpiffs(s_rx_img_buf, s_rx_expected_len);
  }
#endif
}

bool sendEventToPeer(const Event& event) {
  if (!isWiFiConnected()) {
    bool ok = sendEspNowEvent((uint8_t)event.type, event.source, event.value);
    if (ok) s_sent_count++; else s_fail_count++;
    return ok;
  }

#if !BOARD_HAS_CAMERA
  // Temporarily disable modem-sleep during burst for <15ms direct TCP trigger
  esp_wifi_set_ps(WIFI_PS_NONE);
#endif

  const char* ev_name = getEventTypeName(event.type);
  uint32_t seq = ++s_tx_seq;
  char canonical[96];
  snprintf(canonical, sizeof(canonical), "%s|%s|%u", ev_name, event.source, (unsigned int)seq);
  char sig_hex[17];
  computeClusterHmacHex(canonical, sig_hex);

  char payload[224];
  int plen = snprintf(payload, sizeof(payload),
                      "{\"event\":\"%s\",\"src\":\"%s\",\"val\":%d,\"time_ms\":%u,\"seq\":%u,\"sig\":\"%s\"}",
                      ev_name,
                      event.source,
                      (int)event.value,
                      (unsigned int)event.timestamp_ms,
                      (unsigned int)seq,
                      sig_hex);

  // Send 1-packet UDP fast-notify to LAN server (:5055) immediately
  WiFiUDP udp;
  if (udp.beginPacket(IPAddress(255, 255, 255, 255), 5055) == 1) {
    udp.write((const uint8_t*)payload, plen);
    udp.endPacket();
  }

  // Direct TCP socket with TCP_NODELAY to CAM /api/v1/event (faster than HTTPClient)
  WiFiClient client;
  client.setTimeout(CFG_LINK_TIMEOUT_MS);
  bool ok = false;
  if (client.connect(CFG_PEER_CAM_IP, CFG_HTTP_PORT)) {
    client.setNoDelay(true);
    char hdr[192];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "POST /api/v1/event HTTP/1.1\r\n"
                        "Host: %s\r\n"
                        "Content-Type: application/json\r\n"
                        "Content-Length: %d\r\n"
                        "Connection: close\r\n\r\n",
                        CFG_PEER_CAM_IP, plen);
    client.write((const uint8_t*)hdr, hlen);
    client.write((const uint8_t*)payload, plen);
    client.flush();
    uint32_t wait_start = millis();
    while (client.connected() && !client.available() && (millis() - wait_start < 400)) {
      delay(1);
    }
    if (client.available()) {
      String status_line = client.readStringUntil('\n');
      ok = (status_line.indexOf("200") >= 0);
    }
    client.stop();
  }

#if !BOARD_HAS_CAMERA
  esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
#endif

  if (ok) {
    s_sent_count++;
    return true;
  }
  s_fail_count++;
  return sendEspNowEvent((uint8_t)event.type, event.source, event.value);
}

void getLinkDiagnosticsJson(char* buf, size_t max_len) {
#if BOARD_HAS_CAMERA
  snprintf(buf, max_len,
           "\"peer_link\":{\"sent\":%u,\"failed\":%u,\"espnow\":%s,\"wroom_online\":%s,\"log_target\":\"%s\",\"hmac_enforced\":true,\"spoof_blocked\":%u}",
           (unsigned int)s_sent_count, (unsigned int)s_fail_count,
           s_espnow_ready ? "true" : "false",
           s_wroom_available ? "true" : "false",
           s_wroom_available ? "WROOM_SPIFFS" : "CAM_SPIFFS",
           (unsigned int)s_spoof_blocked);
#else
  snprintf(buf, max_len,
           "\"peer_link\":{\"sent\":%u,\"failed\":%u,\"espnow\":%s,\"wroom_online\":true,\"log_target\":\"WROOM_SPIFFS\",\"hmac_enforced\":true,\"spoof_blocked\":%u}",
           (unsigned int)s_sent_count, (unsigned int)s_fail_count,
           s_espnow_ready ? "true" : "false",
           (unsigned int)s_spoof_blocked);
#endif
}

#else

void initWroomCamLink() {}
void updateWroomCamLink() {}
bool sendEventToPeer(const Event&) { return false; }
void scheduleDoorCapture1200ms() {}
bool saveDoorImageToSpiffs(const uint8_t*, size_t) { return false; }
bool isWroomPeerAvailable() { return false; }
void notifyWroomPeerSeen() {}
void queueLogForWroomSpiffs(const char* line) { appendRawLogLineToSpiffs(line); }
bool fetchWroomSpiffsLogs(char*, size_t) { return false; }
void computeClusterHmacHex(const char*, char out_hex[17]) { out_hex[0] = '\0'; }
bool verifyClusterEventAuth(const char*, const char*, uint32_t, const char*) { return true; }
uint32_t getSpoofBlockedCount() { return 0; }
void getLinkDiagnosticsJson(char* buf, size_t max_len) {
  snprintf(buf, max_len, "\"peer_link\":{\"enabled\":false}");
}

#endif
