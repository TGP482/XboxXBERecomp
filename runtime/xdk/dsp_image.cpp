// The DSP effects image on the host. The image's code blocks are encrypted, its effect state is plain: each effect's
// state starts with a header, then its input and output buffer addresses and its gains. The GP DSP runs the effects
// in image order on 32 sample frames; a mix bin b is X memory 0x1400 + b * 0x20 to read and 0xC00 + b * 0x20 to
// write, the same storage. Effects are recognised by their decrypted code. Chorus, flanger, tremolo, echo and the
// sample rate converters of voice chat are left out and logged.
#include "xdk/dsp_image.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <type_traits>

#include "core/log.h"
#include "kernel/kernel.h"
#include "xdk/layout.h"
#include "xdk/library_table.h"
#include "xdk/voice_filter.h"

using namespace kernel;

namespace dsp {
namespace {

using Buffer = std::array<float, kFrame>;
using Coefficients = std::array<float, 5>;  // a biquad's b0, b1, b2, a1, a2

// X memory addresses
constexpr uint32_t kBinRead = 0x1400;
constexpr uint32_t kBinWrite = 0xC00;
constexpr uint32_t kBinStride = 0x20;
constexpr uint32_t kSpeakers = 6;

// effect descriptor entry: {code, code bytes, state, state bytes, Y, Y bytes, scratch, scratch bytes}
constexpr size_t kEntryBytes = 32;
constexpr size_t kKeyBytes = sizeof(uint64_t);

// state words of every effect
constexpr uint32_t kLineSize = 3;
constexpr uint32_t kFlags = 4;
constexpr uint32_t kFirstPointer = 5;
constexpr uint32_t kStarted = 1;      // flag bit 0: the effect has run
constexpr uint32_t kAddToOutput = 2;  // flag bit 1: outputs are added to, not overwritten

// the image's cipher: a 64 bit shift register gives the master key, then the stream
uint64_t g_seed = 0;  // its start, the library's

uint64_t Shift(uint64_t bits, int steps) {
    constexpr uint64_t kTaps = 1ull << 63 | 0b1101;
    for (; steps > 0; steps--) bits = bits >> 1 | uint64_t(std::popcount(bits & kTaps) & 1) << 63;
    return bits;
}

uint64_t MasterKey() { return Shift(g_seed, 81); }

void Decrypt(uint64_t key, std::span<uint8_t> data) {
    const uint64_t master = MasterKey();
    uint64_t stream = Shift(master, 2);
    for (size_t i = 0; i < data.size(); i++) {
        size_t bit = i % kKeyBytes * 8;
        uint8_t mask = uint8_t(master >> bit);
        uint8_t own = uint8_t(key >> bit);
        data[i] = uint8_t((data[i] - own * mask) ^ mask ^ stream);
        stream = Shift(stream, 1);
    }
}

enum class Kind { None, Gain, Mixer, Mixer3911, Filter, Reverb, Crosstalk, Crosstalk3911, Delay, Distortion };

// by the hash of the decrypted code, with 0 for the effect's state address in word 1
Kind KindOf(uint64_t hash) {
    switch (hash) {
        case 0xDDD7C789A714E88Bull: return Kind::Gain;           // 36 words
        case 0xFA00AFA73549BF9Bull: return Kind::Mixer;          // 42 words
        case 0x7A9792E91C15902Cull: return Kind::Mixer3911;      // 39 words
        case 0xED3C66A0AD909F22ull: return Kind::Mixer3911;      // 43 words
        case 0xA8ACC4A41FE77751ull: return Kind::Filter;         // 48 words
        case 0x13CF05D0E014E22Eull: return Kind::Reverb;         // 1211 words
        case 0xF1E0A321578CFED9ull: return Kind::Crosstalk;      // 116 words
        case 0x75E2A9BFF66390D0ull: return Kind::Crosstalk3911;  // 107 words
        case 0xB29463726E060CC6ull: return Kind::Crosstalk3911;  // 115 words
        case 0x34177EB21606CB3Cull: return Kind::Delay;          // 78 words
        case 0xA6C32F24B03C5008ull: return Kind::Distortion;     // 85 words
        default: return Kind::None;
    }
}

// a 24 bit fraction
float Frac(uint32_t word) { return float(int32_t(word << 8)) / 2147483648.0f; }
// the DSP's limiter on a write to memory
float Limit(float x) { return std::clamp(x, -1.0f, 1.0f); }

// the library's table for the reverb, times in seconds
struct ReverbTable {
    struct {
        float gain, feed, tap, comb_base, comb;
    } line[4];
    float sign[8], loop[4], chain[8];
};
std::optional<ReverbTable> g_table;

// The XDK's I3DL2 reverb as its DSP program runs it: a 24 kHz core, delays in samples at that rate
struct Reverb {
    struct Pole {
        float a = 0, b = 0, z = 0;
        float Run(float x) { return z = Limit(a * z + b * x + 1e-20f); }  // the offset keeps silence out of denormals
    };
    struct Line {
        std::vector<float> s;
        uint32_t w = 0;
        // a delay of the whole line reads its oldest sample
        float At(uint32_t delay) const { return s[(w + s.size() - delay % s.size()) % s.size()]; }
        void Put(float x) {
            s[w] = x;
            w = (w + 1) % uint32_t(s.size());
        }
    };
    // the delays a new listener moves, in the program's order: reflections, taps, the late part's inputs, combs, echoes
    enum { kReflections = 0, kTaps = 1, kInputs = 5, kCombs = 13, kEchoes = 17, kMoved = 19 };
    struct Params {
        uint32_t delay[kMoved], chain[8];
        float early[4], late, diff[8], rest, cross;
        Pole in_lp, chain_lp[3], loop_lp[4], echo_lp[2];
    };
    static constexpr uint32_t kSamples = 16;  // the program's frame at 24 kHz
    static constexpr uint32_t kMoveFrames = 17;  // a delay moves in: 8 fade it out, 8 bring it back, one rests
    Line line[14];       // the chain's, the combs', the loops' and the echoes'
    float feed[4];       // of the combs
    uint32_t input[4];   // how far apart the late part's inputs are
    float glide;         // of a gain's way to its new value left after a frame
    Params now, next;
    uint32_t change = kMoved * kMoveFrames;  // the frame of a change of listener, this one when it is done
    uint32_t moving = 0;
    float fade = 1, slope = 0;  // of the delay that moves
    float held[4] = {};
    uint32_t tick = 0;

