#pragma once
// the library's HRTF, its tables read from the title's own image: every XDK links the same ones
#include <xmmintrin.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

namespace dsound {

// rows of 32 bytes in pairs: the ear away from the sound, then the ear towards it
class HrtfTables {
public:
    static constexpr uint32_t kRowBytes = 32;

    void Find(std::span<const uint8_t> xbe) {
        constexpr size_t kRowsBytes = 1111 * 2 * kRowBytes;
        constexpr size_t kIndexBytes = 61 * 31 * 2;
        constexpr size_t kLightAt = 0x8340;  // the full set holds the light one
        constexpr size_t kLightBytes = 61 * 2 * kRowBytes;
        rows_ = FindTable(xbe, kRowsBytes + kIndexBytes, 0x3ECD1771B1DDC4E4, 0x0AC05737923A7026);
        if (rows_) index_ = rows_ + kRowsBytes;
        light_ = rows_ ? rows_ + kLightAt : FindTable(xbe, kLightBytes, 0x372DC36504578B8D, 0xFF34490BD95C2D9D);
    }

    // the pair for degrees to either side and up or down, null without tables. With crosstalk pairs of its own in
    // front and behind a surround console folds the back to the front
    const uint8_t* Pair(float side, float up, bool light, bool surround) const {
        if (!(side <= 180 && std::fabs(up) <= 90)) side = up = 0;  // a sound placed at NaN
        if (light || !rows_) {
            if (!light_) return nullptr;
            return light_ + (180 - Fold(Round(side, 3), surround)) / 3 * 2 * kRowBytes;
        }
        int height = Round(std::fabs(up), 6);
        int step = height <= 30 ? 3 : height <= 60 ? 6 : 12;
        int azimuth = height == 90 ? 0 : Fold(Round(side, step), surround);
        // 61 azimuths of 31 elevations
        int at = azimuth / 3 * 31 + ((up < 0 ? -height : height) + 90) / 6;
        return rows_ + (index_[at * 2] | index_[at * 2 + 1] << 8) * kRowBytes;
    }

private:
    static int Round(float degrees, int step) { return int(degrees + step / 2.0f) / step * step; }
    static int Fold(int azimuth, bool surround) { return surround && azimuth > 90 ? 180 - azimuth : azimuth; }

    // FNV-1a
    static uint64_t Hash(const uint8_t* data, size_t bytes) {
        uint64_t h = 0xCBF29CE484222325;
        for (size_t i = 0; i < bytes; i++) h = (h ^ data[i]) * 0x100000001B3;
        return h;
    }

    // by the hash of its first bytes and of all of them
    static const uint8_t* FindTable(std::span<const uint8_t> xbe, size_t bytes, uint64_t first, uint64_t all) {
        constexpr size_t kFirstBytes = 32;
        for (size_t at = 0; at + bytes <= xbe.size(); at += 4) {
            if (Hash(&xbe[at], kFirstBytes) == first && Hash(&xbe[at], bytes) == all) return &xbe[at];
        }
        return nullptr;
    }

    const uint8_t* rows_ = nullptr;
    const uint8_t* index_ = nullptr;
    const uint8_t* light_ = nullptr;
};

// one ear's filter: 31 taps, then the delay in samples
class EarFilter {
public:
    static constexpr uint32_t kReach = 64;  // samples it reads back, the longest delay is 32

    // a null row changes nothing
    explicit EarFilter(const uint8_t* row) {
        if (!row) {
            taps_[kTaps - 1] = 1;
            return;
        }
        for (uint32_t k = 0; k < kTaps - 1; k++) taps_[kTaps - 1 - k] = Tap(row[k]);
        delay_ = std::min<uint32_t>(row[kTaps - 1], kReach - kTaps);
    }

    // latest: the newest of kReach samples
    float Run(const float* latest) const {
        const float* x = latest - delay_ - (kTaps - 1);
        __m128 four = _mm_setzero_ps();
        for (uint32_t k = 0; k < kTaps; k += 4) {
            four = _mm_add_ps(four, _mm_mul_ps(_mm_loadu_ps(taps_ + k), _mm_loadu_ps(x + k)));
        }
        float sum[4];
        _mm_storeu_ps(sum, four);
        return sum[0] + sum[1] + sum[2] + sum[3];
    }

private:
    // a small float: sign, 3 bit exponent, 4 bit mantissa
    static float Tap(uint8_t bits) {
        int exponent = bits >> 4 & 7;
        int mantissa = bits & 15;
        int size = exponent ? (16 + mantissa) << (exponent - 1) : mantissa;
        return float(bits & 0x80 ? -size : size) / 2048;
    }

    static constexpr uint32_t kTaps = 32;
    float taps_[kTaps] = {};  // oldest sample's first
    uint32_t delay_ = 0;
};

}  // namespace dsound
