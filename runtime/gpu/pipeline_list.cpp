#include "gpu/pipeline_list.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <sstream>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "app/app.h"
#include "core/log.h"
#include "gpu/spirv.h"

extern const char kPipelineList[];  // config\pipelines.txt, written by CMake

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

// Line's recipe back; words past its end are 0
template <class T>
T ReadRecipe(const std::string& line) {
    uint32_t words[sizeof(T) / 4] = {};
    const char* p = line.c_str() + std::strlen(kVertexLine);
    for (uint32_t& word : words) {
        char* end;
        word = std::strtoul(p, &end, 16);
        p = end;
    }
    T recipe;
    std::memcpy(&recipe, words, sizeof(T));
    return recipe;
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

uint32_t WordAt(const std::vector<uint8_t>& data, size_t at) {
    uint32_t word;
    std::memcpy(&word, &data[at], sizeof(word));
    return word;
}

// the xbe's vertex programs among wanted, by VertexShader::hash
std::unordered_map<uint64_t, std::vector<uint32_t>> FindPrograms(const std::vector<uint8_t>& xbe,
                                                                 const std::unordered_set<uint64_t>& wanted) {
    constexpr uint32_t kVertexProgram = 0x2078;  // the header's low half, the instruction count is above it
    constexpr uint32_t kMaxInstructions = 136;
    std::unordered_map<uint64_t, std::vector<uint32_t>> found;
    for (size_t at = 0; at + 4 <= xbe.size(); at += 4) {
        uint32_t header = WordAt(xbe, at);
        uint32_t count = header >> 16;
        if ((header & 0xFFFF) != kVertexProgram || !count || count > kMaxInstructions) continue;
        size_t bytes = size_t(count) * 16;
        if (bytes > xbe.size() - at - 4) continue;
        uint64_t hash = Hash(&xbe[at + 4], bytes) | 1;
        if (!wanted.contains(hash)) continue;
        std::vector<uint32_t>& program = found[hash];
        program.resize(bytes / 4);
        std::memcpy(program.data(), &xbe[at + 4], bytes);
    }
    return found;
}

// D3DPIXELSHADERDEF, in words
constexpr size_t kDefWords = 60;
constexpr size_t kDefAlphaInputs = 0;
constexpr size_t kDefFinalAbcd = 8;
constexpr size_t kDefFinalEfg = 9;
constexpr size_t kDefAlphaOutputs = 26;
constexpr size_t kDefRgbInputs = 34;
constexpr size_t kDefCompareMode = 42;
constexpr size_t kDefRgbOutputs = 45;
constexpr size_t kDefCombinerCount = 53;
constexpr size_t kDefTextureModes = 54;
constexpr size_t kDefDotMapping = 55;
constexpr size_t kDefInputTexture = 56;

// as MakePixelKey reads them from the registers, the texture modes as they are
PixelKey ReadCombiners(const uint32_t* def) {
    PixelKey k;
    k.count = def[kDefCombinerCount];
    for (uint32_t i = 0; i < std::min<uint32_t>(k.count & 0xFF, 8); i++) {
        k.a_in[i] = def[kDefAlphaInputs + i];
        k.a_out[i] = def[kDefAlphaOutputs + i];
        k.rgb_in[i] = def[kDefRgbInputs + i];
        k.rgb_out[i] = def[kDefRgbOutputs + i];
    }
    k.final_abcd = def[kDefFinalAbcd];
    k.final_efg = def[kDefFinalEfg];
    k.tex_modes = def[kDefTextureModes];
    k.dot_mapping = def[kDefDotMapping];
    k.input_texture = def[kDefInputTexture];
    k.compare_mode = def[kDefCompareMode];
    return k;
}

// the xbe's pixel shaders among wanted, by CombinerHash. A definition has no header, so each word may start one
std::unordered_map<uint64_t, PixelKey> FindCombiners(const std::vector<uint8_t>& xbe,
                                                     const std::unordered_set<uint64_t>& wanted) {
    constexpr uint32_t kCountFlags = 0x11100;  // PS_COMBINERCOUNT's, above 1 to 8 stages
    constexpr uint32_t kTextureModeBits = 20;
    std::unordered_map<uint64_t, PixelKey> found;
    for (size_t at = 0; at + kDefWords * 4 <= xbe.size(); at += 4) {
        uint32_t stages = WordAt(xbe, at + kDefCombinerCount * 4) & ~kCountFlags;
        if (!stages || stages > 8 || WordAt(xbe, at + kDefTextureModes * 4) >> kTextureModeBits) continue;
        uint32_t def[kDefWords];
        std::memcpy(def, &xbe[at], sizeof(def));
        PixelKey k = ReadCombiners(def);
        uint64_t hash = CombinerHash(k, k.tex_modes);
        if (wanted.contains(hash)) found.emplace(hash, k);
    }
    return found;
}

ListedRecipes ReadRecipes(const char* text) {
    ListedRecipes r;
    std::istringstream lines(text);
    for (std::string line; std::getline(lines, line);) {
        if (line.starts_with(kVertexLine)) {
            VertexRecipe v = ReadRecipe<VertexRecipe>(line);
            r.vertex.emplace(Hash(&v, sizeof(v)), v);
        } else if (line.starts_with(kPixelLine)) {
            PixelRecipe p = ReadRecipe<PixelRecipe>(line);
            r.pixel.emplace(Hash(&p, sizeof(p)), p);
        } else if (line.starts_with(kDrawLine)) {
            r.draws.push_back(ReadRecipe<PipelineRecipe>(line));
        }
    }
    return r;
}

std::string RecipeSource(const VertexRecipe& r, const std::vector<uint32_t>* program) {
    State s;
    if (program) {
        s.vs_handle = 1;
        s.vs = std::make_shared<VertexShader>();
        s.vs->program = *program;
    }
    Assembled a;
    a.regs = uint16_t(r.regs);
    a.decode = r.decode;
    a.pretransformed = r.pretransformed != 0;
    DrawShaders sh;
    sh.prog = program != nullptr;
    sh.quad = r.quad != 0;
    sh.sprite = r.sprite != 0;
    sh.fk = r.fixed;
    sh.variant = r.variant;
    return VertexSource(s, a, sh);
}

std::string RecipeSource(const PixelRecipe& r, const PixelKey* combiners) {
    PixelKey k = r.key;
    if (combiners) {
        std::memcpy(reinterpret_cast<uint8_t*>(&k) + kCombinersAt,
                    reinterpret_cast<const uint8_t*>(combiners) + kCombinersAt, kCombinerBytes);
        SetTextureModes(k, combiners->tex_modes);
    }
    return PixelHlsl(k);
}

const char* VertexProfile(bool vulkan) { return vulkan ? "vs_6_0" : "vs_5_0"; }
const char* PixelProfile(bool vulkan) { return vulkan ? "ps_6_0" : "ps_5_0"; }

// moves the waiting draws that have both their shaders to pipelines
void UpdatePipelines(PipelineList& list) {
    std::erase_if(list.waiting.draws, [&](const PipelineRecipe& r) {
        auto vs = list.sources.find(r.key.vs);
        auto ps = list.sources.find(r.key.ps);
        if (vs == list.sources.end() || ps == list.sources.end()) return false;
        PipelineRecipe& ready = list.pipelines.emplace_back(r);
        ready.key.vs = vs->second;
        ready.key.ps = ps->second;
        return true;
    });
}

struct KeptLists {
    std::mutex lock;
    PipelineList lists[2];           // by PipelineList::vulkan; their builds stay as they were kept
    std::atomic<size_t> ready[2]{};  // how many pipelines each has
};

// never freed: build threads may still run when the process exits
KeptLists& Kept() {
    static KeptLists* k = new KeptLists;
    return *k;
}

// on a build thread
void BuildLate(bool vulkan, uint64_t recipe, std::string source, const char* profile) {
    KeptLists& kept = Kept();
    PipelineList& list = kept.lists[vulkan];
    uint64_t hash = list.builds->Register(std::move(source), "main", profile);
    if (!list.builds->Code(hash)) return;
    std::lock_guard lock(kept.lock);
    list.sources.emplace(recipe, hash);
    UpdatePipelines(list);
    kept.ready[vulkan] = list.pipelines.size();
}

// by PipelineList::vulkan, the renderer in use before the others
std::array<bool, 2> BuildOrder() {
    bool vulkan = app::Get().renderer == app::Renderer::Vulkan;
    return {vulkan, !vulkan};
}

// k: the title's combiners, as ReadCombiners has them
void BuildListed(const PixelKey& k) {
    KeptLists& kept = Kept();
    uint64_t id = CombinerHash(k, k.tex_modes);
    std::lock_guard lock(kept.lock);
    size_t built = 0;
    for (bool vulkan : BuildOrder()) {
        const char* profile = PixelProfile(vulkan);
        built += std::erase_if(kept.lists[vulkan].waiting.pixel, [&](const auto& entry) {
            const PixelRecipe& r = entry.second;
            if (r.combiners != id) return false;
            auto build = [=, recipe = entry.first] { BuildLate(vulkan, recipe, RecipeSource(r, &k), profile); };
            PostBuild(build, true);
            return true;
        });
    }
    if (built) LOGR("Pipeline list: %zu pixel shaders from one the game made", built);
}

}  // namespace

