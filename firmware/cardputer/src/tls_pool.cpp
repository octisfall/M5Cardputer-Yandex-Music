#include "tls_pool.h"

#include <Arduino.h>

#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <cstring>

extern "C" {
// The Espressif port's default allocator (libmbedcrypto.a). Used as the fallback for
// every allocation that is not a TLS I/O buffer.
void *esp_mbedtls_mem_calloc(size_t n, size_t size);
void esp_mbedtls_mem_free(void *ptr);
// Runtime hook: mbedtls_calloc()/mbedtls_free() are wrappers that call through static
// pointers set by this function. mbedtls_platform_setup() is a no-op in this port, so the
// hook persists for the life of the app. Unlike linker --wrap, this is immune to LTO
// partitioning / link order (which made --wrap miss allocations in the Hermes build).
int mbedtls_platform_set_calloc_free(void *(*calloc_func)(size_t, size_t),
                                     void (*free_func)(void *));
}

namespace {
// MBEDTLS_SSL_IN/OUT_BUFFER_LEN measured on this core = 16717 B. Each TLS I/O buffer
// needs its OWN contiguous block; the slots need not be contiguous with each other,
// so they are allocated separately and fit even when the heap is fragmented.
constexpr size_t SlotBytes = 16800;
// Only one TLS session is active at a time: serviceBrowse() closes the media socket
// (pauseForNetwork) before the control call, so a single in_buf + out_buf pair suffices.
// Reserving more starves the likes JSON/vector allocations and aborts (-fno-exceptions).
constexpr size_t SlotCount = 2;
constexpr size_t MinPooled = 16000;
constexpr size_t MaxPooled = 16800;

uint8_t *slot[SlotCount] = {};
bool slotUsed[SlotCount] = {};
bool releasePending = false;
SemaphoreHandle_t lock = nullptr;

bool isBufferAlloc(size_t bytes) {
    return bytes >= MinPooled && bytes <= MaxPooled;
}

bool anySlot() {
    for (uint8_t *p : slot) {
        if (p) {
            return true;
        }
    }
    return false;
}

bool allFree() {
    for (size_t i = 0; i < SlotCount; ++i) {
        if (slot[i] && slotUsed[i]) {
            return false;
        }
    }
    return true;
}

void freeSlotsLocked() {
    for (size_t i = 0; i < SlotCount; ++i) {
        if (slot[i]) {
            heap_caps_free(slot[i]);
            slot[i] = nullptr;
        }
        slotUsed[i] = false;
    }
    releasePending = false;
    Serial.printf("TLSPOOL released heap=%u max=%u\n", ESP.getFreeHeap(), ESP.getMaxAllocHeap());
}

// Reserve both slots up front (while the heap still has 16 KB blocks), so a later
// control TLS session always finds a reserved buffer instead of fighting fragmentation.
void initSlotsLocked() {
    if (anySlot()) {
        return;
    }
    size_t got = 0;
    for (size_t i = 0; i < SlotCount; ++i) {
        slot[i] = static_cast<uint8_t *>(heap_caps_malloc(SlotBytes, MALLOC_CAP_8BIT));
        if (slot[i]) {
            ++got;
        }
    }
    Serial.printf("TLSPOOL init %u/%u heap=%u max=%u\n", unsigned(got), unsigned(SlotCount),
                  ESP.getFreeHeap(), ESP.getMaxAllocHeap());
}
void *poolCalloc(size_t n, size_t size) {
    const size_t bytes = n * size;
    if (isBufferAlloc(bytes)) {
        if (lock && xSemaphoreTake(lock, pdMS_TO_TICKS(100)) == pdTRUE) {
            initSlotsLocked();
            for (size_t i = 0; i < SlotCount; ++i) {
                if (slot[i] && !slotUsed[i]) {
                    slotUsed[i] = true;
                    std::memset(slot[i], 0, bytes);
                    uint8_t *p = slot[i];
                    xSemaphoreGive(lock);
                    return p;
                }
            }
            xSemaphoreGive(lock);
        }
    }
    return esp_mbedtls_mem_calloc(n, size);
}

void poolFree(void *ptr) {
    if (ptr) {
        // Ownership must be known before falling back to the system allocator.
        if (xSemaphoreTake(lock, portMAX_DELAY) != pdTRUE) return;
        for (size_t i = 0; i < SlotCount; ++i) {
            if (ptr == slot[i]) {
                slotUsed[i] = false;
                if (releasePending && allFree()) {
                    freeSlotsLocked();
                }
                xSemaphoreGive(lock);
                return;
            }
        }
        xSemaphoreGive(lock);
    }
    esp_mbedtls_mem_free(ptr);
}
}  // namespace

void tlsPoolInstall() {
    lock = xSemaphoreCreateMutex();
    if (!lock) return;
    if (mbedtls_platform_set_calloc_free(poolCalloc, poolFree) != 0) {
        vSemaphoreDelete(lock);
        lock = nullptr;
        return;
    }
    Serial.printf("TLSPOOL hook installed\n");
}

void tlsPoolRelease() {
    if (lock && xSemaphoreTake(lock, pdMS_TO_TICKS(200)) == pdTRUE) {
        if (anySlot() && allFree()) {
            freeSlotsLocked();
        } else if (anySlot()) {
            releasePending = true;
        }
        xSemaphoreGive(lock);
    }
}

bool tlsPoolActive() {
    if (!lock || xSemaphoreTake(lock, portMAX_DELAY) != pdTRUE) return false;
    const bool active = anySlot();
    xSemaphoreGive(lock);
    return active;
}

size_t tlsPoolUsedSlots() {
    if (!lock || xSemaphoreTake(lock, portMAX_DELAY) != pdTRUE) return 0;
    size_t used = 0;
    for (size_t i = 0; i < SlotCount; ++i) {
        used += (slot[i] && slotUsed[i]);
    }
    xSemaphoreGive(lock);
    return used;
}

size_t tlsPoolSlotBytes() {
    return SlotBytes;
}