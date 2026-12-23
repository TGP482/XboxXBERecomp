#pragma once
// F3's title side: the captured frame's Direct3D calls in the order the title makes them, each with the guest code that
// made it. frame.txt lists what the renderer drew or skipped
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace gpu {

struct State;

// a capture's folder, named by the time
std::filesystem::path CaptureFolder(const std::string& prefix = "");
// where the frame F3 asked for goes, set before the renderer starts on it
inline std::filesystem::path g_capture_dir;

// the calling thread and the return addresses on its stack. gpu/capture.cpp sets it, a game with its own leaves it null
inline void (*g_print_callers)(std::FILE* out) = nullptr;

class CallLog {
public:
    ~CallLog() { Close(); }
    explicit operator bool() const { return out_ != nullptr; }
    void Open(const std::filesystem::path& dir);
    void Close();
    void Add(const char* fmt, ...) __attribute__((format(printf, 2, 3)));

private:
    std::FILE* out_ = nullptr;
    uint32_t calls_ = 0;
};
inline CallLog g_calls;  // the title's Direct3D thread, open for the frame F3 captures

// frame.txt lines every renderer writes. A draw it leaves out, and why
void CapSkip(std::FILE* out, uint32_t line, const State& s, uint32_t prim, uint32_t count, const char* why);
inline constexpr char kNoVertices[] = "no vertices, vertex layout or mapped vertex memory";
struct DrawSamples {
    uint32_t line;
    uint64_t passed;  // host samples
};
void CapPassed(std::FILE* out, const std::vector<DrawSamples>& draws);

}  // namespace gpu
