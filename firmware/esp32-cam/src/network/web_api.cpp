#include "network/web_api.h"
#include "network/wifi_manager.h"
#include "core/events.h"
#include "core/logger.h"
#include "core/system.h"
#include "sensors/reed.h"
#include "sensors/pir.h"
#include "camera/camera_manager.h"
#include "camera/streaming.h"
#include "camera/cooling.h"
#include "communication/wroom_cam_link.h"
#include "app_config.h"

#include <esp_http_server.h>
#include <esp_task_wdt.h>
#include <ArduinoOTA.h>
#include <FS.h>
#include <SPIFFS.h>

static httpd_handle_t s_httpd = NULL;
static uint8_t s_flash_level = 0;
static bool s_flash_inited = false;
static bool s_ota_locked = false;
static bool s_ota_started = false;

void setFlashBrightness(uint8_t level) {
#if HAS_CAMERA_FEATURE && (PIN_FLASH_LED >= 0)
  s_flash_level = level;
  if (s_flash_level > 0) {
    if (!s_flash_inited) {
      ledcSetup(7, 5000, 8); // Channel 7, Timer 3
      ledcAttachPin(PIN_FLASH_LED, 7);
      s_flash_inited = true;
    }
    ledcWrite(7, s_flash_level);
  } else {
    if (s_flash_inited) {
      ledcWrite(7, 0);
    } else {
      pinMode(PIN_FLASH_LED, OUTPUT);
      digitalWrite(PIN_FLASH_LED, LOW);
    }
  }
#endif
}

uint8_t getFlashBrightness() {
  return s_flash_level;
}

static bool constTimeEq(const char* a, const char* b) {
  if (!a || !b) return false;
  size_t la = strlen(a);
  size_t lb = strlen(b);
  size_t max_len = (la > lb) ? la : lb;
  uint8_t diff = (uint8_t)(la ^ lb);
  for (size_t i = 0; i < max_len; i++) {
    uint8_t ca = (i < la) ? (uint8_t)a[i] : 0;
    uint8_t cb = (i < lb) ? (uint8_t)b[i] : 0;
    diff |= (uint8_t)(ca ^ cb);
  }
  return diff == 0;
}

static bool verifyClusterHeaderOrQuery(httpd_req_t* req) {
  char hdr[128] = {0};
  if (httpd_req_get_hdr_value_str(req, "X-Cluster-Key", hdr, sizeof(hdr)) == ESP_OK) {
    if (constTimeEq(hdr, SECRET_CLUSTER_HMAC_KEY)) {
      return true;
    }
  }
  size_t qlen = httpd_req_get_url_query_len(req) + 1;
  if (qlen > 1 && qlen < 512) {
    char qbuf[512];
    if (httpd_req_get_url_query_str(req, qbuf, qlen) == ESP_OK) {
      char qval[128] = {0};
      if (httpd_query_key_value(qbuf, "k", qval, sizeof(qval)) == ESP_OK) {
        if (constTimeEq(qval, SECRET_CLUSTER_HMAC_KEY)) {
          return true;
        }
      }
    }
  }
  logWarn("SECURITY", "Blocked unauthorized Port 80 request: %s", req->uri);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_status(req, "401 Unauthorized");
  const char* msg = "{\"ok\":false,\"error\":\"Unauthorized: X-Cluster-Key required\"}";
  httpd_resp_send(req, msg, strlen(msg));
  return false;
}

static esp_err_t ping_handler(httpd_req_t* req) {
  httpd_resp_set_type(req, "text/plain");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  return httpd_resp_send(req, "ESP32-CAM OK", 12);
}

static esp_err_t reboot_handler(httpd_req_t* req) {
  if (!verifyClusterHeaderOrQuery(req)) return ESP_OK;
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_send(req, "Rebooting...", 12);
  requestReboot(400);
  return ESP_OK;
}

static esp_err_t status_handler(httpd_req_t* req) {
  notifyServerHeartbeat();
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

  static char sys_diag[352];
  getSystemDiagnosticsJson(sys_diag, sizeof(sys_diag));

  static char wifi_diag[512];
  getWiFiDiagnosticsJson(wifi_diag, sizeof(wifi_diag));

  static char reed_diag[128];
  getReedDiagnosticsJson(reed_diag, sizeof(reed_diag));

  static char pir_diag[128];
  getPirDiagnosticsJson(pir_diag, sizeof(pir_diag));

  static char link_diag[224];
  getLinkDiagnosticsJson(link_diag, sizeof(link_diag));

#if HAS_CAMERA_FEATURE
  static char cam_diag[256];
  getCameraDiagnosticsJson(cam_diag, sizeof(cam_diag));

  static char stream_diag[160];
  getStreamingDiagnosticsJson(stream_diag, sizeof(stream_diag));

  static char cool_diag[384];
  getCoolingDiagnostics(cool_diag, sizeof(cool_diag));

  sensor_t* s = esp_camera_sensor_get();
  static char buf[2560];
  int len = snprintf(buf, sizeof(buf),
    "{\"status\":\"ok\",\"schema\":1,\"fw_version\":\"%s\",\"device\":\"%s\",\"mode\":\"%s\",%s,%s,%s,%s,%s,%s,%s,%s,"
    "\"ota_locked\":%s,\"framesize\":%d,\"quality\":%d,\"flash\":%u}",
    FRAMEWORK_VERSION,
    CFG_DEVICE_ID,
    SYSTEM_MODE_NAME,
    sys_diag,
    wifi_diag,
    reed_diag,
    pir_diag,
    link_diag,
    cam_diag,
    stream_diag,
    cool_diag,
    s_ota_locked ? "true" : "false",
    s ? (int)s->status.framesize : -1,
    s ? (int)s->status.quality : -1,
    (unsigned int)s_flash_level);
#else
  static char buf[1536];
  int len = snprintf(buf, sizeof(buf),
    "{\"status\":\"ok\",\"schema\":1,\"fw_version\":\"%s\",\"device\":\"%s\",\"mode\":\"%s\",\"ota_locked\":%s,%s,%s,%s,%s,%s}",
    FRAMEWORK_VERSION,
    CFG_DEVICE_ID,
    SYSTEM_MODE_NAME,
    s_ota_locked ? "true" : "false",
    sys_diag,
    wifi_diag,
    reed_diag,
    pir_diag,
    link_diag);
#endif

  return httpd_resp_send(req, buf, len);
}

