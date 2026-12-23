#pragma once
// the low pass Dolby's encoder gives the sub: 120 Hz, eighth order. Dolby doesn't say which kind, this is a Butterworth
#include <cmath>
#include <cstdint>

#include "audio/audio.h"

namespace audio {

class SubFilter {
public:
    SubFilter() {
        constexpr double kPi = 3.141592653589793;
        double w = std::tan(kPi * 120 / kRate);
        for (uint32_t i = 0; i < kStages; i++) {
            double damping = 2 * std::cos(kPi * (2 * i + 1) / (4 * kStages));
            double scale = 1 / (1 + damping * w + w * w);
            stages_[i].gain = w * w * scale;
            stages_[i].back1 = 2 * (w * w - 1) * scale;
            stages_[i].back2 = (1 - damping * w + w * w) * scale;
        }
    }

    float Run(float sample) {
        double x = sample + 1e-20;  // silence would leave slow denormals
        for (Stage& s : stages_) {
            double in = s.gain * x;
            double out = in + s.sum1;
            s.sum1 = 2 * in - s.back1 * out + s.sum2;
            s.sum2 = in - s.back2 * out;
            x = out;
        }
        return float(x);
    }

private:
    static constexpr uint32_t kStages = 4;  // second order each
    struct Stage {
        double gain, back1, back2;
        double sum1 = 0;
        double sum2 = 0;
    };
    Stage stages_[kStages];
};

}  // namespace audio
