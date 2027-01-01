#include "gpu/pipeline_list.h"

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <type_traits>
#include <unordered_set>

#include "core/log.h"
#include "gpu/shader_builds.h"

namespace gpu {

namespace {

// a line's first word. A struct that changes needs new ones, so lines of the old layout are passed over
constexpr char kVertexLine[] = "v1";
constexpr char kPixelLine[] = "p1";
constexpr char kDrawLine[] = "d1";
static_assert(sizeof(VertexRecipe) == 64 && sizeof(PixelRecipe) == 360 && sizeof(PipelineRecipe) == 200);

// PixelKey's combiner words, count to compare_mode
constexpr size_t kCombinersAt = offsetof(PixelKey, count);
constexpr size_t kCombinerBytes = offsetof(PixelKey, ff) - kCombinersAt;

// the recipe's words in hex, the zeros at its end left off
template <class T>
std::string Line(const char* kind, const T& recipe) {
    static_assert(std::is_trivially_copyable_v<T>);
    uint32_t words[sizeof(T) / 4];
    std::memcpy(words, &recipe, sizeof(T));
    size_t count = std::size(words);
    while (count && !words[count - 1]) count--;
    std::string line = kind;
    for (size_t i = 0; i < count; i++) {
        char word[12];
        std::snprintf(word, sizeof(word), " %x", words[i]);
        line += word;
    }
    return line;
}

struct RecordedLines {
    std::unordered_set<std::string> known;
    std::ofstream file;
};

RecordedLines& Recorded() {
    static RecordedLines recorded = [] {
        RecordedLines r;
        std::filesystem::path path = CacheFile(L"_pipelines.txt");
        std::ifstream earlier(path);
        for (std::string line; std::getline(earlier, line);) r.known.insert(line);
        r.file.open(path, std::ios::app);
        LOGR("Pipeline list: %zu lines recorded so far", r.known.size());
        return r;
    }();
    return recorded;
}

VertexRecipe MakeVertexRecipe(const DrawnPipeline& d) {
    VertexRecipe r;
    if (d.shaders.prog) r.program = d.state.vs->hash;
    r.decode = d.vertices.decode;
    r.fixed = d.shaders.fk;
    r.regs = d.vertices.regs;
    r.pretransformed = d.vertices.pretransformed;
    r.quad = d.shaders.quad;
    r.sprite = d.shaders.sprite;
    r.variant = d.shaders.variant;
    return r;
}

PixelRecipe MakePixelRecipe(const DrawnPipeline& d) {
    PixelRecipe r;
    r.key = d.pixel;
    if (!d.pixel.programmable) return r;
    r.combiners = CombinerHash(d.pixel, d.state.rs[kRsPsTextureModes]);
    std::memset(reinterpret_cast<uint8_t*>(&r.key) + kCombinersAt, 0, kCombinerBytes);
    return r;
}

// the key's slope has the render scale in it
float ConsoleSlope(const DrawnPipeline& d) {
    TargetBase console = *d.depth;
    console.w = console.gw;
    PsoKey k{};
    KeyDepthStencil(d.state, d.vertices, &console, k);
    return k.zslope;
}

}  // namespace

uint64_t CombinerHash(const PixelKey& k, uint32_t tex_modes) {
    PixelKey title = k;
    title.tex_modes = tex_modes;
    return Hash(reinterpret_cast<const uint8_t*>(&title) + kCombinersAt, kCombinerBytes) | 1;
}

void RecordPipeline(const DrawnPipeline& d) {
    VertexRecipe vertex = MakeVertexRecipe(d);
    PixelRecipe pixel = MakePixelRecipe(d);
    PipelineRecipe draw{.key = d.key};
    draw.key.vs = Hash(&vertex, sizeof(vertex));
    draw.key.ps = Hash(&pixel, sizeof(pixel));
    const TargetBase& target = d.colour ? *d.colour : *d.depth;
    if (target.gw == d.screen.w && target.gh == d.screen.h) draw.key.samples = 0;
    if (d.depth && d.key.zslope != 0) {
        draw.key.zslope = ConsoleSlope(d);
        draw.slope_width = d.depth->gw;
    }

    RecordedLines& recorded = Recorded();
    std::string fresh;
    for (const std::string& line : {Line(kVertexLine, vertex), Line(kPixelLine, pixel), Line(kDrawLine, draw)}) {
        if (recorded.known.insert(line).second) fresh += line + "\n";
    }
    recorded.file << fresh << std::flush;
}

}  // namespace gpu
