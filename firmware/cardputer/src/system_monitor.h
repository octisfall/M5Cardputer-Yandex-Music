#pragma once

#include <Arduino.h>

constexpr size_t MonitorTaskLimit = 20;
constexpr size_t MonitorTaskNameSize = 16;
constexpr size_t MonitorTrackedStackLimit = 6;

struct CpuTaskSample {
    char name[MonitorTaskNameSize]{};
    uint8_t load = 0;
};

struct CpuSample {
    uint8_t core[2]{};
    uint8_t load = 0;
    bool available = false;
    size_t taskCount = 0;
    CpuTaskSample tasks[MonitorTaskLimit]{};
};

struct TaskStackSample {
    char name[MonitorTaskNameSize]{};
    uint32_t reserved = 0;
    uint32_t peak = 0;
};

struct RamDetails {
    uint32_t staticData = 0;
    uint32_t psramUsed = 0;
    uint32_t psramTotal = 0;
    size_t totalTasks = 0;
    size_t stackCount = 0;
    TaskStackSample stacks[MonitorTrackedStackLimit + portNUM_PROCESSORS]{};
};

enum class FlashKind { App, Nvs, Ota, Spiffs, CoreDump, Other };

struct FlashSegment {
    char label[17]{};
    uint32_t offset = 0;
    uint32_t size = 0;
    uint32_t used = 0;
    uint32_t capacity = 0;
    FlashKind kind = FlashKind::Other;
    bool usageKnown = false;
    bool hasImageHeader = false;
    bool runningApp = false;
};

struct FlashLayout {
    uint32_t total = 0;
    uint32_t assigned = 0;
    uint32_t bootArea = 0;
    uint32_t appImage = 0;
    size_t count = 0;
    FlashSegment segments[16]{};
};

void beginCpuMonitor();
void endCpuMonitor();
void collectCpuSample(CpuSample& result);
void trackTaskStack(uint32_t stackBytes);
void untrackTaskStack();
void collectRamDetails(RamDetails& result);
FlashLayout readFlashLayout();
bool updateFlashUsage(FlashLayout& layout);