    static float Lin(float mb) { return std::pow(10.0f, mb / 2000.0f); }
    // y = a * y1 + b * x: mb millibels at 0 Hz, hf more at ref Hz
    static Pole Design(int mb, int hf, float ref, float rate) {
        Pole p;
        if (mb <= -10000) return p;
        // 1.0 is past the DSP's fractions and comes out as -1
        p.b = mb ? Lin(float(mb)) : -1;
        if (hf >= 0) return p;
        p.b = Lin(float(mb));
        p.a = dsound::LowPassPole(float(hf), ref, rate);
        p.b *= 1 - p.a;
        if (p.a >= 1) p.a = -1;
        return p;
    }
    // DSI3DL2LISTENER as 12 floats, t: the library's table
    void Set(const float* p, const ReverbTable& t) {
        auto last = [&](int i) { return int(line[i].s.size()) - 1; };
        constexpr bool k3911 = XDK_MixBins_Mask;
        using Real = std::conditional_t<k3911, double, float>;  // 3911 cuts the exact product to samples
        auto samples = [](Real seconds) { return int(seconds * 24000); };
        auto round = [](int n) { return (n + 1) & ~3; };
        auto al = [&](int n) { return k3911 ? n & ~3 : round(n); };
        // taps are read in blocks of 4 samples, 16 back at least
        auto tap = [](int n) { return uint32_t(std::max((n + 3) & ~3, 16)); };
        float decay = std::max(p[3], 0.1f), ratio = std::max(p[4], 0.1f), d = std::clamp(p[9] * 0.01f, 0.0f, 1.0f);
        Real sc = std::clamp((2 - Real(p[10] * 0.01f)) * (decay - 1) * 5, Real(1), Real(60));
        Real f = sc >= 2.5f ? Real(1) : (sc - 0.8f) * 0.5882353f;
        // a loop of n samples loses 60 dB in the decay time, high frequencies sooner by the ratio
        auto loop = [&](int n) {
            Real x = n / Real(24000) / decay * -6000;
            int lf = int(x), hf = int(ratio < 1 ? x / ratio : x);
            return Design(lf, hf - lf, p[11], 24000);
        };
        Params q;
        q.in_lp = Design(0, int(p[1]), p[11], 48000);
        int refl = al(samples(p[6])), rev = samples(p[8]), echo = samples(f), prev = 0;
        if (k3911) rev = al(rev), echo = al(echo);
        q.delay[kReflections] = tap(refl);
        q.late = Lin(p[7] + p[0]);
        for (int k = 0; k < 4; k++) {
            const auto& of = t.line[k];
            q.early[k] = Lin(p[5] + p[0]) * of.gain;
            q.delay[kTaps + k] = tap(refl + round(int(rev * of.tap)));
            q.delay[kInputs + k] = q.delay[kInputs + 4 + k] = tap(refl + al(rev) + int(input[k]));
            q.delay[kCombs + k] = tap(std::min(round(samples(Real(p[8]) * of.comb + of.comb_base)), last(4 + k)));
            q.loop_lp[k] = loop(last(8 + k) + 1);
            // echo times count from the input, a stage of the chain holds 250 ms
            int a = al(samples(f * t.chain[k])), b = al(samples(f * t.chain[4 + k])), m = std::max(a, b) - prev;
            int most = last(k) + k3911;
            float r = m > most ? float(most) / m : 0;
            q.chain[k * 2] = tap(r ? al(int((a - prev) * r)) : a - prev);
            q.chain[k * 2 + 1] = tap(r ? al(int((b - prev) * r)) : b - prev);
            prev = b;
        }
        q.delay[kEchoes] = q.delay[kEchoes + 1] = tap(std::min(al(echo), last(12)));
        for (int k = 0; k < 3; k++) q.chain_lp[k] = loop(echo >> 2);
        q.echo_lp[0] = q.echo_lp[1] = loop(echo);
        for (int k = 0; k < 8; k++) q.diff[k] = d * t.sign[k];
        q.rest = d > 0 ? 1 - d : -1;
        q.cross = 0.2f * d;
        // a move cut short between the delay's change and its next read leaves it where it was going
        if (change % kMoveFrames == 9) now.delay[moving] = next.delay[moving];
        // filters, diffusion and chain change at once, gains and the other delays follow in Step
        next = q;
        std::copy(now.delay, now.delay + kMoved, q.delay);
        std::copy(now.early, now.early + 4, q.early);
        q.late = now.late;
        now = q;
        change = 0;
    }
    // before each frame of a change: the gains glide, the delays move one at a time
    void Step() {
        if (change == kMoved * kMoveFrames) return;
        for (int k = 0; k < 4; k++) now.early[k] = next.early[k] + glide * (now.early[k] - next.early[k]);
        now.late = next.late + glide * (now.late - next.late);
        moving = change / kMoveFrames;
        switch (change++ % kMoveFrames) {
            case 0: fade = 127 / 128.0f, slope = -1 / 128.0f; break;
            case 8: slope = 1 / 128.0f; break;
            case 9: now.delay[moving] = next.delay[moving]; break;
            case 16: fade = 1, slope = 0; break;
        }
    }
    // The effect's state as the image ships it: the lines' last words, then from word 70 the parameter block the
    // library writes. Delays are samples times 4, gains 24 bit fractions, early and late gains 16 bit fractions,
    // poles a, b, z
    Reverb(uint32_t state, float gain_glide) : glide(gain_glide) {
        auto word = [&](uint32_t i) { return R32(state + i * 4) & 0xFFFFFF; };
        auto delay = [&](uint32_t i) { return word(i) >> 2; };
        auto pole = [&](uint32_t i) { return Pole{Frac(word(i)), Frac(word(i + 1))}; };
        for (uint32_t i = 0; i < 14; i++) line[i].s.assign(delay(43 + i * 2) + 1, 0.0f);
        for (uint32_t k = 0; k < 4; k++) {
            feed[k] = Frac(word(143 + k));
            input[k] = delay(147 + k);
        }
        Params& q = now;
        q.delay[kReflections] = delay(70);
        for (int k = 0; k < 4; k++) {
            q.delay[kTaps + k] = delay(71 + k);
            q.delay[kInputs + k] = q.delay[kInputs + 4 + k] = (delay(75) + input[k] + 3) & ~3u;
            q.delay[kCombs + k] = delay(84 + k);
            q.early[k] = word(99 + k) / 65536.0f;
            q.loop_lp[k] = pole(119 + k * 3);
        }
        for (int k = 0; k < 8; k++) {
            q.chain[k] = delay(76 + k);
            q.diff[k] = Frac(word(89 + k));
        }
        q.delay[kEchoes] = q.delay[kEchoes + 1] = delay(88);
        q.rest = Frac(word(97));
        q.cross = Frac(word(98));
        q.late = word(103) / 65536.0f;
        q.in_lp = pole(107);
        for (int k = 0; k < 3; k++) q.chain_lp[k] = pole(110 + k * 3);
        q.echo_lp[0] = pole(131);
        q.echo_lp[1] = pole(134);
    }
    // one 24 kHz sample in, front left, front right, back left, back right out
    void Frame(float x, float o[4]) {
        static const uint8_t kLine[kMoved] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 5, 6, 7, 12, 13};  // each delay's
        // limited wherever the program stores a sum
        Params& q = now;
        Line* l = line;
        float d[kMoved], e[4], c[8], u[4], sum = 0;
        for (uint32_t k = 0; k < kMoved; k++) d[k] = l[kLine[k]].At(q.delay[k]);
        d[moving] *= fade;
        fade += slope;
        for (int k = 0; k < 4; k++) {
            e[k] = Limit(Limit(d[kReflections] + d[kTaps + k]) + feed[k] * d[kCombs + k]);
            c[k * 2] = l[k].At(q.chain[k * 2]);
            c[k * 2 + 1] = l[k].At(q.chain[k * 2 + 1]);
        }
        // the echoes, front and back
        float sa = Limit(Limit(Limit(c[1] + c[2]) + c[4]) + c[7]), sb = Limit(Limit(Limit(c[0] + c[3]) + c[5]) + c[6]);
        float ea = Limit(q.rest * sa + d[kEchoes]), eb = Limit(q.rest * sb + d[kEchoes + 1]);
        float across = q.cross * Limit(sa + sb);
        for (int j = 0; j < 4; j++) {
            u[j] = Limit(l[8 + j].At(0) + q.diff[j * 2] * d[kInputs + j * 2]);
            u[j] = Limit(u[j] + q.diff[j * 2 + 1] * d[kInputs + j * 2 + 1]);
            sum += u[j];
        }
        for (int j = 0; j < 4; j++) {
            o[j] = Limit(q.early[j] * e[j] + q.late * u[j] + q.late * 0.5f * (j < 2 ? ea : eb));
            l[4 + j].Put(e[j]);
            l[8 + j].Put(q.loop_lp[j].Run(Limit(Limit(u[j] - 0.5f * sum) + across)));
        }
        l[0].Put(x);
        for (int k = 0; k < 3; k++) l[k + 1].Put(q.chain_lp[k].Run(c[k * 2 + 1]));
        l[12].Put(q.echo_lp[0].Run(ea));
        l[13].Put(q.echo_lp[1].Run(eb));
    }
    // the input at 48 kHz, halved, filtered, every second sample run; each output sample is added twice
    void Run(const Buffer& in, Buffer* out[4], uint32_t n) {
        for (uint32_t i = 0; i < n; i++) {
            if (tick % (kSamples * 2) == 0) Step();
            float x = now.in_lp.Run(in[i] * 0.5f);
            if (!(tick & 1)) Frame(x, held);
            tick++;
            for (int k = 0; k < 4; k++) (*out[k])[i] = Limit((*out[k])[i] + held[k]);
        }
    }
};

// The crosstalk effect on one pair of speakers: what a side played 11 samples ago leaks to the other ear through a one
// pole low pass, the other side takes it off
struct Crosstalk {
    static constexpr uint32_t kDelay = 11;
    struct Side {
        float played[kDelay + kFrame] = {};  // the end of the last frame, then this one
        float leak = 0;
    };
    float pole = 0;  // its program's
    float feed = 0;
    Side side[2];