static esp_err_t events_handler(httpd_req_t* req) {
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  static char buf[2048];
  size_t len = getRecentEventsJson(buf, sizeof(buf));
  return httpd_resp_send(req, buf, len);
}

static esp_err_t parse_get_query(httpd_req_t* req, char** obuf) {
  size_t buf_len = httpd_req_get_url_query_len(req) + 1;
  if (buf_len > 1) {
    char* buf = (char*)malloc(buf_len);
    if (!buf) {
      httpd_resp_send_500(req);
      return ESP_FAIL;
    }
    if (httpd_req_get_url_query_str(req, buf, buf_len) == ESP_OK) {
      *obuf = buf;
      return ESP_OK;
    }
    free(buf);
  }
  httpd_resp_send_404(req);
  return ESP_FAIL;
}

static esp_err_t control_handler(httpd_req_t* req) {
  if (!verifyClusterHeaderOrQuery(req)) return ESP_OK;
  char* qbuf = NULL;
  char variable[32];
  char value[32];

  if (parse_get_query(req, &qbuf) != ESP_OK) return ESP_FAIL;
  if (httpd_query_key_value(qbuf, "var", variable, sizeof(variable)) != ESP_OK ||
      httpd_query_key_value(qbuf, "val", value, sizeof(value)) != ESP_OK) {
    free(qbuf);
    httpd_resp_send_404(req);
    return ESP_FAIL;
  }
  free(qbuf);

  int val = atoi(value);
  logInfo("HTTP", "Control request: %s = %d", variable, val);

  if (!strcmp(variable, "flash") || !strcmp(variable, "led_intensity")) {
    setFlashBrightness((uint8_t)val);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, "OK", 2);
  }

  if (!strcmp(variable, "txpower")) {
    setWiFiTxPower(val);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, "OK", 2);
  }

  if (!strcmp(variable, "wifi_proto")) {
    setWiFiProtocol(val);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, "OK", 2);
  }

  if (!strcmp(variable, "wifi_sim_mode")) {
    bool ok = setWiFiSimMode(val);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return ok ? httpd_resp_send(req, "OK", 2) : httpd_resp_send_500(req);
  }

  if (!strcmp(variable, "ota_lock")) {
    s_ota_locked = (val != 0);
    logWarn("SECURITY", "Wireless OTA Port 3232 %s", s_ota_locked ? "LOCKED" : "UNLOCKED");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, "OK", 2);
  }

  if (!strcmp(variable, "sim_deauth_attack")) {
    setSimulatedDeauthAttack(val != 0);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, "OK", 2);
  }

  if (!strcmp(variable, "espnow_sim_burst")) {
    Event ev;
    ev.type = EVENT_CUSTOM;
    ev.value = val;
    snprintf(ev.source, sizeof(ev.source), "ESPNOW_SIM");
    postEvent(EVENT_CUSTOM, "ESPNOW_SIM", val, "burst");
#if HAS_WROOM_CAM_LINK
    sendEventToPeer(ev);
#endif
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, "OK", 2);
  }

