#pragma once
// the voices' resampler: a curve through the 8 samples around the point, as measured on a console
#include <xmmintrin.h>

#include <cstdint>

namespace dsound {

struct Resampler {
    static constexpr uint32_t kPoints = 8;

    // t: how far the point is from the 4th sample to the 5th. Lagrange's weights
    explicit Resampler(float t) {
        // one over the product of a sample's distances to the others
        static constexpr float kApart[kPoints] = {-1 / 5040.0f, 1 / 720.0f,  -1 / 240.0f, 1 / 144.0f,
                                                  -1 / 144.0f,  1 / 240.0f, -1 / 720.0f, 1 / 5040.0f};
        float at = 3 + t;
        float before = 1;
        for (uint32_t i = 0; i < kPoints; i++) {
            weight_[i] = before * kApart[i];
            before *= at - float(i);
        }
        float after = 1;
        for (uint32_t i = kPoints; i-- > 0;) {
            weight_[i] *= after;
            after *= at - float(i);
        }
    }

    // oldest sample first
    float Run(const float* samples) const {
        __m128 low = _mm_mul_ps(_mm_loadu_ps(weight_), _mm_loadu_ps(samples));
        __m128 high = _mm_mul_ps(_mm_loadu_ps(weight_ + 4), _mm_loadu_ps(samples + 4));
        float four[4];
        _mm_storeu_ps(four, _mm_add_ps(low, high));
        return four[0] + four[1] + four[2] + four[3];
    }

private:
    float weight_[kPoints];
};

}  // namespace dsound
