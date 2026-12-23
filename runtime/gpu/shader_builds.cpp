#include "gpu/shader_builds.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cstring>
#include <deque>
#include <thread>

#include "core/log.h"
#include "gpu/shaders.h"

using Microsoft::WRL::ComPtr;

namespace gpu {

namespace {

struct Pool {
    std::mutex lock;
    std::condition_variable wake;
    std::condition_variable idle;  // running fell to 0
    std::deque<std::function<void()>> jobs;
    bool started = false;
    int running = 0;
};

// never freed: build threads may still run when the process exits
Pool& Builds() {
    static Pool* p = new Pool;
    return *p;
}

void Run() {
    Pool& p = Builds();
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock lock(p.lock);
            p.wake.wait(lock, [&] { return !p.jobs.empty(); });
            job = std::move(p.jobs.front());
            p.jobs.pop_front();
            p.running++;
        }
        job();
        std::lock_guard lock(p.lock);
        if (--p.running == 0) p.idle.notify_all();
    }
}

void StartThreads() {
    // the title's thread, the render thread and audio keep theirs
    int cores = int(std::thread::hardware_concurrency());
    int n = std::clamp(cores - 3, 1, 4);
    for (int i = 0; i < n; i++) std::thread(Run).detach();
    LOGR("Shader build threads: %d", n);
}

}  // namespace

void PostBuild(std::function<void()> job) {
    Pool& p = Builds();
    {
        std::lock_guard lock(p.lock);
        p.jobs.push_back(std::move(job));
        if (!p.started) StartThreads();
        p.started = true;
    }
    p.wake.notify_one();
}

void DropBuilds() {
    Pool& p = Builds();
    std::unique_lock lock(p.lock);
    p.jobs.clear();
    p.idle.wait(lock, [&] { return p.running == 0; });
}

ComPtr<ID3DBlob> ShaderBuilds::CompileDxbc(const std::string& src, const std::string& entry,
                                           const std::string& profile, std::string& errors) {
    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> err;
    HRESULT hr = D3DCompile(src.data(), src.size(), nullptr, nullptr, nullptr, entry.c_str(), profile.c_str(),
                            D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &code, &err);
    if (SUCCEEDED(hr)) return code;
    if (err) errors = static_cast<const char*>(err->GetBufferPointer());
    return nullptr;
}

uint64_t ShaderBuilds::Register(std::string src, const char* entry, const char* profile) {
    // one source can hold several entry points
    uint64_t profile_seed = Hash(profile, std::strlen(profile));
    uint64_t entry_seed = Hash(entry, std::strlen(entry), profile_seed);
    uint64_t hash = Hash(src.data(), src.size(), entry_seed);
    std::lock_guard lock(lock_);
    auto [it, fresh] = shaders_.try_emplace(hash);
    if (fresh) {
        it->second.text = std::move(src);
        it->second.entry = entry;
        it->second.profile = profile;
    }
    return hash;
}

bool ShaderBuilds::Ready(uint64_t hash) {
    std::lock_guard lock(lock_);
    return shaders_[hash].state == State::Done;
}

ID3DBlob* ShaderBuilds::Code(uint64_t hash) {
    std::unique_lock lock(lock_);
    Shader& s = shaders_[hash];
    done_.wait(lock, [&] { return s.state != State::Compiling; });
    if (s.state == State::Done) return s.code.Get();
    s.state = State::Compiling;
    lock.unlock();
    std::string errors;
    ComPtr<ID3DBlob> code = compiler_(s.text, s.entry, s.profile, errors);
    if (!code) {
        LOGE("%s compile failed: %s", s.profile.c_str(), errors.c_str());
        LOGE("%s", s.text.c_str());
    }
    lock.lock();
    s.code = std::move(code);
    s.text = {};
    s.state = State::Done;
    done_.notify_all();
    return s.code.Get();
}

}  // namespace gpu
