#include "gpu/backend_common.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <unordered_map>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "gpu/capture.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

namespace gpu {

namespace {

constexpr float kSdrWhiteUnit = 0.08f;  // Windows' SDR white level: 1000 is 80 nits
constexpr float kMaxPeakNits = 4000;     // brighter is a display without calibration reporting PQ's 10000
std::atomic<bool> g_hdr_on{false};

constexpr uint32_t kFmtD16 = 0x2C;     // D3DFMT_D16
constexpr uint32_t kFmtLinD16 = 0x30;  // D3DFMT_LIN_D16

// MemSig hashes a surface up to kSigWholeMax bytes whole, a bigger one as evenly spaced samples
constexpr uint32_t kSigWholeMax = 65536;
constexpr uint32_t kSigSamples = 64;
constexpr uint32_t kSigSampleBytes = 64;

constexpr uint32_t kCullCw = 0x900;          // D3DCULL_CW

// vertex shader cache key salts
constexpr uint64_t kDeclarationSalt = 0x10000;    // fixed function seed, above the 16 bit register mask
constexpr uint64_t kPretransformedSalt = 0x5A5A;  // screen space fixed function vertices, apart from untransformed
constexpr uint64_t kQuadSalt = 0xC3C30000;        // the QuadHlsl variant, apart from the plain shader
constexpr uint64_t kSpriteSalt = 0x3C3C0000;      // the SpriteSizeHlsl variant

// a point sprite's program hands its point size to SpriteHlsl in tc3, whose coordinates the sprite makes
std::string SpriteSizeHlsl(std::string s) {
    const char* tc3 = "    o.tc3 = oT3;\n";
    size_t at = s.find(tc3);
    if (at == std::string::npos) {
        LOGE("d3d12: a vertex shader no longer fits SpriteSizeHlsl");
        return s;
    }
    s.replace(at, std::strlen(tc3), "    o.tc3 = oPts;\n");
    return s;
}

constexpr uint32_t kZUseW = 2;  // D3DZB_USEW
// the console's D3DCMP_EQUAL, D3DCMP_LESSEQUAL and D3DCMP_ALWAYS
constexpr uint32_t kZEqual = 0x202;
constexpr uint32_t kZLessEqual = 0x203;
constexpr uint32_t kZAlways = 0x207;
constexpr float kEqualNudge = 1.0f / 1024;  // of a pixel's depth, over the two transforms' rounding
constexpr float kEqualSlope = 1.0f / 16;  // of a console pixel, the console's position grid

// An EQUAL pass that only tests, after a first pass another transform path drew: the depths never match bit for bit.
// Programs over programs do match, and EQUAL then skips the texels the first pass's alpha test cut out
bool LooseEqual(const State& s, const Assembled& a, const TargetBase& ds) {
    bool tests = s.rs[kRsZEnable] && SimpleState(s, kMZFunc) == kZEqual && !SimpleState(s, kMZWriteEnable);
    bool program = (s.vs_handle & 1) && s.vs && !s.vs->program.empty();
    if (program && ScreenPositions(s) && !ReadsViewportOffset(s.vs->program)) return false;  // see FixedKey::screen
    bool other_path = program ? !ds.program_depth && !ds.program_meshes.contains(a.mesh) : a.pretransformed;
    return tests && other_path;
}

bool OffsetsPolygons(const State& s, Topology topology) {
    return topology == Topology::Triangles && SimpleState(s, kMSolidOffsetEnable);
}

// polygon offset slopes are per console pixel, an upscaled target's pixels are smaller
float HostSlopeScale(const State& s, const TargetBase* ds) {
    return Bits(SimpleState(s, kMSlopeScale)) * (ds ? float(ds->w) / ds->gw : 1.0f);
}

// alpha test off: compare always, in CmpFunc() minus 1 terms like the enabled test
constexpr float kAlphaTestAlways = 7.0f;

// D3DRS_FOGTABLEMODE values
constexpr uint32_t kFogTableNone = 0;
constexpr float kFogTableLinear = 3.0f;

constexpr float kShrinkBox = 3.0f;  // keeps the console glow chain's width and brightness
constexpr float kBlurBox = 1.0f;    // a blur's taps are a console texel apart, their boxes meet

void FillTexelConstants(int i, const TextureDesc& d, const StageInfo& stages, DrawConstants& c) {
    c.texsize[i][0] = float(d.width);
    c.texsize[i][1] = float(d.height);
    if (!stages.rt[i]) return;
    float k = stages.k[i];
    if (stages.wide[i] > 0) {
        float box = stages.wide_box[i];
        float n = std::ceil(box * stages.wide[i] * 0.5f);
        c.spread[i][0] = box / (n * float(d.width) * k);
        c.spread[i][1] = box / (n * float(d.height) * k);
        c.spread[i][2] = n;
    }
}

void MatMul(const float* x, const float* y, float* o) {
    for (int r = 0; r < 4; r++) {
        for (int col = 0; col < 4; col++) {
            o[r * 4 + col] = x[r * 4] * y[col] + x[r * 4 + 1] * y[4 + col] + x[r * 4 + 2] * y[8 + col] +
                             x[r * 4 + 3] * y[12 + col];
        }
    }
}

// HLSL mul(row vector, matrix) with column major packing wants the transpose
void Transpose(const float* m, float* o) {
    for (int r = 0; r < 4; r++) {
        for (int col = 0; col < 4; col++) o[col * 4 + r] = m[r * 4 + col];
    }
}

void InverseTranspose3x3(const float* wv, float* n) {
    float det = wv[0] * (wv[5] * wv[10] - wv[6] * wv[9]) - wv[1] * (wv[4] * wv[10] - wv[6] * wv[8]) +
                wv[2] * (wv[4] * wv[9] - wv[5] * wv[8]);
    float id = det != 0 ? 1.0f / det : 0.0f;
    for (int r = 0; r < 3; r++) {
        for (int col = 0; col < 3; col++) {
            int r1 = (r + 1) % 3;
            int r2 = (r + 2) % 3;
            int c1 = (col + 1) % 3;
            int c2 = (col + 2) % 3;
            n[r * 4 + col] = (wv[r1 * 4 + c1] * wv[r2 * 4 + c2] - wv[r1 * 4 + c2] * wv[r2 * 4 + c1]) * id;
        }
    }
}

// D3DTRANSFORMSTATETYPE indices into s.transforms
constexpr size_t kTsView = 2;
constexpr size_t kTsProjection = 3;
constexpr size_t kTsTexture0 = 16;
constexpr size_t kTsWorld = 256;

// D3DLIGHT8 as floats: Type, Diffuse[4], Specular[4], Ambient[4], Position[3], Direction[3], Range, Falloff,
// Attenuation0 to 2, Theta, Phi
constexpr int kLightFloats = 26;
constexpr int kLightDiffuse = 1;
constexpr int kLightSpecular = 5;
constexpr int kLightAmbient = 9;
constexpr int kLightPosition = 13;
constexpr int kLightDirection = 16;
constexpr int kLightRange = 19;
constexpr int kLightFalloff = 20;
constexpr int kLightAttenuation0 = 21;
constexpr int kLightAttenuation1 = 22;
constexpr int kLightAttenuation2 = 23;
constexpr int kLightTheta = 24;
constexpr int kLightPhi = 25;

void LightToView(const std::array<uint32_t, kLightFloats>& l, const float* vm, float (&o)[7][4]) {
    float f[kLightFloats];
    std::memcpy(f, l.data(), sizeof(f));
    for (int j = 0; j < 4; j++) {
        o[0][j] = f[kLightDiffuse + j];
        o[1][j] = f[kLightSpecular + j];
        o[2][j] = f[kLightAmbient + j];
    }
    const float* pos = f + kLightPosition;
    const float* dir = f + kLightDirection;
    for (int j = 0; j < 3; j++) {
        o[3][j] = pos[0] * vm[j] + pos[1] * vm[4 + j] + pos[2] * vm[8 + j] + vm[12 + j];
        o[4][j] = dir[0] * vm[j] + dir[1] * vm[4 + j] + dir[2] * vm[8 + j];
    }
    o[3][3] = f[kLightRange];
    o[4][3] = f[kLightFalloff];
    o[5][0] = f[kLightAttenuation0];
    o[5][1] = f[kLightAttenuation1];
    o[5][2] = f[kLightAttenuation2];
    o[6][0] = std::cos(f[kLightTheta] * 0.5f);
    o[6][1] = std::cos(f[kLightPhi] * 0.5f);
}

// a w buffer's clip range in the units of a draw's clip w
struct WRange {
    float near_w;
    float far_w;
};

// the projection's near and far clip w as D3DDevice_SetTransform finds them
WRange ProjectionWRange(const float* m) {
    float m33 = m[10];
    float m34 = m[11];
    float m43 = m[14];
    float m44 = m[15];
    if (m33 == m34 || m33 == 0) return {0, 1};
    return {m44 - m43 / m33 * m34, (m44 - m43) / (m33 - m34) * m34 + m44};
}

// NV097_SET_CLIP_MIN and MAX in buffer units, sent by D3DDevice_SetDepthClipPlanes
constexpr uint32_t kMClipMin = 0x394;
constexpr uint32_t kMClipMax = 0x398;
constexpr float kFallbackNear = 1.0f / 65536;  // of the far w, when no range is known

// Fixed function clip w is the host's view depth over the projection's range; a program's is in buffer units up to
// zscale, its near end the projection's scaled as GetProjectionViewportMatrix scales clip w, so both kinds of draw
// meet at the same depth; without a projection range, the clip minimum the title sent
WRange DrawWRange(const State& s, bool program) {
    WRange r = ProjectionWRange(s.transforms[kTsProjection].data());
    if (program) {
        bool ranged = r.near_w > 0;
        r = {r.near_w / r.far_w * s.zscale, s.zscale};
        if (!ranged && SimpleState(s, kMClipMax)) r.near_w = Bits(SimpleState(s, kMClipMin));
    }
    if (r.near_w <= 0 || r.near_w >= r.far_w) r.near_w = r.far_w * kFallbackNear;
    return r;
}

constexpr uint32_t kPointList = 1;   // D3DPT_POINTLIST
constexpr uint32_t kTopDisable = 1;  // the XDK's D3DTOP_DISABLE
constexpr int kSpriteStage = 3;

// CopyRects' guest lists: src_rects RECTs, dst_points POINTs, all int32
constexpr uint32_t kGuestRectBytes = 16;
constexpr uint32_t kRectLeft = 0;
constexpr uint32_t kRectTop = 4;
constexpr uint32_t kRectRight = 8;
constexpr uint32_t kRectBottom = 12;
constexpr uint32_t kGuestPointBytes = 8;
constexpr uint32_t kPointX = 0;
constexpr uint32_t kPointY = 4;

}  // namespace

// Upscaled, plain taps skip the host texels between them and small lights come out as several copies
float TapBox(const State& s, int stage, const TargetBase& t, const TargetBase& rt, uint32_t guest_w) {
    if (t.gw > rt.gw || t.gh > rt.gh) return kShrinkBox;
    bool same_size = t.gw == rt.gw && t.gh == rt.gh;
    if (!same_size || t.gw >= guest_w) return 0;
    // a blur reads its source through several stages, a copy through one
    for (int i = 0; i < 4; i++) {
        if (i != stage && s.textures[size_t(i)] == s.textures[size_t(stage)]) return kBlurBox;
    }
    return 0;
}

double PerfMs(PerfClock::time_point t) {
    return std::chrono::duration<double, std::milli>(PerfClock::now() - t).count();
}

Perf g_perf;

// F3 always captures: under XBE_CAPTURE_DIR when set, captures beside the exe otherwise
bool CaptureOn() { return true; }

float Bits(uint32_t v) {
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

void Color(uint32_t argb, float* o) {
    o[0] = ((argb >> 16) & 255) / 255.0f;
    o[1] = ((argb >> 8) & 255) / 255.0f;
    o[2] = (argb & 255) / 255.0f;
    o[3] = (argb >> 24) / 255.0f;
}

DXGI_FORMAT HostFormat(Host h) {
    switch (h) {
        case Host::BC1: return DXGI_FORMAT_BC1_UNORM;
        case Host::BC2: return DXGI_FORMAT_BC2_UNORM;
        case Host::BC3: return DXGI_FORMAT_BC3_UNORM;
        case Host::R32F: return DXGI_FORMAT_R32_FLOAT;
        default: return DXGI_FORMAT_B8G8R8A8_UNORM;
    }
}

// TexInfo::shadow of a depth texture
uint8_t ShadowDepthKind(uint32_t format) { return format == kFmtD16 || format == kFmtLinD16 ? 2 : 1; }

// bytes per row of a 32 bit surface in guest memory, rounded to 64
uint32_t GuestPitch(uint32_t width) { return (width * 4 + 63) & ~63u; }

uint64_t MemSig(uint32_t data, uint32_t total) {
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(data));
    uint64_t sig = Hash(&total, sizeof(total));
    g_perf.sigs++;
    g_perf.sig_bytes += total <= kSigWholeMax ? total : kSigSamples * kSigSampleBytes;
    if (total <= kSigWholeMax) return Hash(p, total, sig);
    for (uint32_t i = 0; i < kSigSamples; i++) {
        const uint8_t* sample = p + uint64_t(total - kSigSampleBytes) * i / (kSigSamples - 1);
        sig = Hash(sample, kSigSampleBytes, sig);
    }
    return sig;
}

uint64_t HashTexture(const TextureDesc& d) { return Hash(kernel::HostPtr(d.data), TotalSize(d)); }

// MemSig samples a big surface and misses small writes (XFONT text): after a Sync every byte is compared
bool Changed(const TargetBase& t) {
    if (t.drawn || t.read.empty()) return false;
    uint32_t row = t.gw * 4;
    uint32_t pitch = GuestPitch(t.gw);
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(t.data));
    for (uint32_t y = 0; y < t.gh; y++) {
        if (std::memcmp(p + size_t(y) * pitch, &t.read[size_t(y) * row], row)) return true;
    }
    return false;
}

