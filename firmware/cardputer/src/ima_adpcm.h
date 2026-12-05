#pragma once

#include <cstddef>
#include <cstdint>

constexpr size_t ImaAdpcmBlockBytes = 260;
constexpr size_t ImaAdpcmBlockSamples = 1 + (ImaAdpcmBlockBytes - 4) * 2;

struct ImaAdpcmWavHeader {
    char riff[4] = {'R', 'I', 'F', 'F'};
    uint32_t riffBytes;
    char wave[4] = {'W', 'A', 'V', 'E'};
    char format[4] = {'f', 'm', 't', ' '};
    uint32_t formatBytes = 20;
    uint16_t encoding = 0x11;
    uint16_t channels = 1;
    uint32_t sampleRate;
    uint32_t bytesPerSecond;
    uint16_t blockBytes = ImaAdpcmBlockBytes;
    uint16_t bitsPerSample = 4;
    uint16_t extraFormatBytes = 2;
    uint16_t samplesPerBlock = ImaAdpcmBlockSamples;
    char fact[4] = {'f', 'a', 'c', 't'};
    uint32_t factBytes = 4;
    uint32_t sampleCount;
    char data[4] = {'d', 'a', 't', 'a'};
    uint32_t dataBytes;
};

static_assert(sizeof(ImaAdpcmWavHeader) == 60, "IMA ADPCM WAV header must be 60 bytes");

void encodeImaAdpcmBlock(const int16_t* samples, uint8_t* block, uint8_t& stepIndex);
