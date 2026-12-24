#pragma once
#include <dxgiformat.h>

#include <cstdint>
#include <unordered_set>
#include <vector>

namespace gpu {

// what every backend keeps of a console surface it draws into: its console and host size and format, what the CPU
// saw of it
struct TargetBase {
    bool depth = false;
    uint32_t gw = 0, gh = 0, w = 0, h = 0;
    uint32_t data = 0, bytes = 0;
    uint64_t epoch = 0, sig = 0;  // last lock seen, guest memory as last matched
    bool drawn = false;           // the GPU wrote it since the last readback
    uint64_t written = 0;         // the renderer's write count when last drawn or cleared
    float wscale = 0;  // a depth target's zparams.x from the last w buffer draw that wrote it, 0 when none has
    bool program_depth = false;   // only vertex programs wrote its depth since the clear
    std::unordered_set<uint64_t> program_meshes;  // Assembled::mesh of draws whose depth came from programs
    std::vector<uint8_t> read;    // what Sync left in guest memory
    DXGI_FORMAT fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    float range = 1;         // colour held divided by it until the hooks resolve the target
    uint64_t tag = ~0ull;    // the hooks'
};

}  // namespace gpu
