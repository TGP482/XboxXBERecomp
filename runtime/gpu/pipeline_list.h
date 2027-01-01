#pragma once
// The pipelines a game draws with, as lines of text: config\pipelines.txt in the game's repo. Its vertex programs and
// pixel shaders are named by hash only, and the player's settings are left out.
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "app/app.h"
#include "gpu/backend_common.h"
#include "gpu/shader_builds.h"

namespace gpu {

// what a vertex shader's HLSL is made from
struct VertexRecipe {
    uint64_t program = 0;  // VertexShader::hash, 0 for the fixed function pipeline
    uint64_t decode = 0;
    FixedKey fixed;
    uint32_t regs = 0;
    uint32_t pretransformed = 0;
    uint32_t quad = 0;
    uint32_t sprite = 0;
    uint32_t variant = 0;
};

struct PixelRecipe {
    uint64_t combiners = 0;  // CombinerHash, 0 for the fixed function stages
    PixelKey key;            // without the combiners
};

struct PipelineRecipe {
    // vs and ps are the hashes of their recipes, samples 0 takes the MSAA setting, zslope is at the console's size
    PsoKey key;
    uint64_t slope_width = 0;  // the depth target's console width, which zslope is scaled by; 0 without a slope
};

// a pixel shader's combiner words, with the texture modes as the title set them
uint64_t CombinerHash(const PixelKey& k, uint32_t tex_modes);

struct DrawnPipeline {
    const State& state;
    const Assembled& vertices;
    const DrawShaders& shaders;
    const PixelKey& pixel;
    const PsoKey& key;
    const TargetBase* colour;
    const TargetBase* depth;
    GuestExtent screen;
};

// writes a new pipeline to shadercache\<exe>_pipelines.txt, which the next build adds to the list. Render thread, before
// the draw changes its targets
void RecordPipeline(const DrawnPipeline& d);

// config\pipelines.txt's recipes, shaders by the hash the draws name them by
struct ListedRecipes {
    std::unordered_map<uint64_t, VertexRecipe> vertex;
    std::unordered_map<uint64_t, PixelRecipe> pixel;
    std::vector<PipelineRecipe> draws;
};

// the list as one renderer draws it
struct PipelineList {
    app::Renderer renderer;
    std::unique_ptr<ShaderBuilds> builds;
    std::vector<uint64_t> unbuilt;          // in builds, no earlier run compiled them
    std::vector<PipelineRecipe> pipelines;  // vs and ps: source hashes
    ListedRecipes waiting;                  // the shaders the xbe doesn't hold, and the draws that need them
    std::unordered_map<uint64_t, uint64_t> sources;  // recipe to source hash
};
PipelineList ReadPipelineList(app::Renderer renderer, const std::vector<uint8_t>& xbe);

void KeepPipelines(PipelineList list);
// those whose shaders were built since the last call, none for a renderer the list wasn't read for
std::vector<PipelineRecipe> TakePipelines(app::Renderer renderer);

// the key a draw has under these settings
PsoKey HostKey(const PipelineRecipe& r, float scale, uint32_t msaa);

}  // namespace gpu
