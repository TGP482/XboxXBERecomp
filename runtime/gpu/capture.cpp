#include "gpu/capture.h"

#include <cstdarg>
#include <system_error>
#include <utility>

#include "app/app.h"
#include "core/diag.h"
#include "gpu/state.h"
#include "kernel/kernel.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace gpu {

std::filesystem::path CaptureFolder(const std::string& prefix) {
    SYSTEMTIME t;
    GetLocalTime(&t);
    char stamp[32];
    std::snprintf(stamp, sizeof(stamp), "%02u%02u%02u", t.wHour, t.wMinute, t.wSecond);
    std::filesystem::path root = diag::CaptureDir();
    if (root.empty()) root = "captures";
    std::error_code ec;
    return std::filesystem::weakly_canonical(app::ExeDir() / root / (prefix + stamp), ec);
}

static void PrintCallers(std::FILE* out) {
    constexpr int kStackWords = 64;
    kernel::Thread* t = kernel::Current();
    if (!t || !t->ctx) return;
    std::fprintf(out, " | thread %X", t->id);
    for (const kernel::StackEntry& e : kernel::GuestStack(*t->ctx, kStackWords)) {
        std::fprintf(out, " %08X", e.returns_to);
    }
}

[[maybe_unused]] static const bool g_callers_ready = [] {
    g_print_callers = PrintCallers;
    return true;
}();

void CallLog::Open(const std::filesystem::path& dir) {
    Close();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    out_ = _wfopen((dir / "calls.txt").c_str(), L"w");
    calls_ = 0;
}

void CallLog::Close() {
    if (out_) std::fclose(std::exchange(out_, nullptr));
}

void CallLog::Add(const char* fmt, ...) {
    std::fprintf(out_, "%04u ", calls_++);
    va_list args;
    va_start(args, fmt);
    std::vfprintf(out_, fmt, args);
    va_end(args);
    PrintCallers(out_);
    std::fputc('\n', out_);
}

void CapSkip(std::FILE* out, uint32_t line, const State& s, uint32_t prim, uint32_t count, const char* why) {
    std::fprintf(out, "%04u skipped draw rt %08X prim %u count %u vs %08X ps %08X: %s\n", line, s.rt.data, prim, count,
                 s.vs_handle, s.ps ? s.ps->handle : 0, why);
}

void CapPassed(std::FILE* out, const std::vector<DrawSamples>& draws) {
    std::fprintf(out, "host samples each draw passed\n");
    for (const DrawSamples& d : draws) {
        std::fprintf(out, "%04u passed %llu\n", d.line, static_cast<unsigned long long>(d.passed));
    }
}

}  // namespace gpu