#if HAS_CAMERA_FEATURE
  if (!strcmp(variable, "fan_ref_temp")) {
    setCoolingReferenceTemp((float)val);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, "OK", 2);
  }

  if (!strcmp(variable, "fan_xga_thresh")) {
    setCoolingXgaThreshold((float)val);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, "OK", 2);
  }

  if (!strcmp(variable, "fan_freq")) {
    setCoolingPwmFrequency((uint32_t)val);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, "OK", 2);
  }

  if (!strcmp(variable, "fan_manual_pct")) {
    setCoolingManualDuty((int16_t)val);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, "OK", 2);
  }

  if (!strcmp(variable, "fan_standby_pct")) {
    setCoolingStandbyDuty((uint8_t)val);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, "OK", 2);
  }

  if (!strcmp(variable, "fan_min_pct")) {
    setCoolingMinDuty((uint8_t)val);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, "OK", 2);
  }

  if (!strcmp(variable, "fan_temp_step")) {
    setCoolingTempStep((float)val);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, "OK", 2);
  }

  if (!strcmp(variable, "fan_step_pct")) {
    setCoolingStepDuty((uint8_t)val);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, "OK", 2);
  }

  if (!strcmp(variable, "fan_ctrl_mode")) {
    setCoolingControlMode((uint8_t)val);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, "OK", 2);
  }

  if (!strcmp(variable, "fan_pid_target")) {
    setCoolingPidTargetTemp((float)val);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, "OK", 2);
  }

  if (!strcmp(variable, "fan_kick_ms")) {
    setCoolingKickstartMs((uint16_t)val);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, "OK", 2);
  }

  if (!strcmp(variable, "fan_thermal_throttle")) {
    setCoolingThermalThrottle(val != 0);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, "OK", 2);
  }

  if (!strcmp(variable, "fan_pct")) {
    setCoolingManualDuty((int16_t)val);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, "OK", 2);
  }

  if (!strcmp(variable, "cam_sensor")) {
    if (val == 0 && !isWroomPeerAvailable()) {
      setCameraSensorActive(true);
      httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
      httpd_resp_set_status(req, "409 Conflict");
      return httpd_resp_send(req, "WROOM unavailable - sleep mode blocked", 36);
    }
    bool ok = setCameraSensorActive(val != 0);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return ok ? httpd_resp_send(req, "OK", 2) : httpd_resp_send_500(req);
  }

  sensor_t* s = esp_camera_sensor_get();
  if (s) {
    int res = 0;
    bool handled = true;
    takeCameraMutex(1000);
    if (!strcmp(variable, "framesize")) {
      res = s->set_framesize(s, (framesize_t)val);
      if (res == 0) notifyResolutionChange((framesize_t)val);
    } else if (!strcmp(variable, "quality")) {
      res = s->set_quality(s, val);
    } else if (!strcmp(variable, "brightness")) {
      res = s->set_brightness(s, val);
    } else if (!strcmp(variable, "contrast")) {
      res = s->set_contrast(s, val);
    } else if (!strcmp(variable, "saturation")) {
      res = s->set_saturation(s, val);
    } else if (!strcmp(variable, "special_effect")) {
      res = s->set_special_effect(s, val);
    } else if (!strcmp(variable, "vflip")) {
      res = s->set_vflip(s, val);
    } else if (!strcmp(variable, "hmirror")) {
      res = s->set_hmirror(s, val);
    } else if (!strcmp(variable, "awb")) {
      res = s->set_whitebal(s, val);
    } else if (!strcmp(variable, "aec")) {
      res = s->set_exposure_ctrl(s, val);
    } else {
      handled = false;
    }
    giveCameraMutex();

    if (handled) {
      httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
      if (res != 0) {
        return httpd_resp_send_500(req);
      }
      return httpd_resp_send(req, "OK", 2);
    }
  }
#endif

  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  return httpd_resp_send(req, "OK", 2);
}

#if HAS_CAMERA_FEATURE
static esp_err_t capture_handler(httpd_req_t* req) {
  if (!verifyClusterHeaderOrQuery(req)) return ESP_OK;
  if (!isCameraSensorActive()) {
    setCameraSensorActive(true);
  }
  size_t max_cap = psramFound() ? 131072 : 32768;
  uint8_t* snap_buf = (uint8_t*)heap_caps_malloc(max_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!snap_buf) {
    snap_buf = (uint8_t*)malloc(32768);
    max_cap = 32768;
  }
  if (!snap_buf) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }

  size_t snap_len = 0;

  // Try fast copy from streaming staging buffer (<1ms, no camera mutex lock!)
  if (!copyLatestStreamFrame(snap_buf, max_cap, &snap_len)) {
    camera_fb_t* fb = captureSnapshotFb();
    if (!fb) {
      free(snap_buf);
      httpd_resp_send_500(req);
      return ESP_FAIL;
    }
    if (fb->len <= max_cap) {
      memcpy(snap_buf, fb->buf, fb->len);
      snap_len = fb->len;
    }
    returnSnapshotFb(fb);
  }

  if (snap_len == 0) {
    free(snap_buf);
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }

  httpd_resp_set_type(req, "image/jpeg");
  httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=capture.jpg");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

  // Chunked DRAM send
  size_t offset = 0;
  esp_err_t res = ESP_OK;
  while (offset < snap_len) {
    size_t chunk = snap_len - offset;
    if (chunk > 1460) chunk = 1460;
    res = httpd_resp_send_chunk(req, (const char*)(snap_buf + offset), chunk);
    if (res != ESP_OK) break;
    offset += chunk;
  }
  if (res == ESP_OK) {
    res = httpd_resp_send_chunk(req, NULL, 0);
  }
  free(snap_buf);
  return res;
}
#endif

static bool extractJsonStr(const char* json, const char* key, char* out, size_t max_len) {
  if (!json || !key || !out || max_len == 0) return false;
  char pattern[48];
  snprintf(pattern, sizeof(pattern), "\"%s\"", key);
  const char* p = strstr(json, pattern);
  if (!p) return false;
  p = strchr(p + strlen(pattern), ':');
  if (!p) return false;
  p = strchr(p, '"');
  if (!p) return false;
  p++;
  const char* end = strchr(p, '"');
  if (!end) return false;
  size_t len = (size_t)(end - p);
  if (len >= max_len) len = max_len - 1;
  memcpy(out, p, len);
  out[len] = '\0';
  return true;
}

static uint32_t extractJsonUint(const char* json, const char* key) {
  if (!json || !key) return 0;
  char pattern[48];
  snprintf(pattern, sizeof(pattern), "\"%s\"", key);
  const char* p = strstr(json, pattern);
  if (!p) return 0;
  p = strchr(p + strlen(pattern), ':');
  if (!p) return 0;
  while (*p == ':' || *p == ' ' || *p == '\t') p++;
  return (uint32_t)strtoul(p, NULL, 10);
}