// a lock alone proves nothing, reads lock too: only changed bytes mean the CPU wrote it
bool LatchCpuWrite(TargetBase& t) {
    uint64_t e = DirtyEpoch(t.data);
    if (e <= t.epoch) return false;
    t.epoch = e;
    uint64_t sig = MemSig(t.data, t.bytes);
    if (sig == t.sig && !Changed(t)) return false;
    t.sig = sig;
    return true;
}

bool LatchTargetWrite(WriteLatch& latch, TargetBase& t) {
    uint64_t marks = DirtyMarks();
    if (latch.target == &t && latch.marks == marks) return false;
    latch = {&t, marks};
    return LatchCpuWrite(t);
}

// targets_ key of a surface's colour or depth target
uint64_t TargetMapKey(uint32_t data, bool depth) { return uint64_t(data) << 1 | (depth ? 1 : 0); }

// the pixels the CPU changed since the last Sync, opaque, the rest 0; t.read takes them
std::vector<uint8_t> LatchCpuChanges(TargetBase& t) {
    std::vector<uint8_t> px(t.read.size(), 0);
    uint32_t guest_pitch = GuestPitch(t.gw);
    const uint8_t* guest = static_cast<const uint8_t*>(kernel::HostPtr(t.data));
    for (uint32_t y = 0; y < t.gh; y++) {
        for (uint32_t x = 0; x < t.gw; x++) {
            const uint8_t* c = guest + size_t(y) * guest_pitch + x * 4;
            size_t i = (size_t(y) * t.gw + x) * 4;
            if (!std::memcmp(c, &t.read[i], 4)) continue;
            std::memcpy(&t.read[i], c, 4);
            std::memcpy(&px[i], c, 3);
            px[i + 3] = 255;
        }
    }
    return px;
}

