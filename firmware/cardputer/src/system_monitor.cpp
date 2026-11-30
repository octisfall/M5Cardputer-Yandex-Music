#include "system_monitor.h"

#include <algorithm>
#include <cstring>
#include <esp_core_dump.h>
#include <esp_freertos_hooks.h>
#include <esp_image_format.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_spiffs.h>
#include <nvs.h>

extern "C" {
extern char _data_start, _data_end, _bss_start, _bss_end;
}

namespace {

struct ObservedTask {
    TaskHandle_t handle = nullptr;
    char name[MonitorTaskNameSize]{};
    uint32_t samples = 0;
};

struct TickSamples {
    uint32_t total[2]{};
    uint32_t busy[2]{};
    size_t count = 0;
    ObservedTask tasks[MonitorTaskLimit]{};
};

portMUX_TYPE sampleLock = portMUX_INITIALIZER_UNLOCKED;
TickSamples ticks;
TaskHandle_t idleTasks[2]{};
uint32_t divider[2]{};
bool hookEnabled[2]{};

struct TrackedStack {
    TaskHandle_t task = nullptr;
    uint32_t bytes = 0;
};

portMUX_TYPE stackLock = portMUX_INITIALIZER_UNLOCKED;
TrackedStack trackedStacks[MonitorTrackedStackLimit]{};

void readStack(TaskStackSample& result, TaskHandle_t task, uint32_t stackBytes) {
    strlcpy(result.name, pcTaskGetName(task), sizeof(result.name));
    // This ESP-IDF port reports the stack watermark in bytes.
    const uint32_t lowWatermark = uxTaskGetStackHighWaterMark(task);
    result.reserved = stackBytes;
    result.peak = stackBytes - std::min(stackBytes, lowWatermark);
}

void IRAM_ATTR sampleTick(unsigned cpu) {
    if (++divider[cpu] % 8 != 0) {
        return;
    }
    const TaskHandle_t running = xTaskGetCurrentTaskHandle();
    portENTER_CRITICAL_ISR(&sampleLock);
    ++ticks.total[cpu];
    if (running && running != idleTasks[cpu]) {
        ++ticks.busy[cpu];
        size_t i = 0;
        while (i < ticks.count && ticks.tasks[i].handle != running) {
            ++i;
        }
        if (i < ticks.count) {
            ++ticks.tasks[i].samples;
        } else if (i < MonitorTaskLimit) {
            auto& task = ticks.tasks[ticks.count++];
            task.handle = running;
            task.samples = 1;
            const char* name = pcTaskGetName(running);
            size_t length = 0;
            while (length + 1 < sizeof(task.name) && name[length]) {
                task.name[length] = name[length];
                ++length;
            }
            task.name[length] = 0;
        }
    }
    portEXIT_CRITICAL_ISR(&sampleLock);
}

void IRAM_ATTR tick0() { sampleTick(0); }
void IRAM_ATTR tick1() { sampleTick(1); }

uint8_t rate(uint32_t n, uint32_t total) {
    return total ? (n * 100 + total / 2) / total : 0;
}

}  // namespace

void beginCpuMonitor() {
    portENTER_CRITICAL(&sampleLock);
    ticks = {};
    portEXIT_CRITICAL(&sampleLock);
    idleTasks[0] = xTaskGetIdleTaskHandleForCPU(0);
    idleTasks[1] = xTaskGetIdleTaskHandleForCPU(1);
    hookEnabled[0] = esp_register_freertos_tick_hook_for_cpu(tick0, 0) == ESP_OK;
    hookEnabled[1] = esp_register_freertos_tick_hook_for_cpu(tick1, 1) == ESP_OK;
}

void endCpuMonitor() {
    if (hookEnabled[0]) {
        esp_deregister_freertos_tick_hook_for_cpu(tick0, 0);
        hookEnabled[0] = false;
    }
    if (hookEnabled[1]) {
        esp_deregister_freertos_tick_hook_for_cpu(tick1, 1);
        hookEnabled[1] = false;
    }
}

void collectCpuSample(CpuSample& result) {
    TickSamples snapshot;
    portENTER_CRITICAL(&sampleLock);
    snapshot = ticks;
    ticks.total[0] = ticks.total[1] = 0;
    ticks.busy[0] = ticks.busy[1] = 0;
    ticks.count = 0;
    portEXIT_CRITICAL(&sampleLock);
    const uint32_t total = snapshot.total[0] + snapshot.total[1];
    result.available = total > 0;
    result.load = rate(snapshot.busy[0] + snapshot.busy[1], total);
    for (int cpu = 0; cpu < 2; ++cpu) {
        result.core[cpu] = rate(snapshot.busy[cpu], snapshot.total[cpu]);
    }
    std::sort(snapshot.tasks, snapshot.tasks + snapshot.count,
              [](const ObservedTask& left, const ObservedTask& right) { return left.samples > right.samples; });
    result.taskCount = snapshot.count;
    for (size_t i = 0; i < snapshot.count; ++i) {
        memcpy(result.tasks[i].name, snapshot.tasks[i].name, sizeof(result.tasks[i].name));
        result.tasks[i].load = rate(snapshot.tasks[i].samples, total);
    }
}

void trackTaskStack(uint32_t stackBytes) {
    TaskHandle_t task = xTaskGetCurrentTaskHandle();
    portENTER_CRITICAL(&stackLock);
    for (auto& entry : trackedStacks) {
        if (!entry.task || entry.task == task) {
            entry.task = task;
            entry.bytes = stackBytes;
            break;
        }
    }
    portEXIT_CRITICAL(&stackLock);
}

