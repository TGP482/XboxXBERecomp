// Shaders and pipelines built off the render thread.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3dcommon.h>
#include <wrl/client.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>

namespace gpu {

// longest a frame missing draws keeps the last whole frame on screen
constexpr auto kHoldMax = std::chrono::milliseconds(200);

// shadercache\<exe><suffix> beside the executable, its folder made
std::filesystem::path CacheFile(const wchar_t* suffix);

// runs job on a build thread; background: once no other job waits
void PostBuild(std::function<void()> job, bool background = false);
// drops the jobs not started and waits for the running ones, before the renderer they reach goes
void DropBuilds();

// Shaders by source hash, any thread. Register keeps the source, Code compiles it the first time it is asked for and
// saves the result in shadercache, where later runs find it.
class ShaderBuilds {
public:
    // null with the errors when it fails
    using Compiler = Microsoft::WRL::ComPtr<ID3DBlob> (*)(const std::string& src, const std::string& entry,
                                                          const std::string& profile, std::string& errors);
    explicit ShaderBuilds(Compiler compiler = CompileDxbc) : compiler_(compiler) {}
    uint64_t Register(std::string src, const char* entry, const char* profile);
    ID3DBlob* Code(uint64_t hash);  // null when it does not compile, the errors logged once
    bool Ready(uint64_t hash);      // Code returns at once
    bool AddSaved(uint64_t hash);   // registers a shader shadercache has, without its source; false when it has none

private:
    static Microsoft::WRL::ComPtr<ID3DBlob> CompileDxbc(const std::string& src, const std::string& entry,
                                                        const std::string& profile, std::string& errors);
    enum class State { Source, Compiling, Done };
    struct Shader {
        std::string text;
        std::string entry;
        std::string profile;
        Microsoft::WRL::ComPtr<ID3DBlob> code;
        State state = State::Source;
    };
    Compiler compiler_;
    std::unordered_map<uint64_t, Shader> shaders_;
    std::mutex lock_;
    std::condition_variable done_;
};

}  // namespace gpu