// A point sprite is a square of the program's point size in console pixels (oPts, which SpriteSizeHlsl passes in
// tc3.x) with the sprite's coordinates across it, 0 to 1 from the top left, as the console makes them for stage 3.
std::string SpriteHlsl() {
    std::string s = PointHlsl();
    s.erase(s.find("[maxvertexcount"));
    return s + R"([maxvertexcount(4)]
void main(point VOut v[1], inout TriangleStream<VOut> strip) {
    float2 half_size = v[0].tc3.x * v[0].pos.w / surf.xy;  // in clip units, the target spans 2 across surf.xy pixels
    for (int i = 0; i < 4; i++) {
        VOut o = v[0];
        float2 corner = float2(i & 1, i >> 1);
        o.pos.x += (corner.x * 2 - 1) * half_size.x;
        o.pos.y -= (corner.y * 2 - 1) * half_size.y;
        o.tc0 = float4(corner, 0, 1);  // stage 3 drawn as stage 0 (SpriteStageZero)
        o.tc3 = o.tc0;
        strip.Append(o);
    }
}
)";
}

TexKind TextureKind(const TextureDesc& d) {
    if (d.cube) return kTexCube;
    if (d.depth > 1) return kTex3D;
    return kTex2D;
}

// a palette as last read, the colours past its size 0, and their hash
struct PaletteCopy {
    uint32_t colours[256] = {};
    size_t bytes = 0;
    uint64_t hash = 0;
};

// a P8 texture is decoded with the stage's palette: 256 colours, fewer by the size code in the top two bits
void ReadStagePalette(const State& s, int stage, const TextureDesc& d, StagePalette& palette) {
    constexpr uint32_t kFmtP8 = 0x0B;          // D3DFMT_P8
    constexpr uint32_t kPaletteCommon = 0;     // D3DPalette: Common, its top two bits the size code
    constexpr uint32_t kPaletteData = 4;       // D3DPalette: Data, physical address of the colours
    constexpr uint32_t kPaletteSizeShift = 30;
    if (d.format != kFmtP8 || !s.palettes[size_t(stage)]) return;
    uint32_t header = s.palettes[size_t(stage)];
    palette.va = mem::VirtualFromPhysical(kernel::R32(header + kPaletteData));
    uint32_t size_code = kernel::R32(header + kPaletteCommon) >> kPaletteSizeShift;
    // compared every draw, hashed only when the colours changed
    static std::unordered_map<uint32_t, PaletteCopy> copies;
    PaletteCopy& copy = copies[palette.va];
    size_t bytes = (std::size(copy.colours) >> size_code) * sizeof(uint32_t);
    const void* now = kernel::HostPtr(palette.va);
    if (copy.bytes != bytes || std::memcmp(copy.colours, now, bytes)) {
        std::memset(copy.colours, 0, sizeof(copy.colours));
        std::memcpy(copy.colours, now, bytes);
        copy.bytes = bytes;
        copy.hash = Hash(copy.colours, sizeof(copy.colours));
    }
    palette.colours = copy.colours;
    palette.hash = copy.hash;
}

uint32_t SimpleState(const State& s, uint32_t method) {
    return s.simple[method >> 2];
}

// no depth test can reject its pixels
static bool Untested(const State& s) {
    return !s.rs[kRsZEnable] || SimpleState(s, kMZFunc) == kZAlways;
}

// a menu cut into pieces, a few quads in one draw: QuadHlsl keeps lines out of the seams, one quad at a time
bool QuadsOneByOne(const State& s, uint32_t prim, uint32_t count) {
    constexpr uint32_t kQuadList = 8;
    constexpr uint32_t kMostVertices = 32;  // longer lists are text, its letters don't touch
    return prim == kQuadList && count > kQuadVertices && count <= kMostVertices && s.textures[0] && Untested(s);
}

DrawShaders ClassifyShaders(const State& s, const Assembled& a, uint32_t count) {
    DrawShaders sh;
    // a shader made from a declaration alone (no program) is the fixed function pipeline on those inputs
    sh.prog = (s.vs_handle & 1) && s.vs && !s.vs->program.empty();
    // up to a quad no depth test can reject: it may be a pass over the whole target, see QuadHlsl; points never are
    bool points = a.topology == Topology::Points;
    sh.quad = count <= kQuadVertices && Untested(s) && !points;
    sh.fixed_transform = !sh.prog && !a.pretransformed;
    sh.sprite = points && sh.prog && s.rs[kRsPointSpriteEnable];
    if (!sh.prog) sh.fk = MakeFixedKey(s);
    if (g_shader_hooks) sh.variant = g_shader_hooks->VertexVariant(s);
    return sh;
}

// the program's hash is cached in the guest shader object
void EnsureProgramHash(const State& s) {
    if (!s.vs->hash) s.vs->hash = Hash(s.vs->program.data(), s.vs->program.size() * 4) | 1;
}

uint64_t VertexKey(const State& s, const Assembled& a, const DrawShaders& sh) {
    uint64_t seed = sh.prog ? s.vs->hash ^ a.regs : Hash(&s.vs_handle, 4, a.regs | kDeclarationSalt);
    uint64_t vkey = Hash(&a.decode, 8, seed);
    if (!sh.prog && a.pretransformed) vkey ^= kPretransformedSalt;
    if (sh.quad) vkey ^= kQuadSalt;
    if (sh.sprite) vkey ^= kSpriteSalt;
    if (!sh.prog) vkey = Hash(&sh.fk, sizeof(sh.fk), vkey);
    if (sh.variant) vkey = Hash(&sh.variant, sizeof(sh.variant), vkey);
    return vkey;
}