void untrackTaskStack() {
    TaskHandle_t task = xTaskGetCurrentTaskHandle();
    portENTER_CRITICAL(&stackLock);
    for (auto& entry : trackedStacks) {
        if (entry.task == task) {
            entry = {};
            break;
        }
    }
    portEXIT_CRITICAL(&stackLock);
}

void collectRamDetails(RamDetails& result) {
    result.staticData = reinterpret_cast<uintptr_t>(&_data_end) - reinterpret_cast<uintptr_t>(&_data_start)
        + reinterpret_cast<uintptr_t>(&_bss_end) - reinterpret_cast<uintptr_t>(&_bss_start);
    result.psramTotal = ESP.getPsramSize();
    result.psramUsed = result.psramTotal - std::min(result.psramTotal, ESP.getFreePsram());
    result.totalTasks = uxTaskGetNumberOfTasks();
    result.stackCount = 0;
    // A transient task unregisters before deleting itself. Hold its handle live while reading it.
    portENTER_CRITICAL(&stackLock);
    for (const auto& entry : trackedStacks) {
        if (entry.task) {
            readStack(result.stacks[result.stackCount++], entry.task, entry.bytes);
        }
    }
    portEXIT_CRITICAL(&stackLock);
    for (unsigned core = 0; core < portNUM_PROCESSORS; ++core) {
        readStack(result.stacks[result.stackCount++], xTaskGetIdleTaskHandleForCPU(core),
                  CONFIG_FREERTOS_IDLE_TASK_STACKSIZE);
    }
    std::sort(result.stacks, result.stacks + result.stackCount, [](const TaskStackSample& left,
                                                                 const TaskStackSample& right) {
        if (left.reserved != right.reserved) {
            return left.reserved > right.reserved;
        }
        return strcmp(left.name, right.name) < 0;
    });
}

bool updateFlashUsage(FlashLayout& layout) {
    bool changed = false;
    for (size_t i = 0; i < layout.count; ++i) {
        auto& segment = layout.segments[i];
        const bool wasKnown = segment.usageKnown;
        const uint32_t previousUsed = segment.used;
        const uint32_t previousCapacity = segment.capacity;
        size_t capacity = 0, used = 0, address = 0;
        nvs_stats_t stats{};
        switch (segment.kind) {
        case FlashKind::Spiffs:
            segment.usageKnown = esp_spiffs_info(segment.label, &capacity, &used) == ESP_OK;
            segment.capacity = capacity;
            segment.used = used;
            break;
        case FlashKind::Nvs:
            segment.usageKnown = nvs_get_stats(segment.label, &stats) == ESP_OK;
            segment.capacity = stats.total_entries;
            segment.used = stats.used_entries;
            break;
        case FlashKind::CoreDump:
            segment.usageKnown = esp_core_dump_image_get(&address, &used) == ESP_OK
                && address == segment.offset && used <= segment.size;
            segment.used = segment.usageKnown ? used : 0;
            break;
        default:
            break;
        }
        changed |= wasKnown != segment.usageKnown || previousUsed != segment.used
            || previousCapacity != segment.capacity;
    }
    return changed;
}

FlashLayout readFlashLayout() {
    FlashLayout layout;
    layout.total = ESP.getFlashChipSize();
    const esp_partition_t* running = esp_ota_get_running_partition();
    auto it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, nullptr);
    while (it) {
        const auto* partition = esp_partition_get(it);
        layout.assigned += partition->size;
        if (layout.count < sizeof(layout.segments) / sizeof(layout.segments[0])) {
            auto& segment = layout.segments[layout.count++];
            segment.offset = partition->address;
            segment.size = partition->size;
            memcpy(segment.label, partition->label, sizeof(segment.label));
            segment.runningApp = running && partition->address == running->address;
            if (partition->type == ESP_PARTITION_TYPE_APP) {
                segment.kind = FlashKind::App;
                uint8_t magic = 0;
                segment.hasImageHeader = esp_partition_read(partition, 0, &magic, sizeof(magic)) == ESP_OK
                    && magic == ESP_IMAGE_HEADER_MAGIC;
                if (segment.hasImageHeader) {
                    esp_partition_pos_t position{partition->address, partition->size};
                    esp_image_metadata_t image{};
                    segment.usageKnown = esp_image_get_metadata(&position, &image) == ESP_OK
                        && image.image_len > 0 && image.image_len <= segment.size;
                    segment.used = segment.usageKnown ? image.image_len : 0;
                }
                if (segment.runningApp) {
                    layout.appImage = segment.used;
                }
            } else if (partition->type == ESP_PARTITION_TYPE_DATA) {
                switch (partition->subtype) {
                case ESP_PARTITION_SUBTYPE_DATA_NVS: segment.kind = FlashKind::Nvs; break;
                case ESP_PARTITION_SUBTYPE_DATA_OTA: segment.kind = FlashKind::Ota; break;
                case ESP_PARTITION_SUBTYPE_DATA_SPIFFS: segment.kind = FlashKind::Spiffs; break;
                case ESP_PARTITION_SUBTYPE_DATA_COREDUMP: segment.kind = FlashKind::CoreDump; break;
                default: break;
                }
            }
        }
        it = esp_partition_next(it);
    }
    if (layout.count) {
        std::sort(layout.segments, layout.segments + layout.count, [](const FlashSegment& left,
                                                                    const FlashSegment& right) {
            return left.offset < right.offset;
        });
        layout.bootArea = layout.segments[0].offset;
        layout.assigned += layout.bootArea;
    }
    return layout;
}
