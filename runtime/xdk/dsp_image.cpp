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
#include <initializer_list>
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

// DSI3DL2LISTENER as floats: levels in mB, times in seconds, diffusion and density in percent
struct Room {
    float level;
    float high_level;  // at the reference
    float rolloff;     // the voices' own
    float decay;
    float high_ratio;  // of the decay at the reference
    float early_level;
    float early_delay;
    float late_level;
    float late_delay;
    float diffusion;
    float density;
    float reference;  // Hz
};

// The I3DL2 reverb at 24 kHz. Four lines in a chain spread the input, four combs make the reflections, four loops that
// feed one another and two echoes make the tail
struct Reverb {
    // the DSP drops what 24 bits can't hold, and in a muffled room that adds up
    static constexpr float kWord = 1 << 23;
    struct Pole {
        float a = 0, b = 0, z = 0;
        // the offset keeps silence out of denormals
        float Run(float x) { return z = Limit(std::floor((a * z + b * x) * kWord) / kWord + 1e-20f); }
    };
    struct Line {
        std::vector<float> samples;
        uint32_t oldest = 0;
        // 0 and the whole line are its oldest, more goes round
        float Ago(uint32_t n) const {
            size_t size = samples.size();
            return samples[(oldest + size - n % size) % size];
        }
        void Put(float x) {
            samples[oldest] = x;
            oldest = (oldest + 1) % uint32_t(samples.size());
        }
    };
    // the delays a new listener moves one after the other
    enum { kReflections = 0, kTaps = 1, kInputs = 5, kCombs = 13, kEchoes = 17, kMoved = 19 };
    struct Params {
        uint32_t delay[kMoved], chain[8];
        float early[4], late, diff[8], rest, cross;
        Pole in_lp, chain_lp[3], loop_lp[4], echo_lp[2];
    };
    static constexpr uint32_t kGlideSamples = 16;  // the levels take a step this often
    static constexpr uint32_t kMoveSamples = 272;  // a delay fades out and in over 256, then rests
    static constexpr uint32_t kJumpSample = 144;   // of its move
    static constexpr uint32_t kAllMoved = kMoved * kMoveSamples;

    Line chain[4], comb[4], loop[4], echo[2];
    float feed[4];      // of the combs
    uint32_t input[4];  // how far apart the late part's inputs are
    float glide;        // of a level's way to its new value left after a step
    Params now, next;
    uint32_t age = kAllMoved;  // samples since the listener changed

    static constexpr bool kOld = XDK_MixBins_Mask;  // XDK 3911 cuts delays where later libraries round them
    using Real = std::conditional_t<kOld, double, float>;

    static float Gain(float mb) { return std::pow(10.0f, mb / 2000.0f); }
    // of the levels, the library writes them in 16 bits
    static float Cut(float gain) { return std::floor(gain * 65536) / 65536; }
    // 1.0 is past the DSP's fractions and comes out as -1
    static float Fraction(Real x) { return x >= 1 ? -1 : float(x); }
    // mb at 0 Hz, high more at the reference
    static Pole Filter(int mb, int high, float reference, float rate) {
        Pole p;
        if (mb <= -10000) return p;
        if (high < 0) p.a = dsound::LowPassPole(float(high), reference, rate);
        p.b = Fraction(Gain(float(mb)) * (1 - p.a));
        p.a = Fraction(p.a);
        return p;
    }
    // for a loop of n samples that is to be 60 dB down after the decay time
    static Pole LoopFilter(const Room& r, int n) {
        // whole mB are kept, so the order of the maths counts
        Real mb = kOld ? n * Real(1 / 24000.0f) / r.decay * -6000 : -6000 / r.decay * (n / 24000.0f);
        int low = int(mb);
        int high = r.high_ratio < 1 ? int(mb / r.high_ratio) : low;
        return Filter(low, high - low, r.reference, 24000);
    }

    static int Samples(Real seconds) { return int(seconds * 24000); }
    // the program moves 4 samples at once
    static int Round4(int n) { return (n + 1) & ~3; }
    static int Step4(int n) { return kOld ? n & ~3 : Round4(n); }
    // reads whole steps, a frame back at least
    static uint32_t Tap(int n) { return uint32_t(std::max((n + 3) & ~3, 16)); }

    // up to a second, less in a room that is dense or dies away early
    static Real EchoTime(const Room& r) {
        Real length = std::clamp((2 - Real(r.density * 0.01f)) * (r.decay - 1) * 5, Real(1), Real(60));
        return length >= 2.5f ? Real(1) : (length - 0.8f) * 0.5882353f;
    }
    static int EchoSamples(const Room& r) {
        int n = Samples(EchoTime(r));
        return kOld ? Step4(n) : n;
    }
    static int Longest(const Line& l) { return int(l.samples.size()) - 1; }