namespace {

std::string ConsoleVertexHlsl(const State& s, const Assembled& a, const DrawShaders& sh) {
    if (sh.prog) {
        std::string src = VertexProgramHlsl(s.vs->program, a.regs, a.decode);
        // without c-37 the positions are the console's own, half a pixel right and down of every other draw here
        if (!ReadsViewportOffset(s.vs->program)) src = UnoffsetHlsl(std::move(src));
        return sh.sprite ? SpriteSizeHlsl(std::move(src)) : src;
    }
    return FixedVertexHlsl(a.regs, a.pretransformed, a.decode, sh.fk);
}

}  // namespace

std::string VertexHlsl(const State& s, const Assembled& a, const DrawShaders& sh) {
    std::string src = ConsoleVertexHlsl(s, a, sh);
    return sh.variant ? g_shader_hooks->Vertex(std::move(src), sh.variant) : src;
}

std::string VertexSource(const State& s, const Assembled& a, const DrawShaders& sh) {
    std::string src = ReversedDepthHlsl(VertexHlsl(s, a, sh));
    return sh.quad ? QuadHlsl(std::move(src)) : src;
}

void KeyBlend(const State& s, PsoKey& k) {
    k.blend = SimpleState(s, kMBlendEnable) != 0;
    if (k.blend) {
        k.src = SimpleState(s, kMSrcBlend);
        k.dst = SimpleState(s, kMDestBlend);
        k.op = SimpleState(s, kMBlendOp);
    }
    uint32_t cw = SimpleState(s, kMColorWriteEnable);
    // console ARGB bytes to Direct3D RGBA bits
    k.wmask = ((cw >> 16) & 1) | ((cw >> 8) & 1) << 1 | (cw & 1) << 2 | ((cw >> 24) & 1) << 3;
}

bool PlainCopy(const State& s) {
    bool tests_depth = s.zs.header && s.rs[kRsZEnable];
    return !s.ps && !SimpleState(s, kMBlendEnable) && !tests_depth;
}

void LatchDepthPath(TargetBase& ds, bool program, const Assembled& a) {
    if (program) {
        ds.program_meshes.insert(a.mesh);
    } else {
        ds.program_depth = false;
        ds.program_meshes.erase(a.mesh);
    }
}

void KeyDepthStencil(const State& s, const Assembled& a, const TargetBase* ds, PsoKey& k) {
    k.zen = s.rs[kRsZEnable] != 0;
    if (k.zen) {
        k.zwrite = SimpleState(s, kMZWriteEnable) != 0;
        k.zfunc = SimpleState(s, kMZFunc);
    }
    k.sten = s.rs[kRsStencilEnable] != 0;
    if (k.sten) {
        k.sfunc = SimpleState(s, kMStencilFunc);
        k.smask = SimpleState(s, kMStencilMask) & 0xFF;
        k.swmask = SimpleState(s, kMStencilWriteMask) & 0xFF;
        k.sfail = s.rs[kRsStencilFail];
        k.szfail = SimpleState(s, kMStencilZFail);
        k.spass = SimpleState(s, kMStencilPass);
    }
    // polygon offset: the slope here, toward the camera is up on reversed depth; the units are in ReversedDepthHlsl
    if (OffsetsPolygons(s, a.topology)) k.zslope = -HostSlopeScale(s, ds);
    // LooseEqual: in front or level passes, nudged toward the camera by kEqualNudge (FillDepthConstants) and this
    // slope. A rasterizer bias is no use: it grows with the polygon's nearest corner, and a wall that starts by the
    // camera then lights the pipes in front of its far end
    if (ds && LooseEqual(s, a, *ds)) {
        k.zfunc = kZLessEqual;
        k.zslope = kEqualSlope * float(ds->w) / ds->gw;
    }
}

void KeyRasterizer(const State& s, const Assembled& a, PsoKey& k) {
    uint32_t cull = s.rs[kRsCullMode];
    k.cull = cull != 0 && a.topology == Topology::Triangles;
    k.ccw = cull == kCullCw;  // culling clockwise leaves counter clockwise as the front
    k.fill = s.rs[kRsFillMode];
}

PsoKey RedrawKey(PsoKey k, DXGI_FORMAT fmt) {
    k.has_rt = k.samples = 1;
    k.rtfmt = fmt;
    k.wmask = 0xF;
    k.has_ds = k.zen = k.zwrite = k.sten = k.blend = 0;
    return k;
}

// table mode none under a vertex program: oFog is the blend factor, passed on as linear fog from 1 to 0
void FillFogConstants(const State& s, bool vertex_program, DrawConstants& c) {
    if (!s.rs[kRsFogEnable]) return;
    if (vertex_program && s.rs[kRsFogTableMode] == kFogTableNone) {
        c.fog[0] = 1.0f;
        c.fog[1] = 0.0f;
        c.fog[2] = 0.0f;
        c.fog[3] = kFogTableLinear;
        return;
    }
    c.fog[0] = Bits(s.rs[kRsFogStart]);
    c.fog[1] = Bits(s.rs[kRsFogEnd]);
    c.fog[2] = Bits(s.rs[kRsFogDensity]);
    c.fog[3] = float(s.rs[kRsFogTableMode]);
}

void FillSurfaceConstants(const State& s, GuestExtent size, DrawConstants& c) {
    c.surf[0] = float(size.w);
    c.surf[1] = float(size.h);
    c.surf[2] = 1.0f / s.zscale;
    Color(s.rs[kRsFogColor], c.fog_color);
    c.misc[0] = float(SimpleState(s, kMAlphaRef) & 0xFF);
    c.misc[1] = SimpleState(s, kMAlphaTestEnable) ? float(CmpFunc(SimpleState(s, kMAlphaFunc)) - 1) : kAlphaTestAlways;
    c.misc[2] = float(CmpFunc(s.rs[kRsShadowFunc]) - 1);
    c.misc[3] = s.rs[kRsSpecularEnable] ? 1.0f : 0.0f;
    c.attr = s.attr;
}

void FillCombinerConstants(const State& s, DrawConstants& c) {
    for (int i = 0; i < 8; i++) {
        Color(SimpleState(s, kMPsConstant0 + i * 4), c.pc[i * 2]);
        Color(SimpleState(s, kMPsConstant1 + i * 4), c.pc[i * 2 + 1]);
    }
    Color(SimpleState(s, kMPsFinalConstant0), c.pc[16]);
    Color(SimpleState(s, kMPsFinalConstant1), c.pc[17]);
    Color(s.rs[kRsTextureFactor], c.tfactor);
}

void FillTextureConstants(const State& s, const StageInfo& stages, float rt_shift, DrawConstants& c) {
    for (int i = 0; i < 4; i++) {
        TextureDesc d;
        if (s.textures[size_t(i)] && Describe(s.textures[size_t(i)], d)) FillTexelConstants(i, d, stages, c);
        if (stages.rt[i]) c.rtshift[i] = rt_shift;
        const auto& t = s.tss[size_t(i)];
        c.bump[i][0] = Bits(t[kTssBumpEnvMat00]);
        c.bump[i][1] = Bits(t[kTssBumpEnvMat01]);
        c.bump[i][2] = Bits(t[kTssBumpEnvMat10]);
        c.bump[i][3] = Bits(t[kTssBumpEnvMat11]);
        c.bumpl[i][0] = Bits(t[kTssBumpEnvLScale]);
        c.bumpl[i][1] = Bits(t[kTssBumpEnvLOffset]);
    }
}

