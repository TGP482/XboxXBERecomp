#include "xdk/sound_capture.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <system_error>
#include <utility>

#include "audio/audio.h"
#include "core/log.h"
#include "gpu/capture.h"
#include "kernel/kernel.h"

namespace dsound {

namespace {

struct FileHead {
    char magic[8];
    uint32_t version;
    uint32_t surround;
};
constexpr FileHead kHead = {{'X', 'B', 'E', 'S', 'O', 'U', 'N', 'D'}, 1, 0};

struct WavHead {
    char riff[4];
    uint32_t riff_bytes;
    char wave[4];
    char format[4];
    uint32_t format_bytes;
    uint16_t tag;
    uint16_t channels;
    uint32_t rate;
    uint32_t bytes_per_second;
    uint16_t align;
    uint16_t bits;
    uint16_t extra_bytes;
    uint16_t valid_bits;
    uint32_t speakers;
    uint8_t sub_format[16];
    char data[4];
    uint32_t data_bytes;
};
static_assert(sizeof(WavHead) == 68);

WavHead HeadOf(uint32_t channels, uint32_t rate, uint32_t bits, uint32_t data_bytes) {
    constexpr uint8_t kPcm = 1;
    constexpr uint8_t kFloat = 3;
    WavHead h = {{'R', 'I', 'F', 'F'}, 0, {'W', 'A', 'V', 'E'}, {'f', 'm', 't', ' '}, 40, 0xFFFE, 0, 0, 0, 0,
                 0, 22, 0, 0,
                 {0, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71},
                 {'d', 'a', 't', 'a'}, 0};
    h.sub_format[0] = bits == 32 ? kFloat : kPcm;
    h.channels = uint16_t(channels);
    h.rate = rate;
    h.bits = h.valid_bits = uint16_t(bits);
    h.align = uint16_t(channels * bits / 8);
    h.bytes_per_second = rate * h.align;
    h.data_bytes = data_bytes;
    h.riff_bytes = uint32_t(sizeof(h)) - 8 + data_bytes;
    return h;
}

// calls carry no types: a small whole number, else what reads as a float, else hex
void PrintValue(std::FILE* out, uint32_t value) {
    constexpr int32_t kWhole = 1000000;
    constexpr float kLargest = 1e9f;  // DS3D_DEFAULTMAXDISTANCE
    constexpr float kSmallest = 1e-6f;
    int32_t whole = int32_t(value);
    float real = std::bit_cast<float>(value);
    if (whole > -kWhole && whole < kWhole) std::fprintf(out, " %d", whole);
    else if (std::fabs(real) >= kSmallest && std::fabs(real) <= kLargest) std::fprintf(out, " %g", double(real));
    else std::fprintf(out, " %08X", value);
}

// the others have their object first, which the line already names
bool IsFreeFunction(std::string_view name) {
    return name.starts_with("XAudio") || name.starts_with("DirectSound") || name == "SetEffect";
}

void CloseFile(std::FILE*& file) {
    if (file) std::fclose(std::exchange(file, nullptr));
}

}  // namespace

// a structure shorter than the call's own may end at memory that is not there
void Call::Copy(uint32_t at, uint32_t bytes) {
    if (!bytes || !mem::IsCommitted(at) || !mem::IsCommitted(at + bytes - 1)) return;
    const uint8_t* from = static_cast<const uint8_t*>(kernel::HostPtr(at));
    memory.push_back({at, std::vector<uint8_t>(from, from + bytes)});
}

Call ReadCall(const Record& r) {
    Call call;
    uint32_t count = 0;
    if (r.bytes.size() < sizeof(count)) return call;
    std::memcpy(&count, r.bytes.data(), sizeof(count));
    size_t name_at = sizeof(count) + size_t(count) * 4;
    if (count > Call::kMaxArgs || name_at > r.bytes.size()) return call;
    call.object = r.head.at;
    call.count = count;
    std::memcpy(call.args.data(), r.bytes.data() + sizeof(count), size_t(count) * 4);
    call.name = {reinterpret_cast<const char*>(r.bytes.data()) + name_at, r.bytes.size() - name_at};
    return call;
}

void WriteWav(const std::filesystem::path& file, uint32_t channels, uint32_t rate, uint32_t bits,
              std::span<const std::byte> samples) {
    std::FILE* out = _wfopen(file.c_str(), L"wb");
    if (!out) return;
    WavHead h = HeadOf(channels, rate, bits, uint32_t(samples.size()));
    std::fwrite(&h, sizeof(h), 1, out);
    std::fwrite(samples.data(), 1, samples.size(), out);
    CloseFile(out);
}

bool WavFile::Open(const std::filesystem::path& file, bool surround) {
    out_ = _wfopen(file.c_str(), L"wb");
    channels_ = surround ? audio::kChannels : 2;
    frames_ = 0;
    if (out_) WriteHeader();
    return out_ != nullptr;
}

bool WavFile::OpenBin(const std::filesystem::path& file, uint32_t silence) {
    out_ = _wfopen(file.c_str(), L"wb");
    channels_ = 1;
    frames_ = silence;
    if (!out_) return false;
    WriteHeader();
    std::fseek(out_, long(silence * sizeof(float)), SEEK_CUR);
    return true;
}

void WavFile::AddBin(const float* samples, uint32_t frames) {
    if (!out_) return;
    frames_ += frames;
    std::fwrite(samples, sizeof(float), frames, out_);
}

void WavFile::WriteHeader() {
    constexpr uint32_t kStereoSpeakers = 0x3;
    constexpr uint32_t kSurroundSpeakers = 0x3F;
    WavHead h = HeadOf(channels_, audio::kRate, 32, frames_ * channels_ * uint32_t(sizeof(float)));
    if (channels_ == 2) h.speakers = kStereoSpeakers;
    if (channels_ == audio::kChannels) h.speakers = kSurroundSpeakers;
    std::fwrite(&h, sizeof(h), 1, out_);
}

void WavFile::Add(const float* mix, uint32_t frames) {
    if (!out_) return;
    frames_ += frames;
    if (channels_ == audio::kChannels) {
        std::fwrite(mix, sizeof(float) * channels_, frames, out_);
        return;
    }
    // centre and back pair at -3 dB, no sub, as audio/xaudio2.cpp folds them
    constexpr float kFold = 0.707f;
    for (uint32_t i = 0; i < frames; i++) {
        const float* f = mix + size_t(i) * audio::kChannels;
        float centre = f[2] * kFold;
        float pair[2] = {f[0] + centre + f[4] * kFold, f[1] + centre + f[5] * kFold};
        std::fwrite(pair, sizeof(pair), 1, out_);
    }
}

void WavFile::Close() {
    if (!out_) return;
    std::fseek(out_, 0, SEEK_SET);
    WriteHeader();
    CloseFile(out_);
}

void Capture::Start(bool surround) {
    // the output thread writes as it mixes, a large buffer keeps it off the disk
    constexpr size_t kBuffer = 1 << 20;
    Stop();
    dir_ = gpu::CaptureFolder("sound_");
    std::error_code ec;
    std::filesystem::create_directories(dir_, ec);
    file_ = _wfopen((dir_ / L"sound.capture").c_str(), L"wb");
    calls_ = _wfopen((dir_ / L"calls.txt").c_str(), L"w");
    if (!file_ || !calls_ || !wav_.Open(dir_ / L"mix.wav", surround)) {
        LOGE("sound capture: %s cannot be written", dir_.string().c_str());
        CloseFile(file_);
        CloseFile(calls_);
        return;
    }
    std::setvbuf(file_, nullptr, _IOFBF, kBuffer);
    std::setvbuf(calls_, nullptr, _IOFBF, kBuffer);
    FileHead head = kHead;
    head.surround = surround;
    std::fwrite(&head, sizeof(head), 1, file_);
    std::fputs("seconds, voice (0 for the device), call, its arguments, { what they point at } = its answer ", calls_);
    std::fputs("| thread, return addresses on its stack\n", calls_);
    std::fputs("a Get or Lock has what it filled in, PacketDone tells the title of a packet with its status\n", calls_);
    std::fputs("lines without an answer were set before the capture\n", calls_);
    start_ = std::chrono::steady_clock::now();
    LOGR("sound capture: started");
}

void Capture::Stop() {
    if (!file_) return;
    CloseFile(file_);
    CloseFile(calls_);
    wav_.Close();
    pages_.clear();
    LOGR("sound capture: saved in %s", dir_.string().c_str());
}

uint32_t Capture::Now() const {
    using namespace std::chrono;
    return uint32_t(duration_cast<microseconds>(steady_clock::now() - start_).count());
}

void Capture::Write(RecordKind kind, uint32_t at, Bytes first, Bytes second) {
    RecordHead head = {kind, Now(), at, uint32_t(first.size() + second.size())};
    std::fwrite(&head, sizeof(head), 1, file_);
    std::fwrite(first.data(), 1, first.size(), file_);
    std::fwrite(second.data(), 1, second.size(), file_);
}

void Capture::Add(const Call& call) {
    for (const GuestBytes& m : call.memory) Write(RecordKind::Memory, m.at, std::as_bytes(std::span(m.bytes)));
    uint32_t words[1 + Call::kMaxArgs] = {call.count};
    std::copy_n(call.args.begin(), call.count, words + 1);
    std::span<const char> name(call.name.data(), call.name.size());
    Write(RecordKind::Call, call.object, std::as_bytes(std::span(words, 1 + call.count)), std::as_bytes(name));
}

void Capture::Print(const Call& call, std::optional<uint32_t> result) {
    std::fprintf(calls_, "%10.4f %08X %.*s", Now() / 1e6, call.object, int(call.name.size()), call.name.data());
    for (uint32_t i = !IsFreeFunction(call.name); i < call.count; i++) PrintValue(calls_, call.args[i]);
    for (const GuestBytes& m : call.memory) {
        std::fputs(" {", calls_);
        for (size_t at = 0; at + 4 <= m.bytes.size(); at += 4) {
            uint32_t value;
            std::memcpy(&value, &m.bytes[at], 4);
            PrintValue(calls_, value);
        }
        std::fputs(" }", calls_);
    }
    if (result) {
        std::fputs(" =", calls_);
        PrintValue(calls_, *result);
        if (gpu::g_print_callers) gpu::g_print_callers(calls_);
    }
    std::fputc('\n', calls_);
}

void Capture::Keep(uint32_t at, uint32_t bytes) {
    uint64_t end = uint64_t(at) + bytes;
    for (uint64_t page = at & ~(mem::kPage - 1); page < end; page += mem::kPage) {
        if (!mem::IsCommitted(uint32_t(page))) continue;
        const uint8_t* now = static_cast<const uint8_t*>(kernel::HostPtr(uint32_t(page)));
        std::vector<uint8_t>& kept = pages_[uint32_t(page)];
        if (!kept.empty() && !std::memcmp(kept.data(), now, mem::kPage)) continue;
        kept.assign(now, now + mem::kPage);
        Write(RecordKind::Memory, uint32_t(page), std::as_bytes(std::span(kept)));
    }
}

void Capture::AddBlock(const float* mix, uint32_t frames) {
    Write(RecordKind::Block, frames);
    wav_.Add(mix, frames);
}

CaptureReader::~CaptureReader() { CloseFile(file_); }

bool CaptureReader::Open(const std::filesystem::path& file) {
    file_ = _wfopen(file.c_str(), L"rb");
    FileHead head = {};
    if (!file_ || std::fread(&head, sizeof(head), 1, file_) != 1) return false;
    surround_ = head.surround != 0;
    return !std::memcmp(head.magic, kHead.magic, sizeof(head.magic)) && head.version == kHead.version;
}

bool CaptureReader::Next(Record& r) {
    constexpr uint32_t kMostBytes = 64u << 20;  // more is a damaged file
    if (std::fread(&r.head, sizeof(r.head), 1, file_) != 1 || r.head.bytes > kMostBytes) return false;
    r.bytes.resize(r.head.bytes);
    return std::fread(r.bytes.data(), 1, r.bytes.size(), file_) == r.bytes.size();
}

}  // namespace dsound