static esp_err_t event_post_handler(httpd_req_t* req) {
  char buf[320];
  int ret = 0;
  int remaining = req->content_len;
  if (remaining >= (int)sizeof(buf)) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }
  if (remaining > 0) {
    ret = httpd_req_recv(req, buf, remaining);
    if (ret <= 0) {
      if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
        httpd_resp_send_408(req);
      }
      return ESP_FAIL;
    }
    buf[ret] = '\0';
  } else {
    buf[0] = '\0';
  }

  char ev_name[32] = {0};
  char src[24] = {0};
  char sig[24] = {0};
  extractJsonStr(buf, "event", ev_name, sizeof(ev_name));
  extractJsonStr(buf, "src", src, sizeof(src));
  extractJsonStr(buf, "sig", sig, sizeof(sig));
  uint32_t seq = extractJsonUint(buf, "seq");

  if (!verifyClusterEventAuth(ev_name, src, seq, sig)) {
    logWarn("SECURITY", "Rejected unsigned/replayed /api/v1/event (ev=%s src=%s seq=%u)",
            ev_name, src, (unsigned int)seq);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_status(req, "403 Forbidden");
    const char* err_resp = "{\"ok\":false,\"error\":\"HMAC-SHA256 verification failed or replay detected\"}";
    return httpd_resp_send(req, err_resp, strlen(err_resp));
  }

  logInfo("HTTP", "Verified peer event: %s (src=%s seq=%u)", ev_name, src, (unsigned int)seq);
#if HAS_CAMERA_FEATURE
  if (!strstr(src, "SIM")) {
    notifyWroomPeerSeen();
  }
#endif

  if (strstr(buf, "DOOR_OPEN")) {
#if HAS_CAMERA_FEATURE
    requestCameraWakeAsync();
    scheduleDoorCapture1200ms();
    scheduleAutoStandby(30000);
#endif
    postEvent(EVENT_DOOR_OPEN, "PEER");
  } else if (strstr(buf, "DOOR_CLOSED")) {
#if HAS_CAMERA_FEATURE
    scheduleAutoStandby(8000);
#endif
    postEvent(EVENT_DOOR_CLOSED, "PEER");
  } else if (strstr(buf, "MOTION_START")) {
    postEvent(EVENT_MOTION_START, "PEER");
  } else if (strstr(buf, "MOTION_END")) {
    postEvent(EVENT_MOTION_END, "PEER");
  } else {
    postEvent(EVENT_CUSTOM, "PEER");
  }

  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  const char* resp = "{\"ok\":true,\"action\":\"event_received\"}";
  return httpd_resp_send(req, resp, strlen(resp));
}

#if HAS_CAMERA_FEATURE
static esp_err_t camera_power_handler(httpd_req_t* req) {
  if (!verifyClusterHeaderOrQuery(req)) return ESP_OK;
  bool target_active = !isCameraSensorActive();
  char* qbuf = NULL;
  if (httpd_req_get_url_query_len(req) > 0 && parse_get_query(req, &qbuf) == ESP_OK) {
    char state[16] = {0};
    if (httpd_query_key_value(qbuf, "state", state, sizeof(state)) == ESP_OK) {
      if (!strcmp(state, "on") || !strcmp(state, "1") || !strcmp(state, "true")) target_active = true;
      else if (!strcmp(state, "off") || !strcmp(state, "0") || !strcmp(state, "false")) target_active = false;
    }
    free(qbuf);
  } else if (req->content_len > 0 && req->content_len < 128) {
    char body[128] = {0};
    int r = httpd_req_recv(req, body, sizeof(body) - 1);
    if (r > 0) {
      body[r] = '\0';
      if (strstr(body, "true") || strstr(body, "\"on\"") || strstr(body, ":1")) target_active = true;
      else if (strstr(body, "false") || strstr(body, "\"off\"") || strstr(body, ":0")) target_active = false;
    }
  }

  notifyServerHeartbeat();
  if (!target_active && !isWroomPeerAvailable()) {
    setCameraSensorActive(true);
    char resp[192];
    int len = snprintf(resp, sizeof(resp),
                       "{\"ok\":false,\"sensor_active\":true,\"ready\":%s,\"locked_awake\":true,\"error\":\"WROOM unavailable - sleep mode blocked\"}",
                       isCameraReady() ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, resp, len);
  }
  if (target_active) cancelAutoStandby();
  bool ok = setCameraSensorActive(target_active);
  char resp[144];
  int len = snprintf(resp, sizeof(resp),
                     "{\"ok\":%s,\"sensor_active\":%s,\"ready\":%s,\"locked_awake\":%s}",
                     ok ? "true" : "false",
                     isCameraSensorActive() ? "true" : "false",
                     isCameraReady() ? "true" : "false",
                     isWroomPeerAvailable() ? "false" : "true");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  return httpd_resp_send(req, resp, len);
}

static esp_err_t auth_handler(httpd_req_t* req) {
  char body[256] = {0};
  int len = req->content_len;
  if (len <= 0 || len >= (int)sizeof(body)) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_status(req, "400 Bad Request");
    return httpd_resp_send(req, "{\"ok\":false,\"error\":\"Missing credentials\"}", 42);
  }
  int r = httpd_req_recv(req, body, len);
  if (r <= 0) return httpd_resp_send_500(req);
  body[r] = '\0';

  char user[48] = {0};
  char pass[64] = {0};
  extractJsonStr(body, "username", user, sizeof(user));
  extractJsonStr(body, "password", pass, sizeof(pass));

  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

  if (!strcmp(user, SECRET_ADMIN_USER) && !strcmp(pass, SECRET_ADMIN_PASSWORD)) {
    char resp[192];
    int n = snprintf(resp, sizeof(resp), "{\"ok\":true,\"role\":\"admin\",\"user\":\"%s\",\"cluster_key\":\"%s\"}", user, SECRET_CLUSTER_HMAC_KEY);
    return httpd_resp_send(req, resp, n);
  }
  if (!strcmp(user, SECRET_VIEW_USER) && !strcmp(pass, SECRET_VIEW_PASSWORD)) {
    char resp[192];
    int n = snprintf(resp, sizeof(resp), "{\"ok\":true,\"role\":\"view\",\"user\":\"%s\",\"cluster_key\":\"%s\"}", user, SECRET_CLUSTER_HMAC_KEY);
    return httpd_resp_send(req, resp, n);
  }
  httpd_resp_set_status(req, "401 Unauthorized");
  return httpd_resp_send(req, "{\"ok\":false,\"error\":\"Invalid credentials (use secrets.h login)\"}", 64);
}