void FillTransformConstants(const State& s, GuestExtent size, DrawConstants& c) {
    uint32_t gw = size.w;
    uint32_t gh = size.h;
    // world, view, projection, then the viewport inside the target
    float wv[16];
    float wvp[16];
    MatMul(s.transforms[kTsWorld].data(), s.transforms[kTsView].data(), wv);
    MatMul(wv, s.transforms[kTsProjection].data(), wvp);
    const auto& v = s.viewport;
    float sx = float(v.w) / gw;
    float sy = float(v.h) / gh;
    float ox = (2.0f * v.x + v.w) / gw - 1;
    float oy = 1 - (2.0f * v.y + v.h) / gh;
    float vpm[16] = {sx, 0, 0, 0, 0, sy, 0, 0, 0, 0, v.max_z - v.min_z, 0, ox, oy, v.min_z, 1};
    float full[16];
    MatMul(wvp, vpm, full);
    if (ScreenPositions(s)) {
        // GetProjectionViewportMatrix's, multiplied in the order the title does, for the same bits
        float hw = v.w * 0.5f;
        float hh = v.h * 0.5f;
        float screen[16] = {hw, 0, 0, 0, 0, -hh, 0, 0, 0, 0, (v.max_z - v.min_z) * s.zscale, 0, hw + v.x, hh + v.y,
                            v.min_z * s.zscale, 1};
        const float* p = s.transforms[kTsProjection].data();
        float w_scale = 1.0f / ProjectionWRange(p).far_w * s.zscale;
        float projection[16];
        MatMul(p, screen, projection);
        for (float& f : projection) f *= w_scale;
        MatMul(wv, projection, full);
        // the fog depth is scaled with the rest
        c.fog[0] *= w_scale;
        c.fog[1] *= w_scale;
        c.fog[2] /= w_scale;
    }
    Transpose(full, c.wvp);
    Transpose(wv, c.wv);
    // normals take the inverse transpose of the upper 3x3
    float n[16] = {};
    InverseTranspose3x3(wv, n);
    Transpose(n, c.wvn);
    for (int t = 0; t < 4; t++) Transpose(s.transforms[kTsTexture0 + size_t(t)].data(), c.tm[t]);
}

void FillLightConstants(const State& s, const FixedKey& fk, DrawConstants& c) {
    std::memcpy(c.mat, s.material.data(), sizeof(float) * 16);
    c.mat[4][0] = s.material[16];
    Color(s.rs[kRsAmbient], c.amb);
    // lights to view space
    const float* vm = s.transforms[kTsView].data();
    for (int i = 0; i < 8; i++) {
        if (!((fk.types >> (i * 2)) & 3)) continue;
        LightToView(s.lights[size_t(i)], vm, c.lt[i]);
    }
}

// ReversedDepthHlsl's zparams: x the w buffer's scale (0 for a z buffer), y its far w, z the polygon offset in units of
// the clip w for a w buffer, of depth for a z buffer, w a LooseEqual pass's nudge
void FillDepthConstants(const State& s, const DrawShaders& sh, const PsoKey& k, DrawConstants& c) {
    bool offset = OffsetsPolygons(s, Topology(k.topo));
    float units = offset ? Bits(SimpleState(s, kMDepthOffset)) : 0;
    bool loose = k.zfunc == kZLessEqual && SimpleState(s, kMZFunc) == kZEqual;
    if (loose) c.zparams[3] = kEqualNudge;
    if (s.rs[kRsZEnable] != kZUseW) {
        c.zparams[2] = units / s.zscale;
        return;
    }
    bool screen = sh.prog || (sh.fixed_transform && sh.fk.screen);  // clip w in buffer units
    WRange r = DrawWRange(s, screen);
    c.zparams[0] = r.near_w / (r.far_w - r.near_w);
    c.zparams[1] = r.far_w;
    c.zparams[2] = screen ? units : units * r.far_w / s.zscale;
}

// A small draw whose every float2 input lies in 0..1: sprites, HUD pieces, text, full screen passes. The console's
// pixel centres sample such a quad from its first texel to half a texel short of its far edge; upscaled, the far
// edge's last half texel is drawn too, and wrapped it blends in the opposite edge (thin dark lines on HUD sprites).
// Clamped, it takes the edge texel instead, which a wrapped texture used once over 0..1 has there anyway.
bool UnitTexcoords(const Assembled& a) {
    constexpr float kLo = -1e-4f;
    constexpr float kHi = 1.0001f;
    constexpr uint32_t kSmallDrawVertices = 4096;  // most vertices a small draw has
    if (!a.vertices.empty() || !a.vertex_count || a.vertex_count > kSmallDrawVertices) return false;
    bool any = false;
    constexpr int kPositionRegister = 0;  // D3DVSDE_POSITION; 2D sprites send x, y in pixels as FLOAT2
    for (int r = kPositionRegister + 1; r < 16; r++) {
        const VertexElement& e = a.elements[size_t(r)];
        if (!(a.regs >> r & 1) || e.format != DXGI_FORMAT_R32G32_FLOAT) continue;
        const VertexBuffer& vb = a.buffers[e.buffer];
        if (!vb.src || !vb.stride || uint64_t(a.vertex_count) * vb.stride > vb.bytes) return false;
        for (uint32_t v = 0; v < a.vertex_count; v++) {
            float uv[2];
            std::memcpy(uv, vb.src + size_t(v) * vb.stride + e.offset, sizeof(uv));
            if (!(uv[0] >= kLo && uv[0] <= kHi && uv[1] >= kLo && uv[1] <= kHi)) return false;
        }
        any = true;
    }
    return any;
}

// DrawConstants::quad of a quad whose positions are floats in the title's buffers
void FillQuadConstants(const Assembled& a, DrawConstants& c) {
    constexpr int kPositionRegister = 0;
    const VertexElement& e = a.elements[kPositionRegister];
    bool floats = e.format == DXGI_FORMAT_R32G32_FLOAT || e.format == DXGI_FORMAT_R32G32B32_FLOAT ||
                  e.format == DXGI_FORMAT_R32G32B32A32_FLOAT;
    if (!a.vertices.empty() || !(a.regs & 1) || !floats || !a.vertex_count || a.vertex_count > kQuadVertices) return;
    const VertexBuffer& vb = a.buffers[e.buffer];
    if (!vb.src || !vb.stride || uint64_t(a.vertex_count) * vb.stride > vb.bytes) return;
    float xy[2];
    std::memcpy(xy, vb.src + e.offset, sizeof(xy));
    float least[2] = {xy[0], xy[1]};
    float most[2] = {xy[0], xy[1]};
    for (uint32_t v = 1; v < a.vertex_count; v++) {
        std::memcpy(xy, vb.src + size_t(v) * vb.stride + e.offset, sizeof(xy));
        for (int i = 0; i < 2; i++) {
            least[i] = std::min(least[i], xy[i]);
            most[i] = std::max(most[i], xy[i]);
        }
    }
    c.quad[0] = least[0];
    c.quad[1] = least[1];
    c.quad[2] = most[0];
    c.quad[3] = most[1];
}

// UnitTexcoords only changes stages that wrap
bool AnyStageWraps(const State& s) {
    for (const auto& t : s.tss) {
        if (t[kTssAddressU] == kTaddressWrap || t[kTssAddressV] == kTaddressWrap) return true;
    }
    return false;
}

