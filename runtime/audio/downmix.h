#pragma once
// the console's stereo and mono downmix of the six speaker bins
#include <algorithm>
#include <numbers>

#include "audio/audio.h"

namespace audio {

// the DSPs hold fractions of full scale, no more
inline float CutAtFullScale(float x) { return std::clamp(x, -1.0f, 1.0f); }

struct FrontPair {
    float left;
    float right;
};

// centre and back pair at -3 dB, no sub, cut once after all are added. Mono is the average of both sides
inline FrontPair Downmix(const float* speakers, bool mono) {
    constexpr float kMinus3Db = std::numbers::sqrt2_v<float> / 2;
    float left = speakers[0] + kMinus3Db * (speakers[2] + speakers[4]);
    float right = speakers[1] + kMinus3Db * (speakers[2] + speakers[5]);
    if (mono) left = right = (left + right) / 2;
    return {CutAtFullScale(left), CutAtFullScale(right)};
}

}  // namespace audio