    void SetDelays(const Room& r, const ReverbTable& t) {
        int early = Step4(Samples(r.early_delay));
        int late = kOld ? Step4(Samples(r.late_delay)) : Samples(r.late_delay);
        next.delay[kReflections] = Tap(early);
        for (uint32_t k = 0; k < 4; k++) {
            next.delay[kTaps + k] = Tap(early + Round4(int(late * t.line[k].tap)));
            next.delay[kInputs + k] = Tap(early + Step4(late) + int(input[k]));
            next.delay[kInputs + 4 + k] = next.delay[kInputs + k];
            int length = Round4(Samples(Real(r.late_delay) * t.line[k].comb + t.line[k].comb_base));
            next.delay[kCombs + k] = Tap(std::min(length, Longest(comb[k])));
        }
        next.delay[kEchoes] = Tap(std::min(Step4(EchoSamples(r)), Longest(echo[0])));
        next.delay[kEchoes + 1] = next.delay[kEchoes];
    }

    // places counted from the input, each line needs them from the line before. Two that don't fit shrink alike
    void SetChain(const Room& r, const ReverbTable& t) {
        Real time = EchoTime(r);
        int before = 0;
        for (uint32_t k = 0; k < 4; k++) {
            int first = Step4(Samples(time * t.chain[k]));
            int second = Step4(Samples(time * t.chain[4 + k]));
            int far = std::max(first, second) - before;
            int most = Longest(chain[k]) + kOld;
            float fit = float(most) / far;
            auto place = [&](int n) { return Tap(far > most ? Step4(int((n - before) * fit)) : n - before); };
            next.chain[k * 2] = place(first);
            next.chain[k * 2 + 1] = place(second);
            before = second;
        }
    }

    void SetLevels(const Room& r, const ReverbTable& t) {
        float diffusion = std::clamp(r.diffusion * 0.01f, 0.0f, 1.0f);
        for (uint32_t k = 0; k < 4; k++) next.early[k] = Cut(Gain(r.early_level + r.level) * t.line[k].gain);
        for (uint32_t k = 0; k < 8; k++) next.diff[k] = diffusion * t.sign[k];
        next.late = Cut(Gain(r.late_level + r.level));
        next.rest = Fraction(1 - Real(diffusion));
        next.cross = 0.2f * diffusion;
    }

    void SetFilters(const Room& r) {
        int length = EchoSamples(r);
        next.in_lp = Filter(0, int(r.high_level), r.reference, 48000);
        for (uint32_t k = 0; k < 4; k++) next.loop_lp[k] = LoopFilter(r, Longest(loop[k]) + 1);
        for (Pole& p : next.echo_lp) p = LoopFilter(r, length);
        for (Pole& p : next.chain_lp) p = LoopFilter(r, length / 4);
    }

    void Set(Room r, const ReverbTable& t) {
        r.decay = std::max(r.decay, 0.1f);
        r.high_ratio = std::max(r.high_ratio, 0.1f);
        if (age % kMoveSamples == kJumpSample) Jump();  // a move cut short at its jump has made it
        SetDelays(r, t);
        SetChain(r, t);
        SetLevels(r, t);
        SetFilters(r);
        // the levels and the other delays follow in Move
        Params q = next;
        std::copy(now.delay, now.delay + kMoved, q.delay);
        std::copy(now.early, now.early + 4, q.early);
        q.late = now.late;
        now = q;
        age = 0;
    }
    uint32_t Moving() const { return std::min(age / kMoveSamples, kMoved - 1u); }
    void Jump() { now.delay[Moving()] = next.delay[Moving()]; }
    // of the delay that moves
    float Fade() const {
        float t = float(age % kMoveSamples);
        return age < kAllMoved && t < 256 ? (std::fabs(t - 128) - 1) / 128 : 1;
    }
    void Move() {
        if (age % kGlideSamples == 0) {
            for (uint32_t k = 0; k < 4; k++) now.early[k] = next.early[k] + glide * (now.early[k] - next.early[k]);
            now.late = next.late + glide * (now.late - next.late);
        }
        if (age % kMoveSamples == kJumpSample) Jump();
    }

