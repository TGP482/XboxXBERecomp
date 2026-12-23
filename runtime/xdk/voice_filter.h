#pragma once
// a voice's filters at the mix rate: the DLS2 mode of DSFILTERDESC and a 3D voice's I3DL2 pair
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace dsound {

constexpr float kNoDenormals = 1e-20f;  // added to every sample, silence would leave slow ones

// Filter for these two coefficients, as XAUDIO2_FILTER_PARAMETERS documents it
struct LowPass {
    float octaves = 0;  // the cutoff in 1/4096 below 8000 Hz
    float cutoff = 1;   // 2 sin(pi hz / 48000), 1 from 8000 Hz up
    float damping = 1;  // 1 / Q
    float last = 1;     // the last block's cutoff
    float low = 0;
    float band = 0;

    // a register's 16 bits each: the cutoff in 1/4096 octaves below 8000 Hz, the damping in 1/32768
    void Set(uint32_t below, uint32_t one_over_q) {
        octaves = int16_t(below);
        damping = uint16_t(one_over_q) / 32768.0f;
        Move(0);
    }
    // the cutoff this many 1/4096 octaves from where it was set
    void Move(float steps) { cutoff = std::exp2(std::min(octaves + steps, 0.0f) / 4096); }

    void Clear() { low = band = 0; }
    void Settle() { last = cutoff; }

    // part: how far the cutoff is on its way from the last block's
    float Run(float x, float part) {
        x += kNoDenormals;
        float f = last + (cutoff - last) * part;
        // titles send twice the damping with an open cutoff, unlimited that blows up
        band += f * (x - low) - std::min(f * damping, 1.0f) * band;
        low += f * band;
        return low;
    }
};

// the same filter, with a part of its band on top of the sound
struct Equalizer {
    LowPass filter;
    float gain = 0;  // at the centre, 0 leaves the sound alone

    // the centre as a cutoff, the gain in 1/8192, Q in octaves of damping
    void Set(uint32_t octaves, uint32_t units, uint32_t q) {
        filter.Set(octaves, 0x8000u >> q);
        gain = int16_t(units) / 8192.0f;
    }

    void Clear() { filter.Clear(); }
    void Settle() { filter.Settle(); }

    float Run(float x, float part) {
        filter.Run(x, part);
        return x + gain * filter.damping * filter.band;
    }
};

// a in y = x + a * (y1 - x), so that a tone of hz loses -hf mB, hf below 0. Its power there is
// (1 - a)^2 / (1 - 2a cos w + a^2), set equal to 10^(hf / 1000) and solved for a
inline float LowPassPole(float hf, float hz, float rate) {
    double power = std::pow(10.0, hf / 1000.0);
    double half = (1 - power * std::cos(6.283185307 * hz / rate)) / (1 - power);
    return float(half - std::sqrt(half * half - 1));
}

// the register's 16 bits that take a sound to hf mB at the reference frequency
inline uint32_t OnePoleCoefficient(int32_t hf, float reference) {
    if (hf >= 0) return 0;
    return std::min(uint32_t(LowPassPole(float(std::max(hf, -10000)), reference, 48000) * 65536), 0xFFFFu);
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
