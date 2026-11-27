#pragma once
#include <Arduino.h>

/**
 * ============================================================================
 * STRUCTURED LOGGER
 * Consistent logging with component tags and timestamps.
 * ============================================================================
 */

void initLogger(unsigned long baud_rate = 115200);
size_t readSpiffsLogs(char* out, size_t max_len);
void appendRawLogLineToSpiffs(const char* line);

void logInfo(const char* tag, const char* fmt, ...);
void logWarn(const char* tag, const char* fmt, ...);
void logError(const char* tag, const char* fmt, ...);
void logDebug(const char* tag, const char* fmt, ...);
