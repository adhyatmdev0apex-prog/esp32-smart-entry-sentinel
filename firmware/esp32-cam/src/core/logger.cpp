#include "core/logger.h"
#include "app_config.h"
#include <stdarg.h>
#include <stdio.h>
#include <FS.h>
#include <SPIFFS.h>

static bool s_spiffs_log_ready = false;
static SemaphoreHandle_t s_log_mutex = nullptr;
static const char* LOG_FILE_PATH = "/logs.txt";
static const size_t LOG_MAX_BYTES = 65536; // 64 KB rotation limit (fits 192 KB SPIFFS)

#if BOARD_HAS_CAMERA
extern bool isWroomPeerAvailable();
extern void queueLogForWroomSpiffs(const char* line);
#endif

void initLogger(unsigned long baud_rate) {
  if (!Serial) {
    Serial.begin(baud_rate);
    delay(100);
  }
  if (!s_log_mutex) {
    s_log_mutex = xSemaphoreCreateMutex();
  }
  if (!s_spiffs_log_ready) {
    s_spiffs_log_ready = SPIFFS.begin(true);
  }
}

void appendRawLogLineToSpiffs(const char* line) {
  if (!line || !s_spiffs_log_ready || !s_log_mutex) return;
  if (xSemaphoreTake(s_log_mutex, pdMS_TO_TICKS(20)) != pdTRUE) return;
  File f = SPIFFS.open(LOG_FILE_PATH, FILE_APPEND);
  if (f) {
    if (f.size() >= LOG_MAX_BYTES) {
      f.close();
      SPIFFS.remove("/logs.prev.txt");
      SPIFFS.rename(LOG_FILE_PATH, "/logs.prev.txt");
      f = SPIFFS.open(LOG_FILE_PATH, FILE_WRITE);
    }
    if (f) {
      f.print(line);
      f.close();
    }
  }
  xSemaphoreGive(s_log_mutex);
}

size_t readSpiffsLogs(char* out, size_t max_len) {
  if (!out || max_len == 0 || !s_spiffs_log_ready || !s_log_mutex) return 0;
  if (xSemaphoreTake(s_log_mutex, pdMS_TO_TICKS(100)) != pdTRUE) return 0;
  size_t read_len = 0;
  File f = SPIFFS.open(LOG_FILE_PATH, FILE_READ);
  if (f) {
    size_t sz = f.size();
    size_t start = (sz > max_len - 1) ? (sz - (max_len - 1)) : 0;
    if (start > 0) f.seek(start);
    read_len = f.readBytes(out, max_len - 1);
    out[read_len] = '\0';
    f.close();
  }
  xSemaphoreGive(s_log_mutex);
  return read_len;
}

static void logMessage(const char* level, const char* tag, bool persist, const char* fmt, va_list args) {
  char msg[256];
  vsnprintf(msg, sizeof(msg), fmt, args);
  uint32_t sec = millis() / 1000;
  uint32_t ms = millis() % 1000;
  char line[300];
  snprintf(line, sizeof(line), "[%04u.%03u][%s][%s] %s\n", (unsigned int)sec, (unsigned int)ms, level, tag ? tag : "SYS", msg);
  Serial.print(line);
  if (persist) {
#if BOARD_HAS_CAMERA
    if (isWroomPeerAvailable()) {
      queueLogForWroomSpiffs(line);
    } else {
      appendRawLogLineToSpiffs(line);
    }
#else
    appendRawLogLineToSpiffs(line);
#endif
  }
}

void logInfo(const char* tag, const char* fmt, ...) {
  va_list args;
  va_start(args, fmt);
  logMessage("INFO", tag, true, fmt, args);
  va_end(args);
}

void logWarn(const char* tag, const char* fmt, ...) {
  va_list args;
  va_start(args, fmt);
  logMessage("WARN", tag, true, fmt, args);
  va_end(args);
}

void logError(const char* tag, const char* fmt, ...) {
  va_list args;
  va_start(args, fmt);
  logMessage("ERROR", tag, true, fmt, args);
  va_end(args);
}

void logDebug(const char* tag, const char* fmt, ...) {
  va_list args;
  va_start(args, fmt);
  logMessage("DEBUG", tag, false, fmt, args);
  va_end(args);
}
