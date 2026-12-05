#include "ima_adpcm.h"

#include <algorithm>

namespace {

constexpr int Steps[] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253,
    279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060,
    1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660,
    4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487,
    12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
};
constexpr int IndexDelta[] = {-1, -1, -1, -1, 2, 4, 6, 8};
constexpr int MaxIndex = sizeof(Steps) / sizeof(Steps[0]) - 1;

}  // namespace

void encodeImaAdpcmBlock(const int16_t* samples, uint8_t* block, uint8_t& stepIndex) {
    int predictor = samples[0];
    int index = std::min<int>(stepIndex, MaxIndex);
    block[0] = uint8_t(predictor);
    block[1] = uint8_t(uint16_t(predictor) >> 8);
    block[2] = index;
    block[3] = 0;
    for (size_t i = 1; i < ImaAdpcmBlockSamples; ++i) {
        const int difference = int(samples[i]) - predictor;
        int amplitude = difference < 0 ? -difference : difference;
        const int step = Steps[index];
        int correction = step >> 3;
        uint8_t code = 0;
        for (int bit = 2; bit >= 0; --bit) {
            const int threshold = step >> (2 - bit);
            if (amplitude >= threshold) {
                code |= 1u << bit;
                correction += threshold;
                amplitude -= threshold;
            }
        }
        predictor += difference < 0 ? -correction : correction;
        predictor = std::max(-32768, std::min(32767, predictor));
        index = std::max(0, std::min(MaxIndex, index + IndexDelta[code]));
        code |= difference < 0 ? 8 : 0;
        uint8_t& byte = block[4 + (i - 1) / 2];
        if (i % 2) {
            byte = code;
        } else {
            byte |= code << 4;
        }
    }
    stepIndex = index;
}
