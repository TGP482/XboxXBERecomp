#include "gpu/shader_builds.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

#include "app/app.h"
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
    std::deque<std::function<void()>> background;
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
            p.wake.wait(lock, [&] { return !p.jobs.empty() || !p.background.empty(); });
            auto& from = p.jobs.empty() ? p.background : p.jobs;
            job = std::move(from.front());
            from.pop_front();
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

// shadercache\<exe>_shaders.bin: a record per shader, its code right behind it
struct CodeRecord {
    uint64_t hash;
    uint64_t check;
    uint64_t size;
};
constexpr uint64_t kCodeVersion = 1;  // raise it when the compile flags change, older code is then built again

uint64_t CodeCheck(uint64_t hash, const void* code, size_t size) { return Hash(code, size, hash ^ kCodeVersion); }

// compiled code from this run and earlier ones, for every renderer: the source hash covers the profile
struct SavedCode {
    std::mutex lock;
    std::unordered_map<uint64_t, ComPtr<ID3DBlob>> code;
    HANDLE file = INVALID_HANDLE_VALUE;
};

// returns where the good records end: a run killed while writing leaves half of one
size_t ReadRecords(const std::vector<uint8_t>& file, std::unordered_map<uint64_t, ComPtr<ID3DBlob>>& code) {
    size_t at = 0;
    while (file.size() - at >= sizeof(CodeRecord)) {
        CodeRecord r;
        std::memcpy(&r, &file[at], sizeof(r));
        size_t start = at + sizeof(r);
        if (!r.size || r.size > file.size() - start) break;
        if (CodeCheck(r.hash, &file[start], r.size) != r.check) break;
        ComPtr<ID3DBlob> blob;
        if (FAILED(D3DCreateBlob(r.size, &blob))) break;
        std::memcpy(blob->GetBufferPointer(), &file[start], r.size);
        code[r.hash] = std::move(blob);
        at = start + r.size;
    }
    return at;
}

void OpenSavedCode(SavedCode& saved) {
    std::filesystem::path path = CacheFile(L"_shaders.bin");
    std::vector<uint8_t> file;
    if (std::ifstream f{path, std::ios::binary | std::ios::ate}) {
        file.resize(size_t(f.tellg()));
        f.seekg(0);
        if (!f.read(reinterpret_cast<char*>(file.data()), std::streamsize(file.size()))) file.clear();
    }
    size_t good = ReadRecords(file, saved.code);
    std::error_code ec;
    if (good < file.size()) std::filesystem::resize_file(path, good, ec);

    // append access only, so a second copy of the game can add to the same file
    DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    saved.file = CreateFileW(path.c_str(), FILE_APPEND_DATA, share, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (saved.file == INVALID_HANDLE_VALUE) LOGE("Shader cache: can't write %ls (%lu)", path.c_str(), GetLastError());
    LOGR("Shader cache: %zu shaders, %.1f MB", saved.code.size(), double(good) / 1048576.0);
}

// never freed, for the same reason as Builds
SavedCode& Saved() {
    static SavedCode* saved = [] {
        auto* s = new SavedCode;
        OpenSavedCode(*s);
        return s;
    }();
    return *saved;
}

ComPtr<ID3DBlob> FindSaved(uint64_t hash) {
    SavedCode& saved = Saved();
    std::lock_guard lock(saved.lock);
    auto it = saved.code.find(hash);
    return it != saved.code.end() ? it->second : nullptr;
}

void Save(uint64_t hash, ID3DBlob* code) {
    SavedCode& saved = Saved();
    std::lock_guard lock(saved.lock);
    if (!saved.code.emplace(hash, code).second || saved.file == INVALID_HANDLE_VALUE) return;
    size_t size = code->GetBufferSize();
    CodeRecord r{hash, CodeCheck(hash, code->GetBufferPointer(), size), size};
    // one write for both, or another copy's record could land in between
    std::vector<uint8_t> out(sizeof(r) + size);
    std::memcpy(out.data(), &r, sizeof(r));
    std::memcpy(out.data() + sizeof(r), code->GetBufferPointer(), size);
    DWORD wrote = 0;
    WriteFile(saved.file, out.data(), DWORD(out.size()), &wrote, nullptr);
}

}  // namespace

std::filesystem::path CacheFile(const wchar_t* suffix) {
    std::error_code ec;
    std::filesystem::path dir = app::ExeDir() / "shadercache";
    std::filesystem::create_directories(dir, ec);
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    return dir / (std::filesystem::path(exe).stem().wstring() + suffix);
}

void PostBuild(std::function<void()> job, bool background) {
    Pool& p = Builds();
    {
        std::lock_guard lock(p.lock);
        (background ? p.background : p.jobs).push_back(std::move(job));
        if (!p.started) StartThreads();
        p.started = true;
    }
    p.wake.notify_one();
}

void DropBuilds() {
    Pool& p = Builds();
    std::unique_lock lock(p.lock);
    p.jobs.clear();
    p.background.clear();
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
    if (!fresh) return hash;
    Shader& s = it->second;
    s.code = FindSaved(hash);
    if (s.code) {
        s.state = State::Done;
        return hash;
    }
    s.text = std::move(src);
    s.entry = entry;
    s.profile = profile;
    return hash;
}

bool ShaderBuilds::Ready(uint64_t hash) {
    std::lock_guard lock(lock_);
    return shaders_[hash].state == State::Done;
}

bool ShaderBuilds::AddSaved(uint64_t hash) {
    ComPtr<ID3DBlob> code = FindSaved(hash);
    if (!code) return false;
    std::lock_guard lock(lock_);
    auto [it, fresh] = shaders_.try_emplace(hash);
    if (fresh) {
        it->second.code = std::move(code);
        it->second.state = State::Done;
    }
    return true;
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
    if (code) {
        Save(hash, code.Get());
    } else {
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
