#pragma once
// one of a voice's two slow waves, SetLFO's DSLFODESC, with the shape and units measured on a console
#include <cmath>
#include <cstdint>

namespace dsound {

struct Lfo {
    uint32_t delay = 0;  // in frames of 32 samples
    uint32_t delta = 0;  // of the phase a frame, 65536 is a whole wave
    // how far it takes each: 32 pitch steps, 256 cutoff steps and 1/8 dB a unit
    int8_t pitch = 0, cutoff = 0, volume = 0;
    uint32_t waited = 0;
    uint32_t phase = 0;

    void Set(const uint32_t* desc) {
        delay = desc[1] % 32768;
        delta = desc[2] % 1024;
        pitch = int8_t(desc[3]);
        cutoff = int8_t(desc[4]);
        volume = int8_t(desc[5]);
    }

    void Start() { waited = phase = 0; }
    bool Moves() const { return pitch || cutoff || volume; }

    // the next frame's place on a triangle from -1 to 1 that rises first
    float Next() {
        if (waited < delay) {
            waited++;
            return 0;
        }
        phase += delta;
        return 1 - std::fabs(float((phase + 0x4000) % 0x10000) / 0x4000 - 2);
    }
};

}  // namespace dsound
