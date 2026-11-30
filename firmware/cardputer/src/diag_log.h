#pragma once

#include <Arduino.h>

// Lightweight persistent diagnostics. Lines are buffered in a small RAM ring and
// appended to SPIFFS flash only while the player is idle, so logging never adds
// flash stalls to audio playback. Serial commands: LOG, LOGS, LOGC.
void diagLogInit();
void diagLogf(const char* format, ...);
void diagLogSnapshot(const char* tag);
void diagLogDump();
void diagLogStatus();
void diagLogFileSizes(size_t& current, size_t& rotated);
void diagLogClear();
// Persist pending lines even if audio is playing (faults, browse results).
void diagLogRequestFlush();