D3D_PRIMITIVE_TOPOLOGY PrimitiveTopology(const Assembled& a) {
    if (a.topology == Topology::Points) return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
    if (a.topology == Topology::Lines) {
        return a.strip ? D3D_PRIMITIVE_TOPOLOGY_LINESTRIP : D3D_PRIMITIVE_TOPOLOGY_LINELIST;
    }
    return a.strip ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
}

// a program's point sprites under the fixed function stages: the XDK builds their combiners from stage 3 alone,
// the stage with the sprite's coordinates; a pixel shader reads t3 itself. SpriteStageZero disables stage 3.
bool SpriteOnStage3(const State& s, uint32_t prim) {
    bool prog = (s.vs_handle & 1) && s.vs && !s.vs->program.empty();
    bool stage3 = s.tss[kSpriteStage][kTssColorOp] != kTopDisable;
    return prim == kPointList && prog && !s.ps && s.rs[kRsPointSpriteEnable] && stage3;
}

// stage 3 drawn as stage 0, the only stage
State SpriteStageZero(const State& s) {
    State moved = s;
    moved.tss[0] = s.tss[kSpriteStage];
    moved.textures[0] = s.textures[kSpriteStage];
    moved.palettes[0] = s.palettes[kSpriteStage];
    for (int i = 1; i < 4; i++) {
        moved.tss[i][kTssColorOp] = kTopDisable;
        moved.tss[i][kTssAlphaOp] = kTopDisable;
        moved.textures[i] = 0;
    }
    return moved;
}

// a guest rect scaled to the target and clamped to it
RECT ScaledRect(const TargetBase& t, int x0, int y0, int x1, int y1) {
    float sc = float(t.w) / t.gw;
    return {std::clamp<LONG>(LONG(x0 * sc), 0, t.w), std::clamp<LONG>(LONG(y0 * sc), 0, t.h),
            std::clamp<LONG>(LONG(x1 * sc), 0, t.w), std::clamp<LONG>(LONG(y1 * sc), 0, t.h)};
}

GuestRect ReadGuestRect(uint32_t rects, uint32_t i) {
    uint32_t r = rects + i * kGuestRectBytes;
    GuestRect g;
    g.left = int32_t(kernel::R32(r + kRectLeft));
    g.top = int32_t(kernel::R32(r + kRectTop));
    g.right = int32_t(kernel::R32(r + kRectRight));
    g.bottom = int32_t(kernel::R32(r + kRectBottom));
    return g;
}

GuestPoint ReadGuestPoint(uint32_t points, uint32_t i) {
    uint32_t p = points + i * kGuestPointBytes;
    GuestPoint g;
    g.x = int32_t(kernel::R32(p + kPointX));
    g.y = int32_t(kernel::R32(p + kPointY));
    return g;
}

// without dst_points the rect lands where it is
DrawnRect ReadDrawnRect(uint32_t src_rects, uint32_t dst_points, uint32_t i) {
    GuestRect g = ReadGuestRect(src_rects, i);
    DrawnRect r;
    r.x0 = float(g.left);
    r.y0 = float(g.top);
    r.x1 = float(g.right);
    r.y1 = float(g.bottom);
    r.dx = r.x0;
    r.dy = r.y0;
    if (dst_points) {
        GuestPoint p = ReadGuestPoint(dst_points, i);
        r.dx = float(p.x);
        r.dy = float(p.y);
    }
    return r;
}

// a guest coordinate read as unsigned, times the host scale
UINT ScaleUnsigned(int32_t v, float sc) { return UINT(uint32_t(v) * sc); }

void LogPerf() {
    static PerfClock::time_point perf_start = PerfClock::now();
    static uint64_t perf_frames = 0;
    perf_frames++;
    double el = PerfMs(perf_start);
    if (el >= 1000.0) {
        Perf& p = g_perf;
        double n = double(perf_frames);
        double host = p.draw + p.clear + p.copy + p.present + p.sync;
        LOGI("perf: %.1f fps %.2f ms/frame | host %.2f (draw %.2f: assemble %.2f bind %.2f [check %.2f, upload %.2f] "
             "compile %.2f; clear %.2f copy %.2f sync %.2f present %.2f [swap %.2f wait %.2f]) other %.2f",
             n * 1000.0 / el, el / n, host / n, p.draw / n, p.assemble / n, p.bind / n, p.sig / n, p.texup / n,
             p.compile / n, p.clear / n, p.copy / n, p.sync / n, p.present / n, p.swap / n, p.wait / n,
             (el - host) / n);
        LOGI("perf: title thread per frame: recording %.2f ms, waiting %.2f ms (%.1f waits: read-back %.2f "
             "resource %.2f fence %.2f flush %.2f copy %.2f, next frame %.2f) | read-backs waited for: %.1f lock, "
             "%.1f NOOVERWRITE",
             g_perf_capture_ns.exchange(0) / n / 1e6, g_perf_wait_ns.exchange(0) / n / 1e6,
             g_perf_waits.exchange(0) / n, g_perf_wait_kind_ns[0].exchange(0) / n / 1e6,
             g_perf_wait_kind_ns[1].exchange(0) / n / 1e6, g_perf_wait_kind_ns[2].exchange(0) / n / 1e6,
             g_perf_wait_kind_ns[3].exchange(0) / n / 1e6, g_perf_wait_kind_ns[4].exchange(0) / n / 1e6,
             g_perf_wait_kind_ns[5].exchange(0) / n / 1e6, g_perf_sync_block.exchange(0) / n,
             g_perf_sync_late.exchange(0) / n);
        LOGI("perf: per frame %.0f draws (%.0f raw) %.0fk verts %.1f MB upload %.1f overflow | %.0f checks %.2f MB "
             "hashed | %.1f tex uploads %.2f MB, %.1f new tex, %.1f new targets, %.1f target uploads, %.1f shrinks, "
             "%.1f read-backs %.1f late | %llu shaders %llu psos this second",
             p.draws / n, p.raw / n, p.verts / n / 1000.0, p.upload / n / 1048576.0, p.overflow / n, p.sigs / n,
             p.sig_bytes / n / 1048576.0, p.texups / n, p.texup_bytes / n / 1048576.0, p.newtex / n,
             p.targets / n, p.rtups / n, p.shrinks / n, p.syncs / n, p.lates / n,
             (unsigned long long)p.shaders, (unsigned long long)p.psos);
        g_perf = Perf{};
        perf_start = PerfClock::now();
        perf_frames = 0;
    }
}

// the XDK's screen space offset puts the console's positions half a pixel right and down of the host's (VertexHlsl
// takes it out of the programs that add it themselves); render target reads move back that far (TexUv)
float RenderTargetShift(const State&, const DrawShaders&, float target_scale) {
    return -0.5f * target_scale;
}

// At 640x480 a host pixel is a console pixel: without the console's half pixel, text would be read between its texels.
// Upscaled it would only leave a gap at the left and top.
float PixelOffset(const TargetBase& target, uint32_t guest_w, uint32_t guest_h) {
    bool screen = target.gw == guest_w && target.gh == guest_h;
    return screen && target.w == target.gw ? 0.5f : 0.0f;
}

