// Xbox ADPCM, the format of most of a title's sounds
#include "audio/adpcm.h"

#include <algorithm>

#include "audio/audio.h"
#include "xdk/resampler.h"

namespace audio {

namespace {

const int kIndex[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};
const int kStep[89] = {7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,    28,
                       31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
                       130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,   494,
                       544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
                       2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,
                       9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};

}  // namespace

void DecodeAdpcmBlock(const uint8_t* b, int ch, int16_t* out) {
    for (int c = 0; c < ch; c++) {
        int pred = int16_t(b[c * 4] | b[c * 4 + 1] << 8), idx = std::min<int>(b[c * 4 + 2], 88);
        out[c] = int16_t(pred);
        const uint8_t* d = b + ch * 4;
        for (int k = 0; k < 8; k++)
            for (int j = 0; j < 8; j++) {
                int n = (d[(k * ch + c) * 4 + j / 2] >> ((j & 1) * 4)) & 15;
                int step = kStep[idx], diff = step >> 3;
                if (n & 1) diff += step >> 2;
                if (n & 2) diff += step >> 1;
                if (n & 4) diff += step;
                pred = std::clamp(n & 8 ? pred - diff : pred + diff, -32768, 32767);
                idx = std::clamp(idx + kIndex[n], 0, 88);
                out[(1 + k * 8 + j) * ch + c] = int16_t(pred);
            }
    }
}

std::vector<float> ReadAdpcm(std::span<const uint8_t> sound, uint32_t rate) {
    constexpr uint8_t kLastStep = 88;
    constexpr size_t kPoints = dsound::Resampler::kPoints;
    constexpr size_t kBefore = kPoints / 2 - 1;  // samples the curve takes ahead of the point

    if (!rate) return {};
    std::vector<float> in(kBefore);
    for (; sound.size() >= kAdpcmBytes; sound = sound.subspan(kAdpcmBytes)) {
        if (sound[2] > kLastStep || sound[3]) return {};  // a block starts with its sample, step and a zero
        int16_t block[kAdpcmFrames + 1];
        DecodeAdpcmBlock(sound.data(), 1, block);
        for (uint32_t i = 0; i < kAdpcmFrames; i++) in.push_back(block[i] / 32768.0f);
    }
    size_t frames = in.size() - kBefore;
    in.resize(in.size() + kPoints);

    double speed = double(rate) / kRate;
    std::vector<float> out(size_t(double(frames) / speed) * 2);
    for (size_t i = 0; i < out.size(); i += 2) {
        double at = double(i / 2) * speed;
        size_t whole = size_t(at);
        out[i] = out[i + 1] = dsound::Resampler(float(at - double(whole))).Run(&in[whole]);
    }
    return out;
}

}  // namespace audio
