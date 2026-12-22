#pragma once
#include <string>

// HLSL of the renderers' own full screen passes: blits, depth copies, clears, SDR into an HDR10 swap chain
namespace gpu {

inline constexpr const char* kBlitHlsl = R"(
#ifdef COLOUR
cbuffer B : register(b1) { float4 uvrect; float4 opts; float4 mix[3]; };
#else
cbuffer B : register(b1) { float4 uvrect; float4 opts; };
#endif
Texture2D img : register(t0);
Texture2D lut : register(t1);
SamplerState ls : register(s0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = uvrect.xy + t * uvrect.zw;
    return o;
}
float4 psmain(O i) : SV_Target {
    float4 c = 0;
    int n = max((int)opts.z, 1);
    float2 px = fwidth(i.uv);
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) c += img.SampleLevel(ls, i.uv + px * ((float2(x, y) + 0.5) / n - 0.5), 0);
    c /= n * n;
    c.rgb *= opts.w;
    if (opts.x > 0) c.rgb = float3(lut.Sample(ps, float2(c.r, 0.5)).r, lut.Sample(ps, float2(c.g, 0.5)).g, lut.Sample(ps, float2(c.b, 0.5)).b);
#ifdef COLOUR
    // a colour matrix on linear colour, FrameColour's rows
    float3x3 m = float3x3(mix[0].xyz, mix[1].xyz, mix[2].xyz);
    c.rgb = pow(saturate(mul(m, pow(saturate(c.rgb), 2.2))), 1 / 2.2);
#endif
    return float4(c.rgb, opts.y > 0 ? c.a : 1);
}
)";

// kBlitHlsl with BlitOptions::colour's matrix
inline const char* BlitColourHlsl() {
    static const std::string kSource = std::string("#define COLOUR\n") + kBlitHlsl;
    return kSource.c_str();
}

// MS: the first sample of a multisampled depth buffer
inline constexpr const char* kDepthHlsl = R"(
#ifdef MS
Texture2DMS<float> img : register(t0);
#else
Texture2D<float> img : register(t0);
#endif
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float psmain(O i) : SV_Depth {
#ifdef MS
    return img.Load(int2(i.p.xy), 0);
#else
    return img.SampleLevel(ps, i.uv, 0);
#endif
}
)";

// a depth buffer as the 32 bit colour the console reads over its D24S8 words: stencil in blue, the depth's low,
// middle and high bytes in green, red and alpha
inline constexpr const char* kDepthBitsHlsl = R"(
cbuffer B : register(b1) { float4 opts; };  // x 1 when the depth is stored reversed, y Target::wscale
#ifdef MS
Texture2DMS<float> depth : register(t0);
Texture2DMS<uint2> stencil : register(t1);
#define TEXEL(img) img.Load(int2(p.xy), 0)
#else
Texture2D<float> depth : register(t0);
Texture2D<uint2> stencil : register(t1);
#define TEXEL(img) img.Load(int3(p.xy, 0))
#endif
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 psmain(float4 p : SV_Position) : SV_Target {
    float z = TEXEL(depth);
    float unit = opts.x > 0 ? 1 - z : z;
    // a w buffer is stored as wscale * (far / w - 1), the console keeps w / far
    if (opts.y > 0) unit = opts.y / (z + opts.y);
    uint d = uint(saturate(unit) * 16777215.0 + 0.5);
    return float4((d >> 8) & 255, d & 255, TEXEL(stencil).g, d >> 16) / 255.0;
}
)";

// a depth buffer's stencil as one channel, 1 for 255
inline constexpr const char* kStencilHlsl = R"(
#ifdef MS
Texture2DMS<uint2> stencil : register(t0);
#define TEXEL(img) img.Load(int2(p.xy), 0)
#else
Texture2D<uint2> stencil : register(t0);
#define TEXEL(img) img.Load(int3(p.xy, 0))
#endif
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 psmain(float4 p : SV_Position) : SV_Target { return TEXEL(stencil).g / 255.0; }
)";
inline const std::string kStencilMsHlsl = std::string("#define MS\n") + kStencilHlsl;

inline constexpr const char* kClearHlsl = R"(
cbuffer B : register(b1) { float4 colour; };
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 psmain() : SV_Target { return colour; }
)";

// the frame with the panel over it into an HDR10 swap chain as Windows shows SDR: sRGB decoded, at its SDR white
inline constexpr const char* kSdrHdr10Hlsl = R"(
cbuffer P : register(b1) { float4 p0; };
Texture2D frame : register(t0);
Texture2D ui : register(t1);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
static const float3x3 k709To2020 = {0.6274, 0.3293, 0.0433, 0.0691, 0.9195, 0.0114, 0.0164, 0.0880, 0.8956};
float3 to_linear(float3 c) { return lerp(c / 12.92, pow((c + 0.055) / 1.055, 2.4), step(0.04045, c)); }
float3 pq(float3 nits) {
    float3 y = pow(saturate(nits / 10000), 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * y) / (1 + 18.6875 * y), 78.84375);
}
// p0.x: SDR white nits
float4 psmain(float4 pos : SV_Position) : SV_Target {
    int3 px = int3(pos.xy, 0);
    float3 f = to_linear(frame.Load(px).rgb);
    float4 u = ui.Load(px);
    float3 panel = to_linear(u.a > 0 ? u.rgb / u.a : 0);
    return float4(pq(mul(k709To2020, lerp(f, panel, u.a)) * p0.x), 1);
}
)";

// HDR OUTPUT: the frame's highlights stretched by inverse Reinhard on luminance towards the display's peak, the panel
// over it at SDR white, into an HDR10 swap chain. p0: SDR white and peak nits
inline constexpr const char* kHdr10Hlsl = R"(
cbuffer P : register(b1) { float4 p0; };
Texture2D frame : register(t0);
Texture2D ui : register(t1);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
static const float3 kLum = float3(0.2126, 0.7152, 0.0722);
static const float3x3 k709To2020 = {0.6274, 0.3293, 0.0433, 0.0691, 0.9195, 0.0114, 0.0164, 0.0880, 0.8956};
float3 expand(float3 c, float most) { return c / (1 - dot(c, kLum) * (1 - 1 / most)); }
float3 pq(float3 nits) {
    float3 y = pow(saturate(nits / 10000), 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * y) / (1 + 18.6875 * y), 78.84375);
}
float4 psmain(float4 pos : SV_Position) : SV_Target {
    int3 px = int3(pos.xy, 0);
    float3 f = min(expand(pow(saturate(frame.Load(px).rgb), 2.2), max(p0.y / p0.x, 1)) * p0.x, p0.y);
    float4 u = ui.Load(px);
    float3 panel = pow(u.a > 0 ? saturate(u.rgb / u.a) : 0, 2.2) * p0.x;
    return float4(pq(mul(k709To2020, lerp(f, panel, u.a))), 1);
}
)";

}  // namespace gpu
