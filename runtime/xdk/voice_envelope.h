#pragma once
// a voice's levels: the chip's gain table and SetEG's volume envelope, a DSENVELOPEDESC
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace dsound {

// Attenuation to level, as measured on a console: 12 bits at whole dB with straight lines between, from 48 dB on one
// line to silence at 63
class GainTable {
public:
    static constexpr float kEnd = 63;

    GainTable() {
        for (uint32_t db = 0; db <= kBend; db++) whole_[db] = float(std::round(4095 * std::pow(10.0, db / -20.0)));
    }

    float At(float down) const {
        if (down <= 0) return 1;
        if (down >= kEnd) return 0;
        float level = whole_[kBend] * (kEnd - down) / (kEnd - kBend);
        if (down < kBend) {
            uint32_t db = uint32_t(down);
            level = whole_[db] + (whole_[db + 1] - whole_[db]) * (down - float(db));
        }
        return std::floor(level * 4) / 16384;
    }

private:
    static constexpr uint32_t kBend = 48;
    float whole_[kBend + 1];  // in 1/4096
};

// steps once a frame of 32 samples, its curves are those measured on a console
class Envelope {
public:
    void Set(const uint32_t* desc) {
        start_ = std::min<uint32_t>(desc[1], kHold);
        for (uint32_t stage = kDelay; stage <= kRelease; stage++) rate_[stage] = desc[stage + 1] % 4096;
        sustain_ = float(desc[7] % 256) / 255;
    }

    void Start() {
        Enter(start_);
        level_ = Level();
    }
    void Release() {
        fade_from_ = level_;
        Enter(rate_[kRelease] ? kRelease : kEnded);
    }
    bool Released() const { return stage_ >= kRelease; }
    bool Ended() const { return stage_ == kEnded; }
    uint32_t StageNow() const { return stage_; }
    float LevelNow() const { return level_; }
    // skips to the sustain, for a voice that was already playing
    void Settle() {
        Enter(start_ == kOff ? kOff : kDecay);
        frame_ = 16 * 4096;
        level_ = Level();
    }

    // the level the next frame ends with
    float Next() {
        frame_++;
        while (frame_ > Frames()) Enter(stage_ + 1, 1);
        level_ = Level();
        return level_;
    }

private:
    // in the order of DSENVELOPEDESC. The decay stays at the sustain
    enum Stage : uint32_t { kOff, kDelay, kAttack, kHold, kDecay, kRelease, kEnded };

    void Enter(uint32_t stage, uint32_t frame = 0) {
        stage_ = stage;
        frame_ = frame;
    }

    uint32_t Frames() const {
        uint32_t rate = rate_[stage_];
        if (stage_ == kDelay || stage_ == kHold) return 16 * rate + 1;
        if (stage_ == kAttack) return 16 * rate;
        if (stage_ == kRelease) return 15 * rate;
        return UINT32_MAX;
    }

    // at the end of this frame
    float Level() const {
        float rate = float(rate_[stage_]);
        float frame = float(frame_);
        switch (stage_) {
        case kDelay:
        case kEnded: return 0;
        case kAttack: return rate ? frame / (16 * rate) : 0;
        case kDecay: return std::max(sustain_, rate ? std::exp(-frame / (2 * rate)) : float(frame <= 1));
        case kRelease: {
            // holds for a frame, falls, then runs to silence in a straight line
            float bend = 11 * rate;
            float fall = std::exp(-(std::min(frame, bend) - 1) / (2 * rate));
            float rest = std::min((15 * rate - frame) / (4 * rate), 1.0f);
            return fade_from_ * fall * rest;
        }
        default: return 1;
        }
    }

    uint32_t start_ = kOff;
    uint32_t rate_[kEnded + 1] = {};  // by stage, in 16 frames
    float sustain_ = 1;
    uint32_t stage_ = kOff;
    uint32_t frame_ = 0;  // of this stage
    float level_ = 1;
    float fade_from_ = 1;
};

}  // namespace dsound