// viewport covers the target, the guest viewport is in the shader; the scissor clips to it in w x h host pixels
RECT ViewportScissorRect(const State& s, uint32_t gw, float w, float h) {
    float sc = w / gw;
    LONG x0 = LONG(s.viewport.x * sc);
    LONG y0 = LONG(s.viewport.y * sc);
    LONG x1 = LONG((s.viewport.x + s.viewport.w) * sc);
    LONG y1 = LONG((s.viewport.y + s.viewport.h) * sc);
    if (s.scissor_count) {
        x0 = std::max(x0, LONG(s.scissors[0] * sc));
        y0 = std::max(y0, LONG(s.scissors[1] * sc));
        x1 = std::min(x1, LONG(s.scissors[2] * sc));
        y1 = std::min(y1, LONG(s.scissors[3] * sc));
    }
    return {std::clamp<LONG>(x0, 0, LONG(w)), std::clamp<LONG>(y0, 0, LONG(h)), std::clamp<LONG>(x1, 0, LONG(w)),
            std::clamp<LONG>(y1, 0, LONG(h))};
}

uint32_t CmpFunc(uint32_t v) {
    uint32_t n = v >= 0x200 && v <= 0x207 ? v - 0x200 : 7;
    return n + 1;
}

namespace {

// s.vsc holds the 192 vertex shader constants in hardware order: D3D register + 96
constexpr int kVsConstants = 192;
constexpr int kVsConstantBias = 96;

// BMP file and info header: byte offsets of the fields WriteBmp writes
constexpr int kBmpHeaderBytes = 54;
constexpr int kBmpFileSize = 2;
constexpr int kBmpPixelOffset = 10;
constexpr int kBmpInfoSize = 14;
constexpr int kBmpWidth = 18;
constexpr int kBmpHeight = 22;  // negative: rows top down
constexpr int kBmpPlanes = 26;
constexpr int kBmpBitCount = 28;
constexpr int kBmpImageSize = 34;
constexpr uint32_t kBmpInfoBytes = 40;

void CaptureInputs(CaptureLog& cap, const State& s, const Assembled& a, const DrawConstants& c) {
    fprintf(cap.file, "\n     verts");
    uint32_t n = 0;
    for (int r = 0; r < 16; r++) n += (a.regs >> r) & 1;
    for (size_t v = 0; v < std::min<size_t>(4, n ? a.vertices.size() / (n * 4) : 0); v++) {
        fprintf(cap.file, " [");
        for (uint32_t k = 0; k < n * 4; k++) fprintf(cap.file, " %g", a.vertices[v * n * 4 + k]);
        fprintf(cap.file, " ]");
    }
    for (int r = 0; r < kVsConstants; r++) {
        const auto& v = s.vsc[r];
        if (v[0] || v[1] || v[2] || v[3]) {
            fprintf(cap.file, "\n     c%d %g %g %g %g", r - kVsConstantBias, v[0], v[1], v[2], v[3]);
        }
    }
    fprintf(cap.file, "\n     quad %g %g %g %g", c.quad[0], c.quad[1], c.quad[2], c.quad[3]);
}

constexpr uint32_t kCapturedLevels = 3;  // below level 0

// a texture's lower levels as guest memory holds them, once: what far draws read
void CaptureLevels(CaptureLog& cap, const State& s, int stage, const TextureDesc& d) {
    if (Format(d.format).host != Host::BGRA8 || d.linear || d.cube || d.depth > 1) return;
    if (d.levels < 2 || !cap.levels.insert(d.data).second) return;
    StagePalette palette;
    ReadStagePalette(s, stage, d, palette);
    const uint8_t* guest = static_cast<const uint8_t*>(kernel::HostPtr(d.data));
    for (uint32_t l = 1; l < std::min(d.levels, kCapturedLevels + 1); l++) {
        std::vector<uint8_t> px;
        uint32_t pitch = 0;
        DecodeLevel(d, l, 0, guest, palette.va ? palette.colours : nullptr, px, pitch);
        char name[40];
        snprintf(name, sizeof(name), "tex_%08X_level%u", d.data, l);
        WriteBmp(cap, name, px, std::max(d.width >> l, 1u), std::max(d.height >> l, 1u));
    }
}

// every draw: alpha test and combiner constants, then each stage's texture levels and sampler states
void CaptureStages(CaptureLog& cap, const State& s, const DrawConstants& c) {
    fprintf(cap.file, "\n     alpha func %g ref %g", c.misc[1], c.misc[0]);
    fprintf(cap.file, "\n     pc");
    for (size_t r = 0; r < std::size(c.pc); r++) {
        fprintf(cap.file, " (%.3f %.3f %.3f %.3f)", c.pc[r][0], c.pc[r][1], c.pc[r][2], c.pc[r][3]);
    }
    for (int i = 0; i < 4; i++) {
        TextureDesc d;
        if (!s.textures[size_t(i)] || !Describe(s.textures[size_t(i)], d)) continue;
        const auto& t = s.tss[size_t(i)];
        fprintf(cap.file, "\n     s%d levels %u palette %08X address %u %u filter %u %u %u lod %g max %u", i, d.levels,
                s.palettes[size_t(i)], t[kTssAddressU], t[kTssAddressV], t[kTssMagFilter], t[kTssMinFilter],
                t[kTssMipFilter], Bits(t[kTssMipLodBias]), t[kTssMaxMipLevel]);
        fprintf(cap.file, " key %u %08X kill %u", t[kTssColorKeyOp], t[kTssColorKeyColor], t[kTssAlphaKill]);
        CaptureLevels(cap, s, i, d);
    }
}

// each shader once, as translated
void CaptureShader(CaptureLog& cap, const char* kind, uint64_t key, const std::string& src) {
    if (!cap.shaders.insert(key).second) return;
    char name[48];
    snprintf(name, sizeof(name), "%s_%016llX.hlsl", kind, (unsigned long long)key);
    if (FILE* f = _wfopen((cap.dir / name).c_str(), L"w")) {
        fwrite(src.data(), 1, src.size(), f);
        fclose(f);
    }
    fprintf(cap.file, "     %s\n", name);
}

}  // namespace

void StartCapture(CaptureLog& cap) {
    std::error_code ec;
    cap.dir = g_capture_dir.empty() ? CaptureFolder() : g_capture_dir;
    std::filesystem::create_directories(cap.dir, ec);
    cap.file = _wfopen((cap.dir / "frame.txt").c_str(), L"w");
    cap.i = cap.rt = 0;
    cap.seen.clear();
    cap.levels.clear();
    cap.shaders.clear();
}

void WriteDrawLine(CaptureLog& cap, const State& s, const DrawCall& d, const PsoKey& k, const DrawConstants& c) {
    fprintf(cap.file,
            "%04u draw rt %08X ds %08X prim %u count %u vs %08X ps %08X blend %u %X %X zen %u %X zwrite %u "
            "zbias %d %.2f cull %u cw %X c0 %.3f %.3f %.3f %.3f",
            cap.i++, s.rt.data, d.ds, d.prim, d.count, s.vs_handle, s.ps ? s.ps->handle : 0, k.blend, k.src, k.dst,
            k.zen, k.zfunc, k.zwrite, k.zbias, k.zslope, k.cull, k.wmask, c.pc[0][0], c.pc[0][1], c.pc[0][2],
            c.pc[0][3]);
}