    // cancel: off for headphones, the sides go out as they came in. brief: XDK 3911's pole counts for the first sample
    // of a frame alone
    void Run(const Buffer* in[2], Buffer* out[2], uint32_t n, bool cancel, bool brief) {
        for (uint32_t i = 0; i < n; i++) {
            float keep = brief && i ? 0 : pole;
            for (Side& s : side) s.leak = keep * s.leak + feed * s.played[i];
            for (uint32_t k = 0; k < 2; k++) side[k].played[kDelay + i] = Limit((*in[k])[i] + side[1 - k].leak);
        }
        for (uint32_t k = 0; k < 2; k++) {
            float* played = side[k].played;
            const float* heard = cancel ? played + kDelay : in[k]->data();
            for (uint32_t i = 0; i < n; i++) (*out[k])[i] = Limit((*out[k])[i] + heard[i]);
            std::copy_n(played + n, kDelay, played);
        }
    }
};

// The filter effect: a biquad whose coefficients are stored halved, run in scaling mode. Its Y memory holds the
// last two inputs and the last two outputs at full scale; the output buffer gets the half scale result.
struct Biquad {
    float x1 = 0, x2 = 0, y1 = 0, y2 = 0;

    float Run(const Coefficients& c, float x) {
        float half = c[0] * x + c[1] * x1 + c[2] * x2 + c[3] * y1 + c[4] * y2;
        x2 = x1;
        x1 = x;
        y2 = y1;
        y1 = Limit(2 * half);
        return half;
    }
};

struct Effect {
    Kind kind = Kind::None;
    uint32_t state = 0;  // guest address of its state words
    Crosstalk crosstalk[2];  // its two pairs
    std::optional<Reverb> reverb;
    Biquad biquad[2];
    std::vector<float> line;  // the delay's last inputs, then a frame's
    uint32_t at = 0;          // samples since the console's line started over
};

std::vector<Effect> g_effects;
std::map<uint32_t, Buffer> g_x;  // X memory buffers by address, as the effects name them
int32_t g_reverb_index = -1;     // the I3DL2 reverb, driven by SetI3DL2Listener

uint32_t Word(const Effect& e, uint32_t i) { return R32(e.state + i * 4) & 0xFFFFFF; }

// the buffer at an X memory address; a bin's write address is its read address
Buffer& At(uint32_t address) {
    if (address >= kBinWrite && address < kBinRead) address += kBinRead - kBinWrite;
    return g_x[address];
}
Buffer& Pointer(const Effect& e, uint32_t i) { return At(Word(e, kFirstPointer + i)); }

// one input to up to 8 outputs, a gain each: pointers in, out x8, then the output count and the gains
void RunGain(const Effect& e, uint32_t n) {
    constexpr uint32_t kOutputs = 1;
    constexpr uint32_t kCount = 14;
    constexpr uint32_t kGains = 15;
    constexpr uint32_t kMaxOutputs = 8;
    const Buffer& in = Pointer(e, 0);
    bool add = Word(e, kFlags) & kAddToOutput;
    uint32_t count = std::min(Word(e, kCount), kMaxOutputs);
    for (uint32_t k = 0; k < count; k++) {
        Buffer& out = Pointer(e, kOutputs + k);
        float g = Frac(Word(e, kGains + k));
        for (uint32_t i = 0; i < n; i++) out[i] = Limit((add ? out[i] : 0) + g * in[i]);
    }
}

// out = out + g0 * in0 + g1 * in1, saturating after each; without flag bit 1 the output and in0 are not read.
// XDK 3911's looks at no flag and has g1 for both.
void RunMixer(const Effect& e, uint32_t n) {
    constexpr uint32_t kGain0 = 8;
    constexpr uint32_t kGain1 = 9;
    const Buffer& in0 = Pointer(e, 0);
    const Buffer& in1 = Pointer(e, 1);
    Buffer& out = Pointer(e, 2);
    bool old = e.kind == Kind::Mixer3911;
    bool add = old || Word(e, kFlags) & kAddToOutput;
    float g0 = Frac(Word(e, old ? kGain1 : kGain0));
    float g1 = Frac(Word(e, kGain1));
    for (uint32_t i = 0; i < n; i++) {
        float sum = add ? Limit(out[i] + g0 * in0[i]) : 0;
        out[i] = Limit(sum + g1 * in1[i]);
    }
}

Coefficients ReadCoefficients(const Effect& e, uint32_t first) {
    Coefficients c;
    for (uint32_t k = 0; k < c.size(); k++) c[k] = Frac(Word(e, first + k));
    return c;
}

// input and output pointers, then the five coefficients
void RunFilter(Effect& e, uint32_t n) {
    constexpr uint32_t kCoefficients = 7;
    const Buffer& in = Pointer(e, 0);
    Buffer& out = Pointer(e, 1);
    bool add = Word(e, kFlags) & kAddToOutput;
    Coefficients c = ReadCoefficients(e, kCoefficients);
    for (uint32_t i = 0; i < n; i++) {
        float y = e.biquad[0].Run(c, in[i]);
        out[i] = Limit((add ? out[i] : 0) + y);
    }
}

// in + gain * the input of some samples ago, the place input moves how many between the depth and 1
void RunDelay(Effect& e, uint32_t n) {
    constexpr uint32_t kGain = 8;
    constexpr uint32_t kDepth = 9;
    float kMostPlace = Frac(0x7FFFFF);
    const Buffer& in = Pointer(e, 0);
    const Buffer& place = Pointer(e, 1);
    Buffer& out = Pointer(e, 2);
    bool add = Word(e, kFlags) & kAddToOutput;
    float gain = Frac(Word(e, kGain));
    float depth = float(Word(e, kDepth));
    uint32_t length = uint32_t(e.line.size()) - kFrame;
    float* now = &e.line[length];
    std::copy_n(in.begin(), n, now);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t ago = uint32_t(depth - std::floor(depth * std::min(place[i], kMostPlace)));
        if (ago > e.at) ago++;  // the console's line reads a sample shorter than it writes
        float past = now[int32_t(i) - int32_t(std::min(ago, length))];
        out[i] = Limit((add ? out[i] : 0) + (in[i] + gain * past));
        e.at = (e.at + 1) % length;
    }
    std::copy(e.line.begin() + n, e.line.end(), e.line.begin());
}