static const char FALLBACK_DASHBOARD_HTML[] PROGMEM =
  "<!doctype html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
  "<title>Sentinel // Fallback Console</title><style>"
  "*{box-sizing:border-box;margin:0;padding:0;scrollbar-width:thin;scrollbar-color:#27272a transparent}"
  "*::-webkit-scrollbar{width:5px;height:5px}*::-webkit-scrollbar-thumb{background:#27272a;border-radius:3px}"
  "body{font-family:ui-sans-serif,system-ui,-apple-system,sans-serif;background:#09090b;color:#fafafa;font-size:13px;line-height:1.4;overflow-x:hidden}"
  ".top{min-height:48px;background:#09090b;border-bottom:1px solid #27272a;padding:6px 14px;display:flex;align-items:center;justify-content:space-between;flex-wrap:wrap;gap:8px}"
  ".brand{font-weight:700;letter-spacing:.03em;display:flex;align-items:center;flex-wrap:wrap;gap:6px}"
  ".tag{padding:2px 8px;border-radius:3px;font-size:11px;font-weight:600;border:1px solid #27272a;background:#18181b;color:#a1a1aa}"
  ".tag.ok{background:#064e3b;border-color:#065f46;color:#34d399}.tag.err{background:#7f1d1d;border-color:#991b1b;color:#fca5a5}"
  ".wrap{max-width:1280px;margin:0 auto;padding:12px;display:grid;grid-template-columns:1.15fr .85fr;gap:12px}"
  "@media(max-width:860px){.wrap{grid-template-columns:1fr;padding:10px}}"
  ".card{background:#111114;border:1px solid #27272a;border-radius:5px;padding:14px}"
  ".ch{display:flex;justify-content:space-between;align-items:center;margin-bottom:10px;padding-bottom:8px;border-bottom:1px solid #1f1f23;font-weight:600}"
  ".btn{padding:6px 12px;border-radius:4px;border:1px solid #27272a;background:#18181b;color:#fafafa;font-size:12px;font-weight:600;cursor:pointer}"
  ".btn:hover{border-color:#52525b}.btn.pri{background:#6d28d9;border-color:#7c3aed}.btn:disabled{opacity:.4;cursor:not-allowed}"
  "img{width:100%;aspect-ratio:4/3;object-fit:cover;background:#000;border:1px solid #27272a;border-radius:4px;display:block}"
  "table{width:100%;border-collapse:collapse;font-size:12px}th,td{padding:6px 8px;border-bottom:1px solid #1f1f23;text-align:left}"
  "th{color:#71717a;font-size:11px;text-transform:uppercase;letter-spacing:.05em}"
  "pre{background:#09090b;border:1px solid #27272a;border-radius:4px;padding:10px;max-height:240px;overflow:auto;font-size:11px;color:#d4d4d8;white-space:pre-wrap}"
  ".gate{position:fixed;inset:0;background:#09090b;display:flex;align-items:center;justify-content:center;z-index:99;padding:16px}"
  ".gbox{width:100%;max-width:340px;background:#111114;border:1px solid #27272a;border-radius:6px;padding:22px}"
  "input{width:100%;padding:8px 10px;margin:6px 0 12px;background:#09090b;border:1px solid #27272a;border-radius:4px;color:#fafafa;font-size:13px}"
  "</style></head><body>"
  "<div id='gate' class='gate'><div class='gbox'>"
  "<div style='font-weight:700;font-size:15px;margin-bottom:4px'>Sentinel Fallback Console</div>"
  "<div style='color:#71717a;font-size:12px;margin-bottom:14px'>Sign in with secrets.h credentials</div>"
  "<label style='color:#a1a1aa;font-size:12px'>Username</label><input id='lu' value='ADmin'>"
  "<label style='color:#a1a1aa;font-size:12px'>Password</label><input id='lp' type='password' placeholder='Password'>"
  "<div id='lerr' style='color:#f87171;font-size:12px;margin-bottom:8px'></div>"
  "<button class='btn pri' style='width:100%' onclick='doAuth()'>Sign In</button></div></div>"
  "<div class='top'><div class='brand'><span>Sentinel</span><span class='tag'>Fallback AP 192.168.4.1</span>"
  "<span id='wb' class='tag'>WROOM: --</span><span id='lb' class='tag'>Logs: --</span></div>"
  "<button class='btn' onclick=\"sessionStorage.removeItem('sf_ok');sessionStorage.removeItem('sf_pw');sessionStorage.removeItem('sf_ck');location.reload()\">Logout</button></div>"
  "<div class='wrap'><div class='card'><div class='ch'><span>Live Camera Stream</span>"
  "<div style='display:flex;gap:6px'><button class='btn pri' onclick=\"pwr('on')\">Wake</button>"
  "<button id='slpBtn' class='btn' onclick=\"pwr('off')\">Sleep</button>"
  "<button class='btn' onclick='ls()'>Reload</button></div></div>"
  "<img id='v' alt='Camera Stream'><div id='msg' style='color:#f59e0b;font-size:12px;margin-top:8px'></div></div>"
  "<div style='display:flex;flex-direction:column;gap:14px'>"
  "<div class='card'><div class='ch'><span>Door Open / Close Events</span>"
  "<div style='display:flex;gap:6px'><button class='btn' onclick=\"simEv('DOOR_OPEN')\">Sim Open</button>"
  "<button class='btn' onclick=\"simEv('DOOR_CLOSED')\">Sim Close</button></div></div>"
  "<div style='max-height:210px;overflow:auto'><table><thead><tr><th>Event</th><th>Source</th><th>Time</th></tr></thead>"
  "<tbody id='evb'><tr><td colspan='3' style='color:#71717a'>Loading...</td></tr></tbody></table></div></div>"
  "<div class='card'><div class='ch'><span>SPIFFS Logs</span><button class='btn' onclick='ll()'>Refresh</button></div>"
  "<pre id='lg'>Loading...</pre></div></div></div>"
  "<script>"
  "if(sessionStorage.getItem('sf_ok')==='1'&&sessionStorage.getItem('sf_ck'))document.getElementById('gate').style.display='none';"
  "function doAuth(){var u=document.getElementById('lu').value,p=document.getElementById('lp').value;"
  "fetch('/api/v1/auth',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({username:u,password:p})})"
  ".then(r=>r.json()).then(d=>{if(d.ok){sessionStorage.setItem('sf_ok','1');sessionStorage.setItem('sf_pw',p);sessionStorage.setItem('sf_ck',d.cluster_key||'');document.getElementById('gate').style.display='none';ls();le();ll();}"
  "else document.getElementById('lerr').textContent=d.error||'Login failed'}).catch(e=>document.getElementById('lerr').textContent=e)}"
  "function ls(){var ck=sessionStorage.getItem('sf_ck')||'';if(!ck)return;document.getElementById('v').src='http://'+location.hostname+':81/stream?k='+encodeURIComponent(ck)+'&t='+Date.now()}"
  "function pwr(s){fetch('/api/v1/camera/power?state='+s,{headers:{'X-Cluster-Key':sessionStorage.getItem('sf_ck')||''}}).then(r=>r.json()).then(d=>{"
  "document.getElementById('msg').textContent=d.error||'';if(d.sensor_active)setTimeout(ls,250)}).catch(()=>{})}"
  "function simEv(ev){fetch('/api/v1/ap_event',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({event:ev,password:sessionStorage.getItem('sf_pw')||''})}).then(le)}"
  "function le(){fetch('/status').then(r=>r.json()).then(s=>{"
  "var p=s.peer_link||{},wo=!!p.wroom_online,wb=document.getElementById('wb'),lb=document.getElementById('lb'),sb=document.getElementById('slpBtn');"
  "wb.textContent=wo?'WROOM Online':'WROOM Offline (Sleep Locked)';wb.className='tag '+(wo?'ok':'err');"
  "lb.textContent='Logs: '+(p.log_target||'CAM_SPIFFS');sb.disabled=!wo;}).catch(()=>{});"
  "fetch('/events').then(r=>r.json()).then(d=>{var rows=(d.events||[]).filter(x=>x.type.indexOf('DOOR')>=0||x.type.indexOf('MOTION')>=0||x.type.indexOf('CAMERA')>=0).slice(0,15);"
  "document.getElementById('evb').innerHTML=rows.map(x=>'<tr><td><span class=\"tag '+(x.type==='DOOR_OPEN'?'err':(x.type==='DOOR_CLOSED'?'ok':''))+'\">'+x.type+'</span></td><td>'+x.src+'</td><td>'+x.time_ms+'ms</td></tr>').join('')||'<tr><td colspan=3>No door events</td></tr>'}).catch(()=>{})}"
  "function ll(){var ck=sessionStorage.getItem('sf_ck')||'';if(!ck)return;fetch('/logs',{headers:{'X-Cluster-Key':ck}}).then(r=>r.text()).then(t=>{var el=document.getElementById('lg');el.textContent=t;el.scrollTop=el.scrollHeight}).catch(()=>{})}"
  "if(sessionStorage.getItem('sf_ok')==='1'&&sessionStorage.getItem('sf_ck')){ls();ll();}le();setInterval(le,2000);setInterval(ll,3000);"
  "</script></body></html>";

