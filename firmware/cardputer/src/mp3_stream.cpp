#include "mp3_stream.h"

#include <algorithm>
#include <cstring>
#include <new>

// lieff/minimp3, commit 48e3a085f0e1a99446b34614e1e7f17f09dc2e82 (CC0).
#define MINIMP3_ONLY_MP3
#define MINIMP3_NO_SIMD
#define MINIMP3_IMPLEMENTATION
#include "vendor/minimp3.h"

struct Mp3Stream::Decoder {
    static constexpr size_t InitialBytes = 4096;
    static constexpr size_t FrameLookahead = 2048;
    uint8_t compressed[InitialBytes];
    int16_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
    mp3dec_t mp3{};
    size_t begin = 0;
    size_t end = 0;
    size_t pcmBegin = 0;
    size_t pcmEnd = 0;
    size_t tagBytes = 0;
    uint32_t rate = 0;
    uint32_t skipSamples = 0;
    bool checkedTag = false;
    bool ended = false;
    bool truncated = false;
};

Mp3Stream::Mp3Stream(Mp3Source& source, uint32_t startMs)
    : source(&source), decoder(new (std::nothrow) Decoder), resumeMs(startMs) {}

Mp3Stream::~Mp3Stream() = default;

void Mp3Stream::prepare(Mp3Source& input, uint32_t startMs) {
    source = &input;
    resumeMs = startMs;
}

bool Mp3Stream::seek(uint32_t positionMs, uint32_t durationMs) {
    uint32_t skipMs = 0;
    if (!source->seek(positionMs, durationMs, skipMs)) {
        return false;
    }
    new (decoder.get()) Decoder;
    resumeMs = skipMs;
    received = 0;
    return true;
}

uint32_t Mp3Stream::rate() const {
    return decoder ? decoder->rate : 0;
}

uint32_t Mp3Stream::receivedBytes() const {
    return received;
}

// A return of zero means more network data is needed, -1 means EOF, and -2 means an error.
int Mp3Stream::read(uint8_t* dest, size_t size) {
    if (!decoder) {
        return -2;
    }
    auto& d = *decoder;
    if (d.pcmBegin < d.pcmEnd) {
        const size_t count = std::min(size, d.pcmEnd - d.pcmBegin);
        std::memcpy(dest, reinterpret_cast<const uint8_t*>(d.pcm) + d.pcmBegin, count);
        d.pcmBegin += count;
        return count;
    }

    if (!d.ended) {
        const size_t lookahead = d.rate ? Decoder::FrameLookahead : Decoder::InitialBytes;
        if (d.end - d.begin < lookahead) {
            if (d.begin) {
                std::memmove(d.compressed, d.compressed + d.begin, d.end - d.begin);
                d.end -= d.begin;
                d.begin = 0;
            }
            const int count = source->read(d.compressed + d.end, sizeof(d.compressed) - d.end);
            if (count > 0) {
                d.end += count;
                received += count;
            } else if (count < 0) {
                d.ended = true;
                d.truncated = count != -1;
            }
        }
    }
    if (!d.checkedTag) {
        if (d.end < 10 && !d.ended) {
            return 0;
        }
        d.checkedTag = true;
        if (d.end >= 10 && !std::memcmp(d.compressed, "ID3", 3)) {
            const uint8_t* tag = d.compressed + 6;
            if ((tag[0] | tag[1] | tag[2] | tag[3]) & 0x80) {
                return -2;
            }
            d.tagBytes = 10 + (size_t(tag[0]) << 21 | size_t(tag[1]) << 14 | size_t(tag[2]) << 7 | tag[3]);
            if (d.compressed[5] & 0x10) {
                d.tagBytes += 10;
            }
        }
    }
    const size_t skip = std::min(d.tagBytes, d.end - d.begin);
    d.begin += skip;
    d.tagBytes -= skip;
    if (d.begin == d.end) {
        return d.ended ? (d.truncated || !d.rate ? -2 : -1) : 0;
    }
    const size_t lookahead = d.rate ? Decoder::FrameLookahead : Decoder::InitialBytes;
    if (!d.ended && d.end - d.begin < lookahead) {
        return 0;
    }
    // An empty destination primes the first frame while keeping it for playback.
    for (;;) {
        mp3dec_frame_info_t info{};
        const int samples = mp3dec_decode_frame(&d.mp3, d.compressed + d.begin, d.end - d.begin,
                                               d.pcm, &info);
        if (info.frame_bytes <= 0) {
            return d.ended ? (d.truncated || !d.rate ? -2 : -1) : 0;
        }
        d.begin += info.frame_bytes;
        if (samples > 0) {
            if (info.hz < 8000 || info.hz > 48000 || (d.rate && uint32_t(info.hz) != d.rate)) {
                return -2;
            }
            if (!d.rate) {
                d.rate = info.hz;
                d.skipSamples = uint64_t(resumeMs) * d.rate / 1000;
            }
            if (info.channels == 2) {
                for (int i = 0; i < samples; ++i) {
                    d.pcm[i] = (int32_t(d.pcm[2 * i]) + d.pcm[2 * i + 1]) / 2;
                }
            }
            const size_t unplayed = std::min<size_t>(d.skipSamples, samples);
            d.skipSamples -= unplayed;
            d.pcmBegin = unplayed * sizeof(int16_t);
            d.pcmEnd = samples * sizeof(int16_t);
            if (d.pcmBegin < d.pcmEnd) {
                const size_t count = std::min(size, d.pcmEnd - d.pcmBegin);
                if (count) {
                    std::memcpy(dest, reinterpret_cast<const uint8_t*>(d.pcm) + d.pcmBegin, count);
                    d.pcmBegin += count;
                }
                return count;
            }
        }
        if (d.begin == d.end) {
            return d.ended ? (d.truncated || !d.rate ? -2 : -1) : 0;
        }
        if (!d.ended && d.end - d.begin < Decoder::FrameLookahead) {
            return 0;
        }
    }
}
