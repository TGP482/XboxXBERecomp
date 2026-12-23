#pragma once
// the low pass Dolby's encoder gives the sub. ATSC A/52 names an eighth order elliptic filter at 120 Hz, how much it
// ripples is not known: this one has 0.1 dB and is 80 dB down from 168 Hz
#include <cmath>
#include <cstdint>
#include <numbers>

#include "audio/audio.h"

namespace audio {

class SubFilter {
public:
    SubFilter() {
        const double w = std::tan(std::numbers::pi * 120 / kRate);
        for (uint32_t i = 0; i < kStages; i++) {
            const Section& of = kSections[i];
            double zero = of.zero * w * w;
            double pole = of.pole * w * w;
            double scale = 1 / (1 + of.damping * w + pole);
            double gain = of.pole / of.zero * scale;  // 0 dB at 0 Hz
            stages_[i].in0 = gain * (1 + zero);
            stages_[i].in1 = gain * 2 * (zero - 1);
            stages_[i].back1 = scale * 2 * (pole - 1);
            stages_[i].back2 = scale * (1 - of.damping * w + pole);
        }
    }

    float Run(float sample) {
        double x = sample + 1e-20;  // silence would leave slow denormals
        for (Stage& s : stages_) {
            double out = s.in0 * x + s.sum1;
            s.sum1 = s.in1 * x - s.back1 * out + s.sum2;
            s.sum2 = s.in0 * x - s.back2 * out;
            x = out;
        }
        return float(x);
    }

private:
    static constexpr uint32_t kStages = 4;
    // (s * s + zero) / (s * s + damping * s + pole) for a corner of 1
    struct Section {
        double zero;
        double damping;
        double pole;
    };
    static constexpr Section kSections[kStages] = {
        {2.02292114, 0.08537296, 1.04903126},
        {2.58208620, 0.28505373, 0.86697252},
        {5.08162075, 0.53944328, 0.52830541},
        {37.39004016, 0.75813088, 0.20894359},
    };
    struct Stage {
        double in0;
        double in1;
        double back1;
        double back2;
        double sum1 = 0;
        double sum2 = 0;
    };
    Stage stages_[kStages];
};

}  // namespace audio