// a filter, 16 times louder and cut at full scale, a gain, a second filter
constexpr uint32_t kDistortionGain = 7;
void RunDistortion(Effect& e, uint32_t n) {
    constexpr uint32_t kBefore = 8;
    constexpr uint32_t kAfter = 13;
    const Buffer& in = Pointer(e, 0);
    Buffer& out = Pointer(e, 1);
    bool add = Word(e, kFlags) & kAddToOutput;
    float gain = Frac(Word(e, kDistortionGain));
    Coefficients before = ReadCoefficients(e, kBefore);
    Coefficients after = ReadCoefficients(e, kAfter);
    Buffer bent;
    for (uint32_t i = 0; i < n; i++) {
        e.biquad[0].Run(before, in[i]);
        bent[i] = gain * Limit(16 * e.biquad[0].y1);
    }
    for (uint32_t i = 0; i < n; i++) out[i] = Limit((add ? out[i] : 0) + e.biquad[1].Run(after, bent[i]));
}

// input pointer 0 (the second is never read), outputs front left, front right, back left, back right
void RunReverb(Effect& e, uint32_t n) {
    Buffer* out[4];
    for (uint32_t k = 0; k < 4; k++) out[k] = &Pointer(e, 2 + k);
    e.reverb->Run(Pointer(e, 0), out, n);
}

