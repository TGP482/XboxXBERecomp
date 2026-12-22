#pragma once
#include <cstdint>

namespace dsound {

// a host stream that took a packet since it went quiet and is not paused, for hooks replacing library internals
bool StreamPlaying(uint32_t stream);
// the library voice's stop on a host stream: quiet with its packets kept, until the title flushes it
void StopStream(uint32_t stream);

constexpr uint32_t kMixBins = 32;  // DSMIXBIN 0 to 31, the speakers first in audio::kChannels' order

// changes the mix on the output thread, before the speakers' bins go out: frames of kMixBins interleaved at 48 kHz
using MixHook = void (*)(float* bins, uint32_t frames);
// from GameInfo::init. effects: the hook plays the crosstalk bins and the effect sends itself, in place of the title's
// effects image
void SetMixHook(MixHook hook, bool effects = false);

}  // namespace dsound
