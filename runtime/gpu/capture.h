#pragma once
// F3's title side: the captured frame's Direct3D calls in the order the title makes them, each with the guest code that
// made it. frame.txt lists what the renderer drew, so a draw only calls.txt has was skipped
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>

namespace gpu {

// a capture's folder, named by the time
std::filesystem::path CaptureFolder(const std::string& prefix = "");
// where the frame F3 asked for goes, set before the renderer starts on it
inline std::filesystem::path g_capture_dir;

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

}  // namespace gpu