// two pairs: inputs 0, 1 and 2, 3, outputs 4, 5 and 6, 7
void RunCrosstalk(Effect& e, uint32_t n) {
    bool cancel = Word(e, kFlags) & kAddToOutput;
    for (uint32_t p = 0; p < 2; p++) {
        const Buffer* in[2] = {&Pointer(e, p * 2), &Pointer(e, p * 2 + 1)};
        Buffer* out[2] = {&Pointer(e, 4 + p * 2), &Pointer(e, 4 + p * 2 + 1)};
        e.crosstalk[p].Run(in, out, n, cancel, e.kind == Kind::Crosstalk3911);
    }
}

void RunEffect(Effect& e, uint32_t n) {
    switch (e.kind) {
        case Kind::Gain: RunGain(e, n); break;
        case Kind::Mixer:
        case Kind::Mixer3911: RunMixer(e, n); break;
        case Kind::Filter: RunFilter(e, n); break;
        case Kind::Reverb: RunReverb(e, n); break;
        case Kind::Crosstalk:
        case Kind::Crosstalk3911: RunCrosstalk(e, n); break;
        case Kind::Delay: RunDelay(e, n); break;
        case Kind::Distortion: RunDistortion(e, n); break;
        case Kind::None: break;
    }
}

const char* KindName(Kind k) {
    switch (k) {
        case Kind::Gain: return "gain";
        case Kind::Mixer:
        case Kind::Mixer3911: return "mixer";
        case Kind::Filter: return "filter";
        case Kind::Reverb: return "reverb";
        case Kind::Crosstalk:
        case Kind::Crosstalk3911: return "crosstalk";
        case Kind::Delay: return "delay";
        case Kind::Distortion: return "distortion";
        case Kind::None: break;
    }
    return "not reproduced";
}

