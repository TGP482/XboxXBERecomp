#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

// The title's DSP effects image (XAudioDownloadEffectsImage) run on the host: the effects the image chains after the
// voice processor, recognised by their code. Called under DirectSound's lock.
namespace dsp {

constexpr uint32_t kBins = 32;   // mix bins, DSMIXBIN 0..31
constexpr uint32_t kFrame = 32;  // samples the DSP runs each effect on at once

// the library's own numbers in the title's file, needed before Load
void FindNumbers(std::span<const uint8_t> xbe);
// table: offset of the image's effect descriptor table; states: each effect's state segment in guest memory, the
// image's state copied in; reverb: the I3DL2 reverb's effect index from DSEFFECTIMAGELOC, -1 for none
void Load(const std::vector<uint8_t>& img, size_t table, const std::vector<uint32_t>& states, int32_t reverb);
bool Loaded();
// DSI3DL2LISTENER as 12 floats, for one of the image's reverbs or for the listener's
void SetReverb(uint32_t effect, const float* p);
void SetListener(const float* p);
bool HasListener();
// headphones need no cancelling between the speakers
void SetHeadphones(bool on);
// frames of kBins interleaved: the voice processor's mix in, the speaker bins 0..5 out
void Run(float* bins, uint32_t frames);
// a bin's kFrame samples as the effects last left them
const float* LastFrame(uint32_t bin);
// an effect for voices.txt: its kind, the bins it reads and writes and its numbers. bytes: of its state
std::string Describe(uint32_t effect, uint32_t bytes);

}  // namespace dsp