static esp_err_t fallback_dashboard_handler(httpd_req_t* req) {
  httpd_resp_set_type(req, "text/html");
  return httpd_resp_send(req, FALLBACK_DASHBOARD_HTML, strlen_P(FALLBACK_DASHBOARD_HTML));
}

static esp_err_t ap_event_handler(httpd_req_t* req) {
  char body[256] = {0};
  int len = req->content_len;
  if (len <= 0 || len >= (int)sizeof(body)) return httpd_resp_send_500(req);
  int r = httpd_req_recv(req, body, len);
  if (r <= 0) return httpd_resp_send_500(req);
  body[r] = '\0';
  char pass[64] = {0}, ev_name[32] = {0};
  extractJsonStr(body, "password", pass, sizeof(pass));
  extractJsonStr(body, "event", ev_name, sizeof(ev_name));
  if (strcmp(pass, SECRET_ADMIN_PASSWORD) != 0) {
    httpd_resp_set_status(req, "403 Forbidden");
    return httpd_resp_send(req, "{\"ok\":false,\"error\":\"Admin password required\"}", 46);
  }
  if (!strcmp(ev_name, "DOOR_OPEN")) {
    requestCameraWakeAsync();
    scheduleDoorCapture1200ms();
    scheduleAutoStandby(30000);
    postEvent(EVENT_DOOR_OPEN, "AP_UI");
  } else if (!strcmp(ev_name, "DOOR_CLOSED")) {
    scheduleAutoStandby(8000);
    postEvent(EVENT_DOOR_CLOSED, "AP_UI");
  }
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, "{\"ok\":true}", 11);
}
#endif