uint32_t U32(const std::vector<uint8_t>& img, size_t at) {
    uint32_t v = 0;
    if (at + 4 <= img.size()) std::memcpy(&v, &img[at], 4);
    return v;
}

}  // namespace

void FindNumbers(std::span<const uint8_t> xbe) {
    constexpr uint8_t kPush = 0x68;  // the code pushes the seed, high half first
    constexpr size_t kPushBytes = 5;
    if (g_table) return;
    if (const uint8_t* t = dsound::FindTable(xbe, sizeof(ReverbTable), 0xF3FE5C68D63EB333, 0xCE85CC1E19E80F39)) {
        std::memcpy(&g_table.emplace(), t, sizeof(ReverbTable));
    }
    for (size_t at = 0; at + kPushBytes * 2 <= xbe.size(); at++) {
        if (xbe[at] != kPush || xbe[at + kPushBytes] != kPush) continue;
        if (dsound::Hash(xbe.subspan(at, kPushBytes * 2)) != 0xED9FF973C9920576) continue;
        uint32_t high;
        uint32_t low;
        std::memcpy(&high, &xbe[at + 1], 4);
        std::memcpy(&low, &xbe[at + kPushBytes + 1], 4);
        g_seed = uint64_t(high) << 32 | low;
        return;
    }
}

