#pragma once
// The pipelines a game draws with, as lines of text: config\pipelines.txt in the game's repo. Its vertex programs and
// pixel shaders are named by hash only, and the player's settings are left out.
#include <cstdint>

#include "gpu/backend_common.h"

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

}  // namespace gpu