static esp_err_t logs_handler(httpd_req_t* req) {
  if (!verifyClusterHeaderOrQuery(req)) return ESP_OK;
  char* buf = (char*)malloc(4096);
  if (!buf) return httpd_resp_send_500(req);
  size_t len = 0;
#if HAS_CAMERA_FEATURE
  if (isWroomPeerAvailable()) {
    const char* hdr = "[STORAGE: WROOM SPIFFS (192.168.29.20)]\n";
    size_t hlen = strlen(hdr);
    if (fetchWroomSpiffsLogs(buf + hlen, 4096 - hlen)) {
      memcpy(buf, hdr, hlen);
      len = strlen(buf);
    }
  }
  if (len == 0) {
    const char* hdr = "[STORAGE: CAM SPIFFS FALLBACK (WROOM OFFLINE)]\n";
    size_t hlen = strlen(hdr);
    memcpy(buf, hdr, hlen);
    size_t rlen = readSpiffsLogs(buf + hlen, 4096 - hlen);
    len = hlen + rlen;
  }
#else
  len = readSpiffsLogs(buf, 4096);
#endif
  httpd_resp_set_type(req, "text/plain");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  esp_err_t err = httpd_resp_send(req, len > 0 ? buf : "No logs yet", len > 0 ? len : 11);
  free(buf);
  return err;
}

static esp_err_t logs_append_handler(httpd_req_t* req) {
  if (!verifyClusterHeaderOrQuery(req)) return ESP_OK;
  char buf[256];
  int r = req->content_len;
  if (r <= 0 || r >= (int)sizeof(buf)) {
    return httpd_resp_send_404(req);
  }
  int got = httpd_req_recv(req, buf, r);
  if (got <= 0) return httpd_resp_send_500(req);
  buf[got] = '\0';
  appendRawLogLineToSpiffs(buf);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, "{\"ok\":true}", 11);
}

#if !HAS_CAMERA_FEATURE
static esp_err_t image_post_handler(httpd_req_t* req) {
  if (!verifyClusterHeaderOrQuery(req)) return ESP_OK;
  if (req->content_len <= 0 || req->content_len > 32768) {
    httpd_resp_send_404(req);
    return ESP_FAIL;
  }
  uint8_t* buf = (uint8_t*)malloc(req->content_len);
  if (!buf) return httpd_resp_send_500(req);
  int received = 0;
  while (received < (int)req->content_len) {
    int r = httpd_req_recv(req, (char*)buf + received, req->content_len - received);
    if (r <= 0) {
      free(buf);
      return httpd_resp_send_500(req);
    }
    received += r;
  }
  bool ok = saveDoorImageToSpiffs(buf, received);
  free(buf);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, ok ? "{\"ok\":true}" : "{\"ok\":false}", ok ? 11 : 12);
}

static esp_err_t image_get_handler(httpd_req_t* req) {
  if (!verifyClusterHeaderOrQuery(req)) return ESP_OK;
  if (!SPIFFS.exists("/door_last.jpg")) {
    httpd_resp_send_404(req);
    return ESP_FAIL;
  }
  File f = SPIFFS.open("/door_last.jpg", FILE_READ);
  if (!f) return httpd_resp_send_500(req);
  size_t sz = f.size();
  uint8_t* buf = (uint8_t*)malloc(sz);
  if (!buf) { f.close(); return httpd_resp_send_500(req); }
  f.read(buf, sz);
  f.close();
  httpd_resp_set_type(req, "image/jpeg");
  esp_err_t err = httpd_resp_send(req, (const char*)buf, sz);
  free(buf);
  return err;
}
#endif

