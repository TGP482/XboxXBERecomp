#pragma once
// a voice's low pass, the DLS2 mode of DSFILTERDESC, at the mix rate
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace dsound {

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
        x += 1e-20f;  // silence would leave slow denormals
        band += cutoff * (x - low - damping * band);
        low += cutoff * band;
        return low;
    }
};

}  // namespace dsound