void BuildListed(const std::vector<uint32_t>& program) {
    KeptLists& kept = Kept();
    uint64_t id = Hash(program.data(), program.size() * 4) | 1;
    std::lock_guard lock(kept.lock);
    size_t built = 0;
    for (bool vulkan : BuildOrder()) {
        const char* profile = VertexProfile(vulkan);
        built += std::erase_if(kept.lists[vulkan].waiting.vertex, [&](const auto& entry) {
            const VertexRecipe& r = entry.second;
            if (r.program != id) return false;
            auto build = [=, recipe = entry.first] { BuildLate(vulkan, recipe, RecipeSource(r, &program), profile); };
            PostBuild(build, true);
            return true;
        });
    }
    if (built) LOGR("Pipeline list: %zu vertex shaders from one the game made", built);
}

void BuildListed(const PixelShader& shader) { BuildListed(ReadCombiners(shader.def)); }

PipelineList ReadPipelineList(bool vulkan, const std::vector<uint8_t>& xbe) {
    PipelineList list{.vulkan = vulkan};
    ListedRecipes& waiting = list.waiting;
    waiting = ReadRecipes(kPipelineList);
    size_t shaders = waiting.vertex.size() + waiting.pixel.size();
    size_t draws = waiting.draws.size();
    if (!draws) return list;
    g_reversed_depth = true;  // as every renderer sets it, the sources depend on it
    list.builds = vulkan ? std::make_unique<ShaderBuilds>(CompileSpirv) : std::make_unique<ShaderBuilds>();

    std::unordered_set<uint64_t> wanted;
    for (const auto& [hash, r] : waiting.vertex) wanted.insert(r.program);
    auto programs = FindPrograms(xbe, wanted);
    wanted.clear();
    for (const auto& [hash, r] : waiting.pixel) wanted.insert(r.combiners);
    auto combiners = FindCombiners(xbe, wanted);

    auto add = [&](uint64_t recipe, std::string source, const char* profile) {
        uint64_t hash = list.builds->Register(std::move(source), "main", profile);
        list.sources.emplace(recipe, hash);
        if (!list.builds->Ready(hash)) list.unbuilt.push_back(hash);
    };
    std::erase_if(waiting.vertex, [&](const auto& entry) {
        const VertexRecipe& r = entry.second;
        auto it = programs.find(r.program);
        if (r.program && it == programs.end()) return false;
        add(entry.first, RecipeSource(r, r.program ? &it->second : nullptr), VertexProfile(vulkan));
        return true;
    });
    std::erase_if(waiting.pixel, [&](const auto& entry) {
        const PixelRecipe& r = entry.second;
        auto it = combiners.find(r.combiners);
        if (r.combiners && it == combiners.end()) return false;
        add(entry.first, RecipeSource(r, r.combiners ? &it->second : nullptr), PixelProfile(vulkan));
        return true;
    });
    // two recipes can come to the same source
    std::sort(list.unbuilt.begin(), list.unbuilt.end());
    list.unbuilt.erase(std::unique(list.unbuilt.begin(), list.unbuilt.end()), list.unbuilt.end());
    UpdatePipelines(list);
    LOGR("Pipeline list for %s: %zu of %zu shaders found, %zu to build, %zu of %zu pipelines",
         vulkan ? "Vulkan" : "Direct3D", list.sources.size(), shaders, list.unbuilt.size(), list.pipelines.size(),
         draws);
    return list;
}

