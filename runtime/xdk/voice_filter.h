#pragma once
// a voice's filters at the mix rate: the DLS2 mode of DSFILTERDESC and a 3D voice's I3DL2 pair
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace dsound {

constexpr float kNoDenormals = 1e-20f;  // added to every sample, silence would leave slow ones

// Filter for these two coefficients, as XAUDIO2_FILTER_PARAMETERS documents it
struct LowPass {
    float cutoff = 1;   // 2 sin(pi hz / 48000), 1 from 8000 Hz up
    float damping = 1;  // 1 / Q
    float low = 0;
    float band = 0;

    // a register's 16 bits each: the cutoff in 1/4096 octaves below 8000 Hz, the damping in 1/32768
    void Set(uint32_t octaves, uint32_t one_over_q) {
        cutoff = std::exp2(std::min<float>(int16_t(octaves), 0) / 4096);
        // titles send twice the damping with an open cutoff, unlimited that blows up
        damping = std::min(uint16_t(one_over_q) / 32768.0f, 1 / cutoff);
    }

    void Clear() { low = band = 0; }

    float Run(float x) {
        x += kNoDenormals;
        band += cutoff * (x - low - damping * band);
        low += cutoff * band;
        return low;
    }
};

// the register's 16 bits that take a sound to hf mB at the reference frequency, worked out as the library does
inline uint32_t OnePoleCoefficient(int32_t hf, float reference) {
    hf = std::clamp(hf, -10000, 0);
    if (hf == 0) return 0;
    // 10^(hf / 1000) with the library's constants
    double power = float(std::exp2(3.321928f * double(float(hf * 2 * double(0.0005f)))));
    double c = std::cos(reference / 48000.0 * 6.28318548f);
    double root = std::sqrt((1 - c) * power * 2 - (1 - c * c) * power * power);
    return std::min(uint32_t(float((1 - power * c - root) / (1 - power) * 65536)), 0xFFFFu);
}

struct OnePole {
    float last = 0;

    float Run(float x, uint32_t coefficient) {
        x += kNoDenormals;
        last = x + (last - x) * float(coefficient) / 65536;
        return last;
    }
};

}  // namespace dsound
