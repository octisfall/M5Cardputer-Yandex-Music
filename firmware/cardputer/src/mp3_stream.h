#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

class Mp3Source {
public:
    virtual ~Mp3Source() = default;
    // Positive bytes, zero while waiting, -1 at EOF, -2 on an interrupted read.
    virtual int read(uint8_t* dest, size_t size) = 0;
    virtual bool seek(uint32_t positionMs, uint32_t durationMs, uint32_t& skipMs) { return false; }
};

class Mp3Stream {
public:
    Mp3Stream(Mp3Source& source, uint32_t startMs);
    ~Mp3Stream();
    bool ready() const { return bool(decoder); }
    // Select the source and seek once, before entering the decode loop.
    void prepare(Mp3Source& input, uint32_t startMs);
    bool seek(uint32_t positionMs, uint32_t durationMs);
    int read(uint8_t* dest, size_t size);
    uint32_t rate() const;
    uint32_t receivedBytes() const;

private:
    struct Decoder;
    Mp3Source* source;
    std::unique_ptr<Decoder> decoder;
    uint32_t resumeMs;
    uint32_t received = 0;
};
