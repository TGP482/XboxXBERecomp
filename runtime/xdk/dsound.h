#pragma once
#include <cstdint>

namespace dsound {

// XC_AUDIO_FLAGS for the speakers in use. Opens the output if nothing has yet
uint32_t AudioFlags();

// a host stream that took a packet since it went quiet and is not paused, for hooks replacing library internals
bool StreamPlaying(uint32_t stream);
// the library voice's stop on a host stream: quiet with its packets kept, until the title flushes it
void StopStream(uint32_t stream);
// silences a host stream for as long as muted says, asked each block; its packets still play out
void MuteStream(uint32_t stream, bool (*muted)());

// How long a title's frames are on the console, for one that sends the reverb its room every frame: each room starts the
// reverb's delays over, and more often than that it crackles. 0 takes every room as it comes
void SetRoomPace(float seconds);

constexpr uint32_t kMixBins = 32;  // DSMIXBIN 0 to 31, the speakers first in audio::kChannels' order

// changes the mix on the output thread, before the speakers' bins go out: frames of kMixBins interleaved at 48 kHz
using MixHook = void (*)(float* bins, uint32_t frames);
// from GameInfo::init. effects: the hook plays the crosstalk bins and the effect sends itself, in place of the title's
// effects image
void SetMixHook(MixHook hook, bool effects = false);

}  // namespace dsound