    // The effect's state as the image ships it: the lines' last words, then from word 70 the parameter block the
    // library writes. Delays are samples times 4, gains 24 bit fractions, early and late gains 16 bit fractions,
    // poles a, b, z
    Reverb(uint32_t state, float level_glide) : glide(level_glide) {
        auto word = [&](uint32_t i) { return R32(state + i * 4) & 0xFFFFFF; };
        auto delay = [&](uint32_t i) { return word(i) >> 2; };
        auto pole = [&](uint32_t i) { return Pole{Frac(word(i)), Frac(word(i + 1))}; };
        uint32_t last_word = 43;
        for (std::span<Line> lines : {std::span<Line>(chain), std::span<Line>(comb), std::span<Line>(loop),
                                      std::span<Line>(echo)}) {
            for (Line& l : lines) {
                l.samples.assign(delay(last_word) + 1, 0.0f);
                last_word += 2;
            }
        }
        now.delay[kReflections] = delay(70);
        for (uint32_t k = 0; k < 4; k++) {
            feed[k] = Frac(word(143 + k));
            input[k] = delay(147 + k);
            now.delay[kTaps + k] = delay(71 + k);
            now.delay[kInputs + k] = now.delay[kInputs + 4 + k] = (delay(75) + input[k] + 3) & ~3u;
            now.delay[kCombs + k] = delay(84 + k);
            now.early[k] = word(99 + k) / 65536.0f;
            now.loop_lp[k] = pole(119 + k * 3);
        }
        for (uint32_t k = 0; k < 8; k++) {
            now.chain[k] = delay(76 + k);
            now.diff[k] = Frac(word(89 + k));
        }
        now.delay[kEchoes] = now.delay[kEchoes + 1] = delay(88);
        now.rest = Frac(word(97));
        now.cross = Frac(word(98));
        now.late = word(103) / 65536.0f;
        now.in_lp = pole(107);
        for (uint32_t k = 0; k < 3; k++) now.chain_lp[k] = pole(110 + k * 3);
        for (uint32_t k = 0; k < 2; k++) now.echo_lp[k] = pole(131 + k * 3);
    }

    // the DSP cuts at full scale each time it stores
    static float Sum(std::initializer_list<float> terms) {
        float sum = *terms.begin();
        for (const float* t = terms.begin() + 1; t != terms.end(); t++) sum = Limit(sum + *t);
        return sum;
    }

    // front left, front right, back left, back right
    std::array<float, 4> Sample(float x) {
        if (age < kAllMoved) Move();
        Params& q = now;
        const uint32_t moving = Moving();
        const float fade = Fade();
        auto read = [&](const Line& from, uint32_t which) {
            float sample = from.Ago(q.delay[which]);
            return which == moving ? sample * fade : sample;
        };
        float spread[8];
        for (uint32_t k = 0; k < 8; k++) spread[k] = chain[k / 2].Ago(q.chain[k]);
        float reflection = read(chain[0], kReflections);
        float early[4], late[4];
        float mixed = 0;
        for (uint32_t k = 0; k < 4; k++) {
            early[k] = Sum({reflection, read(chain[0], kTaps + k), feed[k] * read(comb[k], kCombs + k)});
            late[k] = Sum({loop[k].Ago(0), q.diff[k * 2] * read(chain[0], kInputs + k * 2),
                           q.diff[k * 2 + 1] * read(chain[0], kInputs + k * 2 + 1)});
            mixed += late[k];
        }
        float front = Sum({spread[1], spread[2], spread[4], spread[7]});
        float back = Sum({spread[0], spread[3], spread[5], spread[6]});
        float across = q.cross * Sum({front, back});
        const float echoed[2] = {Sum({q.rest * front, read(echo[0], kEchoes)}),
                                 Sum({q.rest * back, read(echo[1], kEchoes + 1)})};
        std::array<float, 4> out;
        for (uint32_t k = 0; k < 4; k++) {
            out[k] = Limit(q.early[k] * early[k] + q.late * late[k] + q.late * 0.5f * echoed[k / 2]);
            comb[k].Put(early[k]);
            loop[k].Put(q.loop_lp[k].Run(Sum({late[k], -0.5f * mixed, across})));
        }
        chain[0].Put(x);
        for (uint32_t k = 0; k < 3; k++) chain[k + 1].Put(q.chain_lp[k].Run(spread[k * 2 + 1]));
        for (uint32_t k = 0; k < 2; k++) echo[k].Put(q.echo_lp[k].Run(echoed[k]));
        if (age < kAllMoved) age++;
        return out;
    }

    // the input at 48 kHz: halved, filtered, every second sample taken and each result played twice
    void Run(const Buffer& in, Buffer* out[4], uint32_t n) {
        for (uint32_t i = 0; i + 1 < n; i += 2) {
            float x = now.in_lp.Run(in[i] * 0.5f);
            now.in_lp.Run(in[i + 1] * 0.5f);
            std::array<float, 4> y = Sample(x);
            for (uint32_t k = 0; k < 4; k++) {
                for (uint32_t twice : {i, i + 1}) (*out[k])[twice] = Limit((*out[k])[twice] + y[k]);
            }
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
    if (!e.reverb || !g_table) return;
    Room room;
    std::memcpy(&room, p, sizeof(room));
    e.reverb->Set(room, *g_table);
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