void initWebApi() {
  if (s_httpd == NULL) {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = CFG_HTTP_PORT;
    config.core_id = 1;
    config.stack_size = 8192;
    config.max_uri_handlers = 20;
    config.lru_purge_enable = true;

    static const httpd_uri_t uri_ping        = { .uri = "/ping",           .method = HTTP_GET,  .handler = ping_handler,       .user_ctx = NULL };
    static const httpd_uri_t uri_reboot      = { .uri = "/reboot",         .method = HTTP_GET,  .handler = reboot_handler,     .user_ctx = NULL };
    static const httpd_uri_t uri_status      = { .uri = "/status",         .method = HTTP_GET,  .handler = status_handler,     .user_ctx = NULL };
    static const httpd_uri_t uri_status2     = { .uri = "/api/v1/status",  .method = HTTP_GET,  .handler = status_handler,     .user_ctx = NULL };
    static const httpd_uri_t uri_events      = { .uri = "/events",         .method = HTTP_GET,  .handler = events_handler,     .user_ctx = NULL };
    static const httpd_uri_t uri_events2     = { .uri = "/api/v1/events",  .method = HTTP_GET,  .handler = events_handler,     .user_ctx = NULL };
    static const httpd_uri_t uri_control     = { .uri = "/control",        .method = HTTP_GET,  .handler = control_handler,    .user_ctx = NULL };
    static const httpd_uri_t uri_post_event  = { .uri = "/api/v1/event",       .method = HTTP_POST, .handler = event_post_handler, .user_ctx = NULL };
    static const httpd_uri_t uri_post_event2 = { .uri = "/event",              .method = HTTP_POST, .handler = event_post_handler, .user_ctx = NULL };
    static const httpd_uri_t uri_logs        = { .uri = "/logs",               .method = HTTP_GET,  .handler = logs_handler,       .user_ctx = NULL };
    static const httpd_uri_t uri_logs2       = { .uri = "/api/v1/logs",        .method = HTTP_GET,  .handler = logs_handler,       .user_ctx = NULL };
    static const httpd_uri_t uri_logs_append = { .uri = "/api/v1/logs/append", .method = HTTP_POST, .handler = logs_append_handler,.user_ctx = NULL };

#if HAS_CAMERA_FEATURE
    static const httpd_uri_t uri_root        = { .uri = "/",                    .method = HTTP_GET,  .handler = fallback_dashboard_handler, .user_ctx = NULL };
    static const httpd_uri_t uri_auth        = { .uri = "/api/v1/auth",         .method = HTTP_POST, .handler = auth_handler,               .user_ctx = NULL };
    static const httpd_uri_t uri_ap_event    = { .uri = "/api/v1/ap_event",     .method = HTTP_POST, .handler = ap_event_handler,           .user_ctx = NULL };
    static const httpd_uri_t uri_capture     = { .uri = "/capture",             .method = HTTP_GET,  .handler = capture_handler,            .user_ctx = NULL };
    static const httpd_uri_t uri_capture2    = { .uri = "/api/v1/snapshot",     .method = HTTP_GET,  .handler = capture_handler,            .user_ctx = NULL };
    static const httpd_uri_t uri_cam_pwr_get = { .uri = "/api/v1/camera/power", .method = HTTP_GET,  .handler = camera_power_handler,       .user_ctx = NULL };
    static const httpd_uri_t uri_cam_pwr_pst = { .uri = "/api/v1/camera/power", .method = HTTP_POST, .handler = camera_power_handler,       .user_ctx = NULL };
#else
    static const httpd_uri_t uri_img_post    = { .uri = "/api/v1/image",        .method = HTTP_POST, .handler = image_post_handler,         .user_ctx = NULL };
    static const httpd_uri_t uri_img_get     = { .uri = "/api/v1/image",        .method = HTTP_GET,  .handler = image_get_handler,          .user_ctx = NULL };
#endif

    if (httpd_start(&s_httpd, &config) == ESP_OK) {
      httpd_register_uri_handler(s_httpd, &uri_ping);
      httpd_register_uri_handler(s_httpd, &uri_reboot);
      httpd_register_uri_handler(s_httpd, &uri_status);
      httpd_register_uri_handler(s_httpd, &uri_status2);
      httpd_register_uri_handler(s_httpd, &uri_events);
      httpd_register_uri_handler(s_httpd, &uri_events2);
      httpd_register_uri_handler(s_httpd, &uri_control);
      httpd_register_uri_handler(s_httpd, &uri_post_event);
      httpd_register_uri_handler(s_httpd, &uri_post_event2);
      httpd_register_uri_handler(s_httpd, &uri_logs);
      httpd_register_uri_handler(s_httpd, &uri_logs2);
      httpd_register_uri_handler(s_httpd, &uri_logs_append);

#if HAS_CAMERA_FEATURE
      httpd_register_uri_handler(s_httpd, &uri_root);
      httpd_register_uri_handler(s_httpd, &uri_auth);
      httpd_register_uri_handler(s_httpd, &uri_ap_event);
      httpd_register_uri_handler(s_httpd, &uri_capture);
      httpd_register_uri_handler(s_httpd, &uri_capture2);
      httpd_register_uri_handler(s_httpd, &uri_cam_pwr_get);
      httpd_register_uri_handler(s_httpd, &uri_cam_pwr_pst);
#else
      httpd_register_uri_handler(s_httpd, &uri_img_post);
      httpd_register_uri_handler(s_httpd, &uri_img_get);
#endif
      logInfo("HTTP", "Web API server started on port %d", CFG_HTTP_PORT);
    }
  }

  // ArduinoOTA Setup (Port 3232 Challenge-Response Auth)
  ArduinoOTA.setHostname(CFG_MDNS_HOSTNAME);
  ArduinoOTA.setPassword(SECRET_CLUSTER_HMAC_KEY);
  ArduinoOTA.onStart([]() {
    s_ota_started = true;
    esp_task_wdt_delete(NULL);
    setFlashBrightness(0);
#if HAS_CAMERA_FEATURE
    setStreamingPaused(true);
    setCoolingPausedForOTA(true);
#endif
    logWarn("OTA", "Firmware update in progress. Pausing streams and cooling...");
    postEvent(EVENT_OTA_START, "OTA");
  });
  ArduinoOTA.onEnd([]() {
    s_ota_started = false;
    setFlashBrightness(0);
#if HAS_CAMERA_FEATURE
    setCoolingPausedForOTA(false);
#endif
    logInfo("OTA", "Firmware update finished successfully.");
    postEvent(EVENT_OTA_END, "OTA");
  });
  ArduinoOTA.onError([](ota_error_t err) {
    if (err == OTA_AUTH_ERROR) {
      logWarn("SECURITY", "Blocked unauthorized OTA Port 3232 attempt (auth failed)");
    }
    if (s_ota_started) {
      s_ota_started = false;
      esp_task_wdt_add(NULL);
      setFlashBrightness(0);
#if HAS_CAMERA_FEATURE
      setStreamingPaused(false);
      setCoolingPausedForOTA(false);
#endif
    }
    logError("OTA", "Firmware update error (%u)!", (unsigned int)err);
  });
  ArduinoOTA.begin();
  logInfo("OTA", "Wireless OTA Flashing listener ready (Port 3232)");
}

void updateWebApi() {
  if (!s_ota_locked) {
    ArduinoOTA.handle();
  }
}
