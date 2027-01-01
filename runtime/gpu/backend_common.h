#pragma once
// What the Direct3D backends share: formats and sizes, guest state read into draw constants and pipeline keys,
// target bookkeeping, the perf diagnostic
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3dcommon.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <unordered_set>
#include <vector>

#include "core/diag.h"
#include "gpu/backend.h"
#include "gpu/pass_hlsl.h"
#include "gpu/shaders.h"
#include "gpu/target.h"
#include "gpu/texture.h"
#include "gpu/vertex.h"

namespace gpu {

constexpr DXGI_FORMAT kBgra = DXGI_FORMAT_B8G8R8A8_UNORM;

// perf diagnostic: where a frame's time goes, logged once a second with diag::Perf
using PerfClock = std::chrono::steady_clock;
double PerfMs(PerfClock::time_point t);

struct Perf {
    // milliseconds
    double draw = 0;
    double assemble = 0;
    double bind = 0;
    double sig = 0;
    double texup = 0;
    double compile = 0;
    double clear = 0;
    double copy = 0;
    double present = 0;
    double wait = 0;
    double swap = 0;
    double sync = 0;
    // counts and bytes
    uint64_t draws = 0;
    uint64_t verts = 0;
    uint64_t upload = 0;
    uint64_t overflow = 0;
    uint64_t sigs = 0;
    uint64_t sig_bytes = 0;
    uint64_t texups = 0;
    uint64_t texup_bytes = 0;
    uint64_t newtex = 0;
    uint64_t targets = 0;
    uint64_t rtups = 0;
    uint64_t shrinks = 0;
    uint64_t syncs = 0;
    uint64_t psos = 0;
    uint64_t shaders = 0;
    uint64_t raw = 0;
    uint64_t lates = 0;
};

extern Perf g_perf;
struct PerfScope {
    double& acc;
    bool on = diag::Perf();
    PerfClock::time_point t = on ? PerfClock::now() : PerfClock::time_point{};
    ~PerfScope() {
        if (on) acc += PerfMs(t);
    }
};

// Depth is reversed in a 32 bit float buffer: 1 at the near clip, 0 at the far one, where a float keeps its finest
// steps; a 24 bit buffer storing z / w lost the steps that told distant surfaces apart
constexpr DXGI_FORMAT kDepthTypeless = DXGI_FORMAT_R32G8X24_TYPELESS;
constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
constexpr DXGI_FORMAT kDepthRead = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
constexpr float kDepthFar = 0;

// Windows HDR: an HDR10 swap chain shows SDR as Windows does; SDR white in nits when Windows can't tell
constexpr DXGI_FORMAT kHdr10Format = DXGI_FORMAT_R10G10B10A2_UNORM;
constexpr float kDefaultPaperNits = 200.0f;

// D3DBLEND, the console uses GL values
constexpr uint32_t kBlendDestColor = 0x306;  // D3DBLEND_DESTCOLOR

struct PsoKey {
    uint64_t vs;
    uint64_t ps;
    uint32_t regs;
    uint32_t topo;
    uint32_t has_rt;
    uint32_t has_ds;
    uint32_t elements[16];  // per register: DXGI format, buffer << 8, offset << 16
    uint32_t blend;
    uint32_t src;
    uint32_t dst;
    uint32_t op;
    uint32_t wmask;
    uint32_t zen;
    uint32_t zwrite;
    uint32_t zfunc;
    uint32_t sten;
    uint32_t sfunc;
    uint32_t smask;
    uint32_t swmask;
    uint32_t sfail;
    uint32_t szfail;
    uint32_t spass;
    uint32_t cull;
    uint32_t ccw;
    uint32_t fill;
    int32_t zbias;
    float zslope;
    uint32_t rtfmt;
    uint32_t sprite;   // DrawShaders::sprite
    uint32_t samples;  // of the bound targets
    uint32_t unclipped;  // no clipping at the near and far planes, set by RenderHooks::Pipeline
};

// Blit's settings past the source and its rectangle
struct BlitOptions {
    bool gamma = false;       // through the gamma lookup
    bool alpha = false;       // the source's alpha, else 1
    uint32_t taps = 1;        // n x n box filter per pixel
    float mul = 1;            // colour scale
    DXGI_FORMAT rtv = kBgra;  // the target's format
    bool over = false;        // premultiplied over the target, which keeps its alpha
    const float* colour = nullptr;  // FrameColour's rows, then through BlitColourHlsl
};

// the last targets EnsureTarget and FindTarget marked used, so target_used_ is written once a frame each
struct UsedTarget {
    uint32_t data = 0;
    uint64_t frame = UINT64_MAX;
};

// the target LatchTargetWrite last looked at, and DirtyMarks then
struct WriteLatch {
    const TargetBase* target = nullptr;
    uint64_t marks = 0;
};

// a draw's shaders: what they are made from, their cache keys, the hashes Compile returned and the compiled blobs
struct DrawShaders {
    bool prog = false;  // a vertex program, else the fixed function pipeline
    bool quad = false;
    bool fixed_transform = false;  // fixed function on untransformed vertices: the shader reads matrices and lights
    bool sprite = false;           // a program's points drawn as point sprites (SpriteHlsl)
    FixedKey fk;
    uint32_t variant = 0;  // ShaderHooks::VertexVariant
    uint64_t vkey = 0;
    uint64_t vh = 0;
    uint64_t pkey = 0;
    uint64_t ph = 0;
};

// the render target's console size in pixels, or the depth buffer's without one
struct GuestExtent {
    uint32_t w;
    uint32_t h;
};

// what the constants and the pixel shader read of a draw's four texture stages
struct StageInfo {
    TexInfo info[4];
    bool rt[4] = {};            // stage samples a render target
    float k[4] = {1, 1, 1, 1};  // Extension::Sample's k
    float wide[4] = {};         // kTexWide: host texels per console texel of the target, 0 otherwise
    float wide_box[4] = {};     // kTexWide: console texels across the box each tap averages
};

// a smaller depth surface's console size, above the address bits
constexpr int kKeyWidthShift = 34;
constexpr int kKeyHeightShift = 48;

constexpr uint32_t kFillWireframe = 0x1B01;  // D3DFILL_WIREFRAME

constexpr float kUpscaledMin = 1.01f;  // host texels per console texel past rounding: the target is upscaled

// a P8 texture's palette: its colours, their address (part of the texture's key) and their hash, all 0 without one
struct StagePalette {
    const uint32_t* colours = nullptr;
    uint32_t va = 0;
    uint64_t hash = 0;
};

// D3DTEXF: 1 point, 2 linear, 3 anisotropic
constexpr uint32_t kTexfLinear = 2;
constexpr uint32_t kTexfAnisotropic = 3;
// D3DTADDRESS values the samplers test
constexpr uint32_t kTaddressWrap = 1;
constexpr uint32_t kTaddressClamp = 3;

constexpr uint32_t kQuadVertices = 6;  // a quad drawn as two triangles
constexpr uint32_t kQuadCorners = 4;

constexpr uint64_t kPixelKeySalt = 0x9E3779B97F4A7C15ull;

struct GuestRect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};

struct GuestPoint {
    int32_t x;
    int32_t y;
};

// a drawn copy's rect in guest pixels: the source corners and where it lands
struct DrawnRect {
    float x0 = 0;
    float y0 = 0;
    float x1 = 0;
    float y1 = 0;
    float dx = 0;
    float dy = 0;
};

// a drawn copy's taps round down a ratio a hair over a whole number
constexpr float kTapsSlack = 1e-3f;

// ramp_ holds the red, green and blue ramps, 256 entries each
constexpr int kRampRed = 0;
constexpr int kRampGreen = 256;
constexpr int kRampBlue = 512;

// diagnostics
bool CaptureOn();  // F3 captures only with diag::CaptureDir set
void LogPerf();    // once a second with diag::Perf

// guest values
float Bits(uint32_t v);
void Color(uint32_t argb, float* o);
// D3DCMP_NEVER 0x200 to D3DCMP_ALWAYS 0x207 as Direct3D 11 and 12 number them, from 1
uint32_t CmpFunc(uint32_t v);
DXGI_FORMAT HostFormat(Host h);
uint8_t ShadowDepthKind(uint32_t format);
uint32_t GuestPitch(uint32_t width);
uint32_t SimpleState(const State& s, uint32_t method);
TexKind TextureKind(const TextureDesc& d);
void ReadStagePalette(const State& s, int stage, const TextureDesc& d, StagePalette& palette);
uint64_t HashTexture(const TextureDesc& d);  // of every byte in guest memory
// for the capture: guest memory no longer holds the bytes uploaded, the change check missed a write.
// textures: a renderer's, by data address with the palette's above
template <class Textures>
bool StaleTexture(const Textures& textures, const State& s, int stage, const TextureDesc& d) {
    StagePalette palette;
    ReadStagePalette(s, stage, d, palette);
    auto it = textures.find(uint64_t(palette.va | d.sign) << 32 | d.data);
    return it != textures.end() && it->second.whole && HashTexture(d) != it->second.whole;
}

// targets
uint64_t MemSig(uint32_t data, uint32_t total);
bool Changed(const TargetBase& t);
bool LatchCpuWrite(TargetBase& t);
// LatchCpuWrite for the target a draw binds: skipped while it is the same one with no lock since
bool LatchTargetWrite(WriteLatch& latch, TargetBase& t);
std::vector<uint8_t> LatchCpuChanges(TargetBase& t);
uint64_t TargetMapKey(uint32_t data, bool depth);
// the depth target whose words a 32 bit colour texture over its memory reads, the last written there; null for none.
// targets: a renderer's, whose keys may carry sizes and the hooks' bits
template <class Targets>
auto* FindDepthWords(Targets& targets, const TextureDesc& d, const FormatInfo& fi) {
    typename Targets::mapped_type* z = nullptr;
    if (fi.depth || fi.swizzled || fi.bits != 32 || d.cube || d.depth != 1) return z;
    for (auto& [key, t] : targets) {
        if (!t.depth || t.data != d.data || !t.written || (z && z->written > t.written)) continue;
        // locked since: titles load pictures over a depth buffer they have done with
        if (DirtyEpoch(t.data) <= t.epoch) z = &t;
    }
    return z;
}
// a texture's levels drawn one by one as surfaces, each a target of its own, level 0 first
constexpr uint32_t kDrawnLevelsMax = 16;
template <class Target>
struct DrawnLevels {
    Target* level[kDrawnLevelsMax] = {};
    uint32_t count = 0;
    uint64_t newest = 0;  // the last write of any
};
// those of d, whose level 0 is t; only that one when level 1 was never drawn
template <class Targets, class Target>
DrawnLevels<Target> FindDrawnLevels(Targets& targets, const TextureDesc& d, Target& t) {
    DrawnLevels<Target> out{.level = {&t}, .count = 1, .newest = t.written};
    // the host texture has no level past its last halving
    while (out.count < std::min(d.levels, kDrawnLevelsMax) && std::max(t.w, t.h) >> out.count) {
        auto it = targets.find(TargetMapKey(d.data + LevelOffset(d, out.count), false));
        if (it == targets.end() || it->second.fmt != t.fmt) break;
        out.newest = std::max(out.newest, it->second.written);
        out.level[out.count++] = &it->second;
    }
    return out;
}
RECT ScaledRect(const TargetBase& t, int x0, int y0, int x1, int y1);
RECT ViewportScissorRect(const State& s, uint32_t gw, float w, float h);

// shaders and pipeline keys
DrawShaders ClassifyShaders(const State& s, const Assembled& a, uint32_t count);
bool QuadsOneByOne(const State& s, uint32_t prim, uint32_t count);
void EnsureProgramHash(const State& s);
uint64_t VertexKey(const State& s, const Assembled& a, const DrawShaders& sh);
std::string VertexHlsl(const State& s, const Assembled& a, const DrawShaders& sh);
// VertexHlsl as the renderers compile it: with reversed depth, and a quad's edges
std::string VertexSource(const State& s, const Assembled& a, const DrawShaders& sh);
std::string SpriteHlsl();
void KeyBlend(const State& s, PsoKey& k);
// an unblended draw with no pixel shader or depth test
bool PlainCopy(const State& s);
// after a draw that writes depth: which path laid it, for the EQUAL passes over it
void LatchDepthPath(TargetBase& ds, bool program, const Assembled& a);
void KeyDepthStencil(const State& s, const Assembled& a, const TargetBase* ds, PsoKey& k);
void KeyRasterizer(const State& s, const Assembled& a, PsoKey& k);
// a draw's key for drawing it again into a target of format fmt alone, untested and unblended
PsoKey RedrawKey(PsoKey k, DXGI_FORMAT fmt);
bool UnitTexcoords(const Assembled& a);
void FillQuadConstants(const Assembled& a, DrawConstants& c);
bool AnyStageWraps(const State& s);
D3D_PRIMITIVE_TOPOLOGY PrimitiveTopology(const Assembled& a);
bool SpriteOnStage3(const State& s, uint32_t prim);
State SpriteStageZero(const State& s);

// console texels across the box each tap on target t averages in a pass into rt, 0 for a plain tap
float TapBox(const State& s, int stage, const TargetBase& t, const TargetBase& rt, uint32_t guest_w);

// draw constants
void FillSurfaceConstants(const State& s, GuestExtent size, DrawConstants& c);
void FillFogConstants(const State& s, bool vertex_program, DrawConstants& c);
void FillCombinerConstants(const State& s, DrawConstants& c);
void FillDepthConstants(const State& s, const DrawShaders& sh, const PsoKey& k, DrawConstants& c);
// target_scale: host pixels per console pixel of the bound target
float RenderTargetShift(const State& s, const DrawShaders& sh, float target_scale);
// host pixels a draw into the target moves right and down
float PixelOffset(const TargetBase& target, uint32_t guest_w, uint32_t guest_h);
// rt_shift: RenderTargetShift, for the stages that read a target
void FillTextureConstants(const State& s, const StageInfo& stages, float rt_shift, DrawConstants& c);
void FillTransformConstants(const State& s, GuestExtent size, DrawConstants& c);
void FillLightConstants(const State& s, const FixedKey& fk, DrawConstants& c);

// CopyRects' guest lists
GuestRect ReadGuestRect(uint32_t rects, uint32_t i);
GuestPoint ReadGuestPoint(uint32_t points, uint32_t i);
DrawnRect ReadDrawnRect(uint32_t src_rects, uint32_t dst_points, uint32_t i);
UINT ScaleUnsigned(int32_t v, float sc);

// a captured draw: its line in frame.txt and its occlusion query
struct CountedLine {
    uint32_t line;
    uint32_t query;
};

// one F3 frame capture: every draw in a text file, each target as the frame leaves it, the textures it read
struct CaptureLog {
    FILE* file = nullptr;
    std::filesystem::path dir;
    uint32_t i = 0;   // the next line's number
    uint32_t rt = 0;  // surface data of the target the frame is drawing to
    std::unordered_set<uint32_t> seen;     // textures saved
    std::unordered_set<uint32_t> levels;   // textures whose lower levels were saved
    std::unordered_set<uint64_t> shaders;  // shaders written
    std::vector<CountedLine> counted;
};
// a draw as its capture line has it: ds the depth surface bound, 0 without
struct DrawCall {
    uint32_t prim;
    uint32_t count;
    uint32_t ds;
};
void StartCapture(CaptureLog& cap);
// the draw's state, without its newline: the backend adds its textures, EndDrawLine ends it
void WriteDrawLine(CaptureLog& cap, const State& s, const DrawCall& d, const PsoKey& k, const DrawConstants& c);
void EndDrawLine(CaptureLog& cap, const State& s, const Assembled& a, uint32_t count, const DrawConstants& c);
void CaptureShaders(CaptureLog& cap, const State& s, const Assembled& a, const DrawShaders& sh, const PixelKey& pk);
// BGRA rows w x h as name.bmp
void WriteBmp(const CaptureLog& cap, const char* name, const std::vector<uint8_t>& px, uint32_t w, uint32_t h);

// the output showing monitor mon, false when no adapter has it; Windows' SDR brightness there in nits
bool FindOutput(IDXGIFactory4* factory, HMONITOR mon, DXGI_OUTPUT_DESC1& desc);
float SdrWhiteNits(HMONITOR mon);

// HDR10 output: a display with Windows HDR on, its peak and SDR white in nits
struct HdrDisplay {
    bool on = false;
    float peak = 1000;
    float paper = kDefaultPaperNits;
};
// the window's display, looked up again when the window moves to another or Windows switches HDR; render thread
class HdrWatch {
public:
    const HdrDisplay& Update();

private:
    Microsoft::WRL::ComPtr<IDXGIFactory4> factory_;  // one made before Windows HDR was switched no longer tells
    HMONITOR mon_ = nullptr;
    HdrDisplay display_;
};
bool HdrOn();  // any thread: what the last look up found
// GameInfo::frame_colour or the colour blind setting as three float4 rows, w 1; false leaves rows as they were
bool FrameColour(float rows[12]);

}  // namespace gpu