void Load(const std::vector<uint8_t>& img, size_t table, const std::vector<uint32_t>& states, int32_t reverb) {
    g_effects.clear();
    g_x.clear();
    g_reverb_index = reverb;
    uint32_t count = uint32_t(states.size());
    size_t keys_at = table + 8 + count * kEntryBytes;
    if (keys_at + count * kKeyBytes > img.size()) return;
    std::vector<uint64_t> keys(count);
    std::memcpy(keys.data(), img.data() + keys_at, count * kKeyBytes);
    Decrypt(MasterKey(), {reinterpret_cast<uint8_t*>(keys.data()), count * kKeyBytes});
    std::string kinds;
    for (uint32_t i = 0; i < count; i++) {
        size_t entry = table + 8 + i * kEntryBytes;
        uint32_t code_at = U32(img, entry);
        uint32_t code_bytes = U32(img, entry + 4);
        Effect e;
        e.state = states[i];
        if (code_at <= img.size() && code_bytes <= img.size() - code_at) {
            std::vector<uint8_t> code(img.begin() + code_at, img.begin() + code_at + code_bytes);
            Decrypt(keys[i], code);
            if (code.size() >= 8) std::fill_n(code.begin() + 4, 4, 0);
            e.kind = KindOf(dsound::Hash(code));
            auto constant = [&](size_t word) { return Frac(U32(code, word * 4)); };
            // every reverb runs from its state until the title sets a listener
            if (e.kind == Kind::Reverb) e.reverb.emplace(e.state, constant(366));
            if (e.kind == Kind::Crosstalk || e.kind == Kind::Crosstalk3911) {
                for (Crosstalk& pair : e.crosstalk) pair.pole = constant(8), pair.feed = constant(11);
            }
            if (e.kind == Kind::Delay) e.line.resize(Word(e, kLineSize) + 1 + kFrame);
            // the program's own gain until the title sets one, a capture's state has run already
            if (e.kind == Kind::Distortion && !(Word(e, kFlags) & kStarted)) {
                W32(e.state + kDistortionGain * 4, U32(code, 8 * 4));
                W32(e.state + kFlags * 4, Word(e, kFlags) | kStarted);
            }
        }
        kinds += " " + std::to_string(i) + " " + KindName(e.kind) + ",";
        g_effects.push_back(e);
    }
    LOGR("dsound: effects image, reverb %d, effects%s", reverb, kinds.c_str());
}

bool Loaded() { return !g_effects.empty(); }

void SetReverb(uint32_t effect, const float* p) {
    if (effect >= g_effects.size()) return;
    Effect& e = g_effects[effect];
    if (e.reverb && g_table) e.reverb->Set(p, *g_table);
}

bool HasListener() { return g_reverb_index >= 0; }

void SetListener(const float* p) {
    if (HasListener()) SetReverb(uint32_t(g_reverb_index), p);
}

