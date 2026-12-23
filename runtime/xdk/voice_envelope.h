#pragma once
// a voice's volume envelope, SetEG's DSENVELOPEDESC
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace dsound {

// steps once a frame of 32 samples and goes there in a straight line, its curves are those measured on a console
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
        sample_ = 0;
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

    // the level of the next sample
    float Next() {
        if (sample_ == 0) {
            last_level_ = level_;
            frame_++;
            while (frame_ > Frames()) Enter(stage_ + 1, 1);
            level_ = Level();
        }
        float level = last_level_ + (level_ - last_level_) * float(sample_) / kFrameSamples;
        sample_ = (sample_ + 1) % kFrameSamples;
        return level;
    }

private:
    // in the order of DSENVELOPEDESC. The decay stays at the sustain
    enum Stage : uint32_t { kOff, kDelay, kAttack, kHold, kDecay, kRelease, kEnded };
    static constexpr uint32_t kFrameSamples = 32;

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
    uint32_t frame_ = 0;   // of this stage
    uint32_t sample_ = 0;  // of this frame
    float last_level_ = 1;
    float level_ = 1;
    float fade_from_ = 1;
};

}  // namespace dsound
