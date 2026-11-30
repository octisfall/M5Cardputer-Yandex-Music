// Run: c++ -std=c++11 -O2 tests/mp3_stream_test.cpp src/mp3_stream.cpp -o /tmp/hermes-mp3-test
#include "../src/mp3_stream.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <vector>

namespace {
constexpr size_t FrameCount = 18;
constexpr size_t FrameBytes = 417;
constexpr size_t TagBytes = 10000;

std::vector<uint8_t> silentMp3() {
    // MPEG-1 Layer III, 128 kb/s, 44.1 kHz, no padding. Zero side data produces silence.
    std::vector<uint8_t> input(10 + TagBytes + FrameCount * FrameBytes, 0);
    const uint8_t id3[] = {'I', 'D', '3', 3, 0, 0, 0, 0, TagBytes >> 7, TagBytes & 127};
    std::memcpy(input.data(), id3, sizeof(id3));
    for (size_t i = 0; i < FrameCount; ++i) {
        const uint8_t header[] = {0xff, 0xfb, 0x90, 0x00};
        std::memcpy(input.data() + 10 + TagBytes + i * FrameBytes, header, sizeof(header));
    }
    return input;
}

class ChunkedSource : public Mp3Source {
public:
    explicit ChunkedSource(bool interrupted) : data(silentMp3()), end(interrupted ? -2 : -1) {}

    int read(uint8_t* dest, size_t size) override {
        if (cursor == data.size()) {
            return end;
        }
        if (++calls % 4 == 1) {
            return 0;
        }
        const size_t count = std::min({size, data.size() - cursor, (calls * 137) % 1536 + 1});
        std::memcpy(dest, data.data() + cursor, count);
        cursor += count;
        return int(count);
    }

    const std::vector<uint8_t> data;
private:
    const int end;
    size_t cursor = 0;
    size_t calls = 0;
};

void checkStream(bool interrupted) {
    ChunkedSource source(interrupted);
    Mp3Stream stream(source, 0);
    assert(stream.ready());
    uint8_t pcm[2048];
    size_t pcmSize = 0;
    for (int attempt = 0; attempt < 1000; ++attempt) {
        const int count = stream.read(pcm, sizeof(pcm));
        if (count < 0) {
            assert(count == (interrupted ? -2 : -1));
            assert(stream.rate() == 44100);
            assert(stream.receivedBytes() == source.data.size());
            assert(pcmSize == FrameCount * 1152 * sizeof(int16_t));
            return;
        }
        assert(std::all_of(pcm, pcm + count, [](uint8_t value) { return value == 0; }));
        pcmSize += count;
    }
    assert(false && "decoder did not reach end of input");
}
}  // namespace

int main() {
    checkStream(false);
    checkStream(true);
}