// small draws: their inputs and constants; every draw: its stages; then ends the draw's line
void EndDrawLine(CaptureLog& cap, const State& s, const Assembled& a, uint32_t count, const DrawConstants& c) {
    if (count <= kQuadVertices) CaptureInputs(cap, s, a, c);
    CaptureStages(cap, s, c);
    fputc('\n', cap.file);
}

void CaptureShaders(CaptureLog& cap, const State& s, const Assembled& a, const DrawShaders& sh, const PixelKey& pk) {
    CaptureShader(cap, "vs", sh.vkey, VertexSource(s, a, sh));
    CaptureShader(cap, "ps", sh.pkey, PixelHlsl(pk));
}

// BITMAPFILEHEADER and BITMAPINFOHEADER, top down 32 bit
void WriteBmp(const CaptureLog& cap, const char* name, const std::vector<uint8_t>& px, uint32_t w, uint32_t h) {
    FILE* f = _wfopen((cap.dir / (std::string(name) + ".bmp")).c_str(), L"wb");
    if (!f) return;
    uint8_t hd[kBmpHeaderBytes] = {'B', 'M'};
    auto put = [&](int o, uint32_t v) { std::memcpy(hd + o, &v, 4); };
    put(kBmpFileSize, kBmpHeaderBytes + uint32_t(px.size()));
    put(kBmpPixelOffset, kBmpHeaderBytes);
    put(kBmpInfoSize, kBmpInfoBytes);
    put(kBmpWidth, w);
    put(kBmpHeight, uint32_t(-int32_t(h)));
    hd[kBmpPlanes] = 1;
    hd[kBmpBitCount] = 32;
    put(kBmpImageSize, uint32_t(px.size()));
    fwrite(hd, 1, kBmpHeaderBytes, f);
    fwrite(px.data(), 1, px.size(), f);
    fclose(f);
}

app::Renderer Renderer(app::Renderer setting) { return setting; }

std::unique_ptr<Backend> CreateRenderer(app::Renderer setting) {
    switch (Renderer(setting)) {
        case app::Renderer::D3D11: return CreateD3D11Backend();
        case app::Renderer::Vulkan: return CreateVulkanBackend();
        default: return CreateBackend();
    }
}

bool D3D12Supported() {
    Microsoft::WRL::ComPtr<IDXGIFactory6> f6;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&f6)))) return false;
    // the adapter the renderer asks for first: the dedicated GPU on hybrid laptops
    HRESULT found = f6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
    if (FAILED(found)) return false;
    DXGI_ADAPTER_DESC1 ad{};
    adapter->GetDesc1(&ad);
    if (ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) return false;
    // no device out: the runtime only checks
    return SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr));
}

// the output showing monitor mon, false when no adapter has it
bool FindOutput(IDXGIFactory4* factory, HMONITOR mon, DXGI_OUTPUT_DESC1& desc) {
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; a++) {
        Microsoft::WRL::ComPtr<IDXGIOutput> output;
        for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; o++) {
            Microsoft::WRL::ComPtr<IDXGIOutput6> output6;
            if (FAILED(output.As(&output6)) || FAILED(output6->GetDesc1(&desc))) continue;
            if (desc.Monitor == mon) return true;
        }
    }
    return false;
}

// Windows' SDR content brightness on monitor mon, in nits
float SdrWhiteNits(HMONITOR mon) {
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    UINT32 path_count = 0;
    UINT32 mode_count = 0;
    if (!GetMonitorInfoW(mon, &info)) return kDefaultPaperNits;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) {
        return kDefaultPaperNits;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
    LONG queried = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(),
                                      nullptr);
    if (queried != ERROR_SUCCESS) return kDefaultPaperNits;
    for (UINT32 i = 0; i < path_count; i++) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = paths[i].sourceInfo.adapterId;
        source.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS) continue;
        if (std::wcscmp(source.viewGdiDeviceName, info.szDevice) != 0) continue;
        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        white.header.size = sizeof(white);
        white.header.adapterId = paths[i].targetInfo.adapterId;
        white.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&white.header) != ERROR_SUCCESS) break;
        return float(white.SDRWhiteLevel) * kSdrWhiteUnit;
    }
    return kDefaultPaperNits;
}

const HdrDisplay& HdrWatch::Update() {
    HMONITOR mon = MonitorFromWindow(static_cast<HWND>(app::Window()), MONITOR_DEFAULTTONEAREST);
    if (factory_ && mon == mon_ && factory_->IsCurrent()) return display_;
    mon_ = mon;
    if (!factory_ || !factory_->IsCurrent()) {
        factory_.Reset();
        CreateDXGIFactory2(0, IID_PPV_ARGS(&factory_));
    }
    DXGI_OUTPUT_DESC1 desc{};
    bool found = factory_ && FindOutput(factory_.Get(), mon, desc);
    display_ = {};
    display_.on = found && desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    if (found && desc.MaxLuminance > 0 && desc.MaxLuminance <= kMaxPeakNits) display_.peak = desc.MaxLuminance;
    display_.paper = SdrWhiteNits(mon);
    g_hdr_on = display_.on;
    LOGR("Display HDR: %s, peak %.0f nits, SDR white %.0f nits", display_.on ? "on" : "off", display_.peak,
         display_.paper);
    return display_;
}

bool HdrOn() { return g_hdr_on; }

namespace {

// Machado 2009 simulation at full severity, then Fidaner's daltonize, which moves the difference the eye loses into
// channels it still sees. Protanopia, deuteranopia, tritanopia
constexpr float kColourBlindSimulate[3][9] = {
    {0.152286f, 1.052583f, -0.204868f, 0.114503f, 0.786281f, 0.099216f, -0.003882f, -0.048116f, 1.051998f},
    {0.367322f, 0.860646f, -0.227968f, 0.280085f, 0.672501f, 0.047413f, -0.011820f, 0.042940f, 0.968881f},
    {1.255528f, -0.076749f, -0.178779f, -0.078411f, 0.930809f, 0.147602f, 0.004733f, 0.691367f, 0.303900f},
};
constexpr float kColourBlindShift[3][9] = {
    {0, 0, 0, 0.7f, 1, 0, 0.7f, 0, 1},
    {0, 0, 0, 0.7f, 1, 0, 0.7f, 0, 1},
    {1, 0, 0.7f, 0, 1, 0.7f, 0, 0, 0},
};

// identity + shift * (identity - simulate); false when the setting is off
bool ColourBlindMatrix(float m[9]) {
    uint32_t mode = std::min(app::Get().colour_blind, 3u);
    if (!mode) return false;
    const float* sim = kColourBlindSimulate[mode - 1];
    const float* shift = kColourBlindShift[mode - 1];
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            float lost = 0;
            for (int k = 0; k < 3; k++) lost += shift[r * 3 + k] * (float(k == c) - sim[k * 3 + c]);
            m[r * 3 + c] = float(r == c) + lost;
        }
    }
    return true;
}

}  // namespace

bool FrameColour(float rows[12]) {
    float m[9];
    auto matrix = app::kGame.frame_colour ? app::kGame.frame_colour : ColourBlindMatrix;
    if (!matrix(m)) return false;
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) rows[r * 4 + c] = m[r * 3 + c];
        rows[r * 4 + 3] = 1;
    }
    return true;
}

}  // namespace gpu
