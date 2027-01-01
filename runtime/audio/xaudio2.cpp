// mixer output through XAudio2
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmreg.h>
#include <xaudio2.h>

#include <atomic>
#include <chrono>
#include <future>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include "audio/audio.h"
#include "audio/downmix.h"
#include "audio/sub_filter.h"
#include "core/log.h"

namespace audio {

namespace {

constexpr DWORD kFront = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY;
constexpr DWORD kBack = SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT;
constexpr DWORD kSide = SPEAKER_SIDE_LEFT | SPEAKER_SIDE_RIGHT;
// the speaker of each source channel, in the bins' order
constexpr DWORD kSourceSpeaker[kChannels] = {SPEAKER_FRONT_LEFT, SPEAKER_FRONT_RIGHT, SPEAKER_FRONT_CENTER,
                                             SPEAKER_LOW_FREQUENCY, SPEAKER_BACK_LEFT, SPEAKER_BACK_RIGHT};
constexpr uint32_t kSub = 3;  // its source channel

std::atomic<bool> g_surround{false};
std::atomic<bool> g_mono{false};
std::atomic<uint32_t> g_mode{kOutputAuto};
std::atomic<bool> g_mode_changed{false};
std::atomic<bool> g_paused{false};

struct Over {
    std::span<const float> samples;
    float volume;
    size_t at = 0;
};
std::mutex g_over_lock;
std::vector<Over> g_over;

void AddOver(float* mix, uint32_t frames) {
    std::lock_guard lock(g_over_lock);
    for (Over& o : g_over) {
        for (uint32_t i = 0; i < frames && o.at < o.samples.size(); i++, o.at += 2) {
            float* speakers = mix + i * kChannels;
            speakers[0] = CutAtFullScale(speakers[0] + o.samples[o.at] * o.volume);
            speakers[1] = CutAtFullScale(speakers[1] + o.samples[o.at + 1] * o.volume);
        }
    }
    std::erase_if(g_over, [](const Over& o) { return o.at >= o.samples.size(); });
}

// XAudio2 stops for good once its device goes (unplugged, an HDMI display changing mode)
struct DeviceWatch : IXAudio2EngineCallback {
    std::atomic<bool> lost{false};
    void STDMETHODCALLTYPE OnProcessingPassStart() override {}
    void STDMETHODCALLTYPE OnProcessingPassEnd() override {}
    void STDMETHODCALLTYPE OnCriticalError(HRESULT) override { lost = true; }
};
DeviceWatch g_device;

constexpr uint32_t kFrames = 32;  // a step, the console's own: what the title changes is heard from the next one on
constexpr uint32_t kSteps = 3;    // in a buffer, as XAudio2 queues only so many of them
using Steps = std::chrono::duration<int64_t, std::ratio<kFrames, kRate>>;
constexpr uint32_t kRetrySteps = kRate / kFrames;  // a second between tries to open a device

struct Output {
    IXAudio2* xa = nullptr;
    IXAudio2MasteringVoice* master = nullptr;
    IXAudio2SourceVoice* voice = nullptr;
    bool downmix = false;  // the mix goes to the front pair
    bool mono = false;     // both sides alike
};

// the master's speakers have a centre, a sub and a back or side pair
bool HasSurround(DWORD mask) {
    bool back = (mask & kBack) == kBack;
    bool side = (mask & kSide) == kSide;
    return (mask & kFront) == kFront && (back || side);
}

bool WantSurround(uint32_t mode, DWORD mask) {
    if (mode == kOutputAuto) return HasSurround(mask);
    return mode == kOutputSurround;
}

WAVEFORMATEXTENSIBLE MixFormat() {
    // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT: ksmedia.h needs ks.h, which breaks GUID_NULL
    static const GUID kFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
    WAVEFORMATEXTENSIBLE wf{};
    wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wf.Format.nChannels = kChannels;
    wf.Format.nSamplesPerSec = kRate;
    wf.Format.wBitsPerSample = 32;
    wf.Format.nBlockAlign = kChannels * sizeof(float);
    wf.Format.nAvgBytesPerSec = kRate * kChannels * sizeof(float);
    wf.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wf.Samples.wValidBitsPerSample = 32;
    wf.dwChannelMask = kFront | kBack;
    wf.SubFormat = kFloat;
    return wf;
}

// output index of a speaker in a channel mask, outputs follow the mask's bit order
int OutputOf(DWORD mask, DWORD speaker) {
    if (!(mask & speaker)) return -1;
    DWORD below = mask & (speaker - 1);
    int index = 0;
    for (; below; below &= below - 1) index++;
    return index;
}

// every source channel on its own speaker. A 5.1 signal's back pair is the side pair of a 7.1 layout
std::vector<float> SurroundMatrix(DWORD mask, uint32_t outputs) {
    std::vector<float> m(outputs * kChannels, 0.0f);
    bool side = (mask & kSide) == kSide;
    for (uint32_t s = 0; s < kChannels; s++) {
        DWORD speaker = kSourceSpeaker[s];
        if (side && speaker == SPEAKER_BACK_LEFT) speaker = SPEAKER_SIDE_LEFT;
        if (side && speaker == SPEAKER_BACK_RIGHT) speaker = SPEAKER_SIDE_RIGHT;
        int o = OutputOf(mask, speaker);
        if (o >= 0) m[o * kChannels + s] = 1.0f;
    }
    return m;
}

// the downmix is in the first two channels, a mono master takes one of them
std::vector<float> FrontMatrix(uint32_t outputs) {
    std::vector<float> m(outputs * kChannels, 0.0f);
    m[0] = 1.0f;
    if (outputs > 1) m[kChannels + 1] = 1.0f;
    return m;
}

uint32_t MasterOutputs(IXAudio2MasteringVoice* master) {
    XAUDIO2_VOICE_DETAILS details{};
    master->GetVoiceDetails(&details);
    return details.InputChannels;
}

DWORD MasterMask(IXAudio2MasteringVoice* master, uint32_t outputs) {
    DWORD mask = 0;
    master->GetChannelMask(&mask);
    if (mask) return mask;
    // a device that names no speakers has the usual layout for its channel count
    if (outputs == 2) return SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    if (outputs == 6) return kFront | kBack;
    if (outputs == 8) return kFront | kBack | kSide;
    return mask;
}

const char* OutputName() {
    if (g_mono) return "mono";
    return g_surround ? "5.1" : "stereo";
}

void ApplyMatrix(Output& out) {
    uint32_t outputs = MasterOutputs(out.master);
    DWORD mask = MasterMask(out.master, outputs);
    uint32_t mode = g_mode;
    g_surround = WantSurround(mode, mask);
    g_mono = mode == kOutputMono;
    // a 5.1 mix on a device without 5.1 speakers is mixed down as well
    out.downmix = !g_surround || !HasSurround(mask);
    out.mono = g_mono || outputs == 1;
    std::vector<float> m = out.downmix ? FrontMatrix(outputs) : SurroundMatrix(mask, outputs);
    out.voice->SetOutputMatrix(out.master, kChannels, outputs, m.data());
    LOGR("audio: %s output, %u device channels, speakers %lX", OutputName(), outputs, mask);
}

void Close(Output& out) {
    if (out.voice) out.voice->DestroyVoice();
    if (out.master) out.master->DestroyVoice();
    if (out.xa) out.xa->Release();
    out = Output{};
}

std::optional<Output> Open() {
    g_device.lost = false;
    Output out;
    WAVEFORMATEXTENSIBLE wf = MixFormat();
    bool ok = SUCCEEDED(XAudio2Create(&out.xa, 0, XAUDIO2_DEFAULT_PROCESSOR));
    ok = ok && SUCCEEDED(out.xa->RegisterForCallbacks(&g_device));
    ok = ok && SUCCEEDED(out.xa->CreateMasteringVoice(&out.master));
    ok = ok && SUCCEEDED(out.xa->CreateSourceVoice(&out.voice, &wf.Format));
    if (!ok) {
        Close(out);
        return std::nullopt;
    }
    ApplyMatrix(out);
    return out;
}

// with no device the mix still runs at its rate, so the title's sounds play out and end
void RenderUnheard(const std::function<void(float*, uint32_t)>& render) {
    std::vector<float> buf(kFrames * kChannels);
    auto start = std::chrono::steady_clock::now();
    for (uint32_t done = 0; done < kRetrySteps;) {
        auto due = std::chrono::steady_clock::now() - start;
        for (; done < kRetrySteps && Steps(done) < due; done++) render(buf.data(), kFrames);
        Sleep(2);
    }
}

void Pump(Output& out, const std::function<void(float*, uint32_t)>& render) {
    using Clock = std::chrono::steady_clock;
    constexpr uint32_t kBufferFrames = kFrames * kSteps;
    constexpr uint32_t kPass = kRate / 100 / kBufferFrames;  // buffers XAudio2 takes at once, every 10 ms
    constexpr uint32_t kMostAhead = 10 * kPass;
    constexpr auto kSettle = std::chrono::minutes(2);
    // one slot more than can be queued, so the one being filled is never one XAudio2 still reads
    constexpr uint32_t kSlots = kMostAhead + kPass + 1;
    static_assert(kSlots <= XAUDIO2_MAX_QUEUED_BUFFERS);
    std::vector<float> bufs(kSlots * kBufferFrames * kChannels);
    uint32_t slot = 0;
    uint32_t filled = 0;  // steps in its buffer
    uint32_t queued = 0;
    SubFilter sub_filter;
    auto mix = [&] {
        float* buffer = &bufs[slot * kBufferFrames * kChannels];
        float* step = buffer + filled * kFrames * kChannels;
        g_queue_ms = (queued * kSteps + filled) * kFrames * 1000 / kRate;
        render(step, kFrames);
        for (float* speakers = step; speakers < step + kFrames * kChannels; speakers += kChannels) {
            float& sub = speakers[kSub];
            sub = CutAtFullScale(sub_filter.Run(sub));
            if (!out.downmix) continue;
            FrontPair front = Downmix(speakers, out.mono);
            speakers[0] = front.left;
            speakers[1] = front.right;
        }
        if (++filled < kSteps) return;
        XAUDIO2_BUFFER xb{};
        xb.AudioBytes = kBufferFrames * kChannels * sizeof(float);
        xb.pAudioData = reinterpret_cast<const BYTE*>(buffer);
        out.voice->SubmitSourceBuffer(&xb);
        slot = (slot + 1) % kSlots;
        filled = 0;
        queued++;
    };
    uint32_t ahead = kPass;  // buffers left in the queue after a pass
    uint32_t least = ahead;  // fewest that were left since the last change
    while (queued < ahead + kPass) mix();
    out.voice->Start();
    Clock::time_point last_pass = Clock::now();
    Clock::time_point changed = last_pass;
    bool stopped = false;
    bool full = false;  // the device grabs the first buffers in one go, that isn't running dry
    for (;;) {
        if (g_device.lost) return;
        if (g_mode_changed.exchange(false)) ApplyMatrix(out);
        if (g_paused != stopped) {
            stopped = !stopped;
            if (stopped) out.voice->Stop();
            else out.voice->Start();
        }
        if (stopped) {
            Sleep(10);
            last_pass = Clock::now();
            continue;
        }
        XAUDIO2_VOICE_STATE st;
        out.voice->GetState(&st, XAUDIO2_VOICE_NOSAMPLESPLAYED);
        if (st.BuffersQueued < queued) {
            last_pass = Clock::now();
            least = std::min(least, st.BuffersQueued);
        }
        queued = st.BuffersQueued;
        if (queued >= ahead) full = true;
        bool ran_dry = full && !queued;
        if (ran_dry) {
            g_starved++;
            full = false;
        }
        // a starved voice crackles: queue 10 ms more each time, drop what went unused for a while
        bool starved = ran_dry && ahead < kMostAhead;
        if (starved) {
            ahead += kPass;
            LOGR("audio: output starved, queueing %u ms", ahead * kBufferFrames * 1000 / kRate);
        }
        if (starved || last_pass - changed > kSettle) {
            if (!starved && least) ahead -= (least - 1) / kPass * kPass;
            least = ahead;
            changed = last_pass;
        }
        // the queue refills at the rate it plays, so the title's changes are heard in even steps
        int64_t since = std::chrono::duration_cast<Steps>(Clock::now() - last_pass).count();
        int64_t wanted = std::min<int64_t>(ahead * kSteps + since, (kSlots - 1) * kSteps);
        if (queued * kSteps + filled < wanted) mix();
        else Sleep(1);
    }
}

}  // namespace

bool IsSurround() { return g_surround; }

bool IsMono() { return g_mono; }

void SetOutputMode(uint32_t mode) {
    if (g_mode.exchange(mode) != mode) g_mode_changed = true;
}

void SetPaused(bool paused) { g_paused = paused; }

void PlayOver(std::span<const float> samples, float volume) {
    std::lock_guard lock(g_over_lock);
    std::erase_if(g_over, [&](const Over& o) { return o.samples.data() == samples.data(); });
    g_over.push_back({samples, volume});
}

void StartOutput(std::function<void(float*, uint32_t)> title) {
    auto render = [title](float* out, uint32_t frames) {
        title(out, frames);
        AddOver(out, frames);
    };
    std::promise<void> opened;
    std::future<void> known = opened.get_future();
    std::thread([render, opened = std::move(opened)]() mutable {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        std::optional<Output> out = Open();
        opened.set_value();
        if (!out) LOGE("audio: XAudio2 unavailable, no sound");
        for (;;) {
            if (out) {
                Pump(*out, render);
                Close(*out);
                LOGR("audio: output device lost, reopening");
            } else {
                RenderUnheard(render);
            }
            out = Open();
        }
    }).detach();
    known.wait();
}

}  // namespace audio