void KeepPipelines(PipelineList list) {
    KeptLists& kept = Kept();
    std::lock_guard lock(kept.lock);
    bool vulkan = list.vulkan;
    kept.lists[vulkan] = std::move(list);
    kept.ready[vulkan] = kept.lists[vulkan].pipelines.size();
}

std::vector<PipelineRecipe> TakePipelines(bool vulkan, size_t& taken) {
    KeptLists& kept = Kept();
    if (kept.ready[vulkan] == taken) return {};
    std::lock_guard lock(kept.lock);
    const std::vector<PipelineRecipe>& all = kept.lists[vulkan].pipelines;
    std::vector<PipelineRecipe> fresh(all.begin() + ptrdiff_t(taken), all.end());
    taken = all.size();
    return fresh;
}

PsoKey HostKey(const PipelineRecipe& r, float scale, uint32_t msaa) {
    PsoKey k = r.key;
    if (!k.samples) k.samples = msaa;
    if (!r.slope_width) return k;
    // the depth target's width as the renderers make it
    float console = float(r.slope_width);
    float width = float(std::max(1l, std::lround(console * scale)));
    k.zslope *= width / console;
    return k;
}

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

    // a shader no create call gave: a pushed program, combiners set as render states
    if (vertex.program) BuildListed(d.state.vs->program);
    if (pixel.combiners) {
        PixelKey title = d.pixel;
        title.tex_modes = d.state.rs[kRsPsTextureModes];
        BuildListed(title);
    }

    RecordedLines& recorded = Recorded();
    std::string fresh;
    for (const std::string& line : {Line(kVertexLine, vertex), Line(kPixelLine, pixel), Line(kDrawLine, draw)}) {
        if (recorded.known.insert(line).second) fresh += line + "\n";
    }
    recorded.file << fresh << std::flush;
}

}  // namespace gpu
