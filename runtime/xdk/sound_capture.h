#pragma once
// F4's sound capture, a folder in captures: calls.txt lists every DirectSound call with its values, its answer and the
// guest code that made it, voices.txt how each sound was played, sounds holds their samples, bins each mix bin before
// the effects and their levels, mix.wav is the mix as it was heard, threads.txt and memory.bin are the guest at the
// start, and sound.capture dropped on the executable is mixed again by that build
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsound {

// set by the SDK's dsound.cpp, null in a game with its own DirectSound
inline void (*g_toggle_capture)() = nullptr;  // any thread: starts a capture or ends the running one
// the new WAV beside the capture, empty when it cannot be mixed. xbe: the title's image, for the tables in it
inline std::filesystem::path (*g_remix)(const std::filesystem::path& capture, std::span<const uint8_t> xbe) = nullptr;
inline constexpr wchar_t kCaptureExtension[] = L".capture";

struct GuestBytes {
    uint32_t at;
    std::vector<uint8_t> bytes;
};

// a DirectSound call with the guest memory its arguments point at
struct Call {
    static constexpr uint32_t kMaxArgs = 8;
    std::string_view name;
    uint32_t object = 0;  // the voice, 0 for the device
    uint32_t count = 0;
    std::array<uint32_t, kMaxArgs> args = {};
    std::vector<GuestBytes> memory;

    void Copy(uint32_t at, uint32_t bytes);
};

enum class RecordKind : uint32_t { Memory, Call, Voice, End, Effects, Block };

// sound.capture holds these after its header, each followed by its bytes
struct RecordHead {
    RecordKind kind;
    uint32_t time;  // microseconds into the capture
    uint32_t at;    // Memory: guest address, Call, Voice and End: the voice, Block: frames
    uint32_t bytes;
};
struct Record {
    RecordHead head;
    std::vector<uint8_t> bytes;
};
Call ReadCall(const Record& r);  // its name points into the record

// 8 or 16 bit PCM
void WriteWav(const std::filesystem::path& file, uint32_t channels, uint32_t rate, uint32_t bits,
              std::span<const std::byte> samples);

// 48 kHz float: 5.1, the stereo a two channel output plays, or one mix bin
class WavFile {
public:
    ~WavFile() { Close(); }
    bool Open(const std::filesystem::path& file, bool surround);
    void Add(const float* mix, uint32_t frames);  // audio::kChannels interleaved
    bool OpenBin(const std::filesystem::path& file, uint32_t silence);  // frames of it first
    void AddBin(const float* samples, uint32_t frames);
    void Close();

private:
    void WriteHeader();
    std::FILE* out_ = nullptr;
    uint32_t channels_ = 2;
    uint32_t frames_ = 0;
};

// under DirectSound's lock
class Capture {
public:
    using Bytes = std::span<const std::byte>;
    explicit operator bool() const { return file_ != nullptr; }
    const std::filesystem::path& Folder() const { return dir_; }
    void Start(bool surround);
    void Stop();
    void Add(const Call& call);
    void Print(const Call& call, std::optional<uint32_t> result = {});  // to calls.txt, once the call is over
    void Keep(uint32_t at, uint32_t bytes);  // guest memory, the pages that changed since they were last kept
    void Write(RecordKind kind, uint32_t at, Bytes first = {}, Bytes second = {});
    void AddBlock(const float* mix, uint32_t frames);

private:
    uint32_t Now() const;
    std::FILE* file_ = nullptr;
    std::FILE* calls_ = nullptr;
    WavFile wav_;
    std::filesystem::path dir_;
    std::chrono::steady_clock::time_point start_;
    std::unordered_map<uint32_t, std::vector<uint8_t>> pages_;
};
inline Capture g_capture;

class CaptureReader {
public:
    ~CaptureReader();
    bool Open(const std::filesystem::path& file);
    bool Surround() const { return surround_; }
    bool Next(Record& r);

private:
    std::FILE* file_ = nullptr;
    bool surround_ = false;
};

}  // namespace dsound