void SetHeadphones(bool on) {
    for (const Effect& e : g_effects) {
        if (e.kind != Kind::Crosstalk && e.kind != Kind::Crosstalk3911) continue;
        uint32_t flags = Word(e, kFlags) & ~kAddToOutput;
        W32(e.state + kFlags * 4, on ? flags : flags | kAddToOutput);
    }
}

void Run(float* bins, uint32_t frames) {
    for (uint32_t start = 0; start < frames; start += kFrame) {
        uint32_t n = std::min(kFrame, frames - start);
        float* frame = bins + size_t(start) * kBins;
        // the voice processor writes every bin fresh each frame
        for (uint32_t b = 0; b < kBins; b++) {
            Buffer& bin = At(kBinRead + b * kBinStride);
            for (uint32_t i = 0; i < n; i++) bin[i] = Limit(frame[i * kBins + b]);
        }
        for (uint32_t k = 0; k < g_effects.size(); k++) RunEffect(g_effects[k], n);
        for (uint32_t b = 0; b < kSpeakers; b++) {
            const Buffer& bin = At(kBinRead + b * kBinStride);
            for (uint32_t i = 0; i < n; i++) frame[i * kBins + b] = bin[i];
        }
    }
}

const float* LastFrame(uint32_t bin) {
    constexpr uint32_t kFirst = 11, kLast = 30;  // the ones the library copies out of the DSP
    static const Buffer silent = {};
    return bin < kFirst || bin > kLast ? silent.data() : At(kBinRead + bin * kBinStride).data();
}

static std::string BufferName(uint32_t address) {
    if (address >= kBinWrite && address < kBinRead) address += kBinRead - kBinWrite;
    uint32_t bin = (address - kBinRead) / kBinStride;
    if (address >= kBinRead && bin < kBins && address % kBinStride == 0) return " bin " + std::to_string(bin);
    char name[16];
    std::snprintf(name, sizeof(name), " X:%X", address);
    return name;
}

std::string Describe(uint32_t effect, uint32_t bytes) {
    // where each kind's state has its settings
    struct Settings {
        Kind kind;
        uint32_t inputs, outputs;
        uint32_t numbers_at, numbers;  // 24 bit fractions
    };
    static constexpr Settings kSettings[] = {
        {Kind::Gain, 1, 8, 15, 8},
        {Kind::Mixer, 2, 1, 8, 2},
        {Kind::Mixer3911, 2, 1, 8, 2},
        {Kind::Filter, 1, 1, 7, 5},
        {Kind::Reverb, 2, 4, 0, 0},
        {Kind::Crosstalk, 4, 4, 0, 0},
        {Kind::Crosstalk3911, 4, 4, 0, 0},
        {Kind::Delay, 2, 1, 8, 1},
        {Kind::Distortion, 1, 1, 7, 11},
    };
    constexpr uint32_t kGainOutputs = 14;
    constexpr uint32_t kDelayDepth = 9;
    constexpr uint32_t kMostWords = 32;
    if (effect >= g_effects.size()) return {};
    const Effect& e = g_effects[effect];
    std::string out = KindName(e.kind);
    if (int32_t(effect) == g_reverb_index) out += ", the listener's room";
    char part[32];
    auto add = [&](const char* format, auto value) {
        std::snprintf(part, sizeof(part), format, value);
        out += part;
    };
    if (e.kind == Kind::None) {
        out += ", state";
        for (uint32_t i = 0; i < std::min(bytes / 4, kMostWords); i++) add(" %06X", Word(e, i));
        return out;
    }
    auto same = [&](const Settings& row) { return row.kind == e.kind; };
    Settings s = *std::find_if(std::begin(kSettings), std::end(kSettings), same);
    if (e.kind == Kind::Gain) s.outputs = s.numbers = std::min(Word(e, kGainOutputs), s.outputs);
    add(" flags %X from", Word(e, kFlags));
    for (uint32_t i = 0; i < s.inputs + s.outputs; i++) {
        if (i == s.inputs) out += " to";
        out += BufferName(Word(e, kFirstPointer + i));
    }
    if (s.numbers) out += " numbers";
    for (uint32_t i = 0; i < s.numbers; i++) add(" %g", double(Frac(Word(e, s.numbers_at + i))));
    if (e.kind == Kind::Delay) add(" depth %u", Word(e, kDelayDepth));
    return out;
}

}  // namespace dsp
