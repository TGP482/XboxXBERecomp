#pragma once
#include <cstdint>
#include <span>
#include <vector>

namespace audio {

constexpr uint32_t kAdpcmBytes = 36;   // of a channel's block
constexpr uint32_t kAdpcmFrames = 64;  // it plays

// one 36 byte per channel IMA block, the voice plays 64 of its 65 frames
void DecodeAdpcmBlock(const uint8_t* b, int ch, int16_t* out);

// a mono Xbox ADPCM sound as stereo frames at kRate for PlayOver; empty when it is something else
std::vector<float> ReadAdpcm(std::span<const uint8_t> sound, uint32_t rate);

}  // namespace audio
