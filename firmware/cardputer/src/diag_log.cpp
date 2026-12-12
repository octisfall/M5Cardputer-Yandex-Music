#include "diag_log.h"

#include <SPIFFS.h>
#include <WiFi.h>
#include <esp_system.h>
#include <stdarg.h>
#include <string.h>
#include <sys/stat.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "voice_audio.h"
#include "system_monitor.h"

namespace {

constexpr const char* LogPath = "/hermes.log";
constexpr const char* RotatedLogPath = "/hermes.old";
constexpr const char* LogMountPath = "/spiffs";
constexpr size_t RingBytes = 2048;
constexpr size_t MaxLogBytes = 512u * 1024u;
constexpr uint32_t DiagStackBytes = 8192;
// Under the M5Launcher partition table the spiffs area is blank, so the mount
// fails with SPIFFS_ERR_PROBE_NOT_A_FS. The background task wakes every 2 s;
// probe such a partition at most once a minute instead of on every wake.
constexpr uint32_t MountRetryMs = 60000;

char ring[RingBytes];
size_t ringUsed = 0;
portMUX_TYPE ringMux = portMUX_INITIALIZER_UNLOCKED;
bool fsReady = false;
volatile bool flushNow = false;
uint32_t retryAtMs = 0;

bool beginLogFs(bool explicitRequest = false) {
    if (fsReady) {
        return true;
    }
    if (!explicitRequest && static_cast<int32_t>(millis() - retryAtMs) < 0) {
        return false;
    }
    if (SPIFFS.begin(false, LogMountPath)) {
        fsReady = true;
        return true;
    }
    // Never format here: a 1.5 MB format can trip the task watchdog at boot.
    // The 0x670000 partition is prepared with an empty mkspiffs image.
    retryAtMs = millis() + MountRetryMs;
    static bool reported = false;
    if (!reported) {
        reported = true;
        Serial.println("Diag: log filesystem not mounted");
    }
    return false;
}

void appendRing(const char* line, size_t length) {
    if (!length || length > RingBytes) {
        return;
    }
    portENTER_CRITICAL(&ringMux);
    if (ringUsed + length > RingBytes) {
        size_t drop = 0;
        while (ringUsed > drop && ringUsed + length - drop > RingBytes) {
            const char* newline = static_cast<const char*>(memchr(ring + drop, '\n', ringUsed - drop));
            drop = newline ? size_t(newline - ring) + 1 : ringUsed;
        }
        if (drop) {
            memmove(ring, ring + drop, ringUsed - drop);
            ringUsed -= drop;
        }
    }
    memcpy(ring + ringUsed, line, length);
    ringUsed += length;
    portEXIT_CRITICAL(&ringMux);
}

void flushRing() {
    if (!ringUsed || !beginLogFs()) {
        return;
    }
    char chunk[RingBytes];
    size_t length = 0;
    portENTER_CRITICAL(&ringMux);
    length = ringUsed;
    memcpy(chunk, ring, length);
    ringUsed = 0;
    portEXIT_CRITICAL(&ringMux);

    File file = SPIFFS.open(LogPath, FILE_APPEND);
    if (!file) {
        Serial.println("Diag: append open failed");
        return;
    }
    if (file.size() + length > MaxLogBytes) {
        file.close();
        SPIFFS.remove(RotatedLogPath);
        SPIFFS.rename(LogPath, RotatedLogPath);
        file = SPIFFS.open(LogPath, FILE_APPEND);
        if (!file) {
            return;
        }
    }
    file.write(reinterpret_cast<const uint8_t*>(chunk), length);
    file.close();
}

void diagTask(void*) {
    trackTaskStack(DiagStackBytes);
    for (;;) {
        // Flash writes pause the instruction cache. Do them only when no audio is
        // active; a fault stops playback, so the buffered context is flushed then.
        const auto audio = replyAudioState();
        const bool active = audio == ReplyAudioState::Loading || audio == ReplyAudioState::Playing;
        const bool force = flushNow;
        flushNow = false;
        if (ringUsed && (!active || force)) {
            flushRing();
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

}  // namespace

void diagLogInit() {
    diagLogf("BOOT reset=%d heap=%u max=%u min=%u cpu=%u", int(esp_reset_reason()),
             ESP.getFreeHeap(), ESP.getMaxAllocHeap(), ESP.getMinFreeHeap(), ESP.getCpuFreqMHz());
    // Persist the boot record before playback can start and hold the ring.
    flushRing();
    if (xTaskCreate(diagTask, "hermes-diag", DiagStackBytes, nullptr, 0, nullptr) != pdPASS) {
        Serial.println("Diag: task unavailable");
    }
    Serial.println("Diag: flash log at /hermes.log");
}

void diagLogRequestFlush() {
    flushNow = true;
}

void diagLogf(const char* format, ...) {
    char line[192];
    const uint32_t now = millis();
    int length = snprintf(line, sizeof(line), "[%lu.%03lu] ", static_cast<unsigned long>(now / 1000),
                          static_cast<unsigned long>(now % 1000));
    if (length < 0) {
        return;
    }
    va_list args;
    va_start(args, format);
    const int body = vsnprintf(line + length, sizeof(line) - length, format, args);
    va_end(args);
    if (body < 0) {
        return;
    }
    length += body;
    if (length >= int(sizeof(line) - 1)) {
        length = sizeof(line) - 2;
    }
    line[length++] = '\n';
    line[length] = 0;
    appendRing(line, length);
}

void diagLogSnapshot(const char* tag) {
    const auto transfer = musicTransfer();
    diagLogf("%s heap=%u max=%u min=%u cpu=%u wifi=%d rssi=%d ch=%d audio=%u fault=%u busy=%d "
             "el=%lu/%lu dl=%u/%u",
             tag, ESP.getFreeHeap(), ESP.getMaxAllocHeap(), ESP.getMinFreeHeap(), ESP.getCpuFreqMHz(),
             int(WiFi.status()), WiFi.RSSI(), WiFi.channel(), unsigned(replyAudioState()),
             unsigned(musicFault()),
             (replyAudioState() == ReplyAudioState::Loading || replyAudioState() == ReplyAudioState::Playing) ? 1 : 0,
             static_cast<unsigned long>(musicElapsedMs()),
             static_cast<unsigned long>(musicDurationMs()), transfer.bytes, transfer.total);
}

void diagLogDump() {
    // The user asked for the log explicitly: persist the ring even if audio is
    // playing, otherwise the interesting lines would still be in RAM.
    flushRing();
    if (!beginLogFs(true)) {
        Serial.println("Diag: no filesystem");
        return;
    }
    File file = SPIFFS.open(LogPath, FILE_READ);
    if (!file) {
        Serial.println("Diag: no log");
        return;
    }
    Serial.printf("Diag: %u bytes\n", unsigned(file.size()));
    uint8_t buffer[256];
    while (file.available()) {
        const size_t count = file.read(buffer, sizeof(buffer));
        if (!count) {
            break;
        }
        Serial.write(buffer, count);
    }
    file.close();
    Serial.println("Diag: end");
}

void diagLogStatus() {
    if (!beginLogFs(true)) {
        Serial.println("Diag: no filesystem");
        return;
    }
    File file = SPIFFS.open(LogPath, FILE_READ);
    Serial.printf("Diag: log=%u bytes, ring=%u/%u, fs=%u/%u\n", file ? unsigned(file.size()) : 0,
                  unsigned(ringUsed), unsigned(RingBytes), unsigned(SPIFFS.usedBytes()),
                  unsigned(SPIFFS.totalBytes()));
    if (file) {
        file.close();
    }
}

void diagLogClear() {
    if (!beginLogFs(true)) {
        return;
    }
    SPIFFS.remove(LogPath);
    SPIFFS.remove(RotatedLogPath);
    portENTER_CRITICAL(&ringMux);
    ringUsed = 0;
    portEXIT_CRITICAL(&ringMux);
    Serial.println("Diag: cleared");
}

void diagLogFileSizes(size_t& current, size_t& rotated) {
    const auto sizeOf = [](const char* name) -> size_t {
        char path[32];
        snprintf(path, sizeof(path), "%s%s", LogMountPath, name);
        struct stat info{};
        return stat(path, &info) == 0 && info.st_size > 0 ? info.st_size : 0;
    };
    current = sizeOf(LogPath);
    rotated = sizeOf(RotatedLogPath);
}
