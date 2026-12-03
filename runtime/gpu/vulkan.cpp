// The title's Direct3D 8 calls drawn with Vulkan
#include "gpu/vulkan_api.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <imgui.h>
#include <backends/imgui_impl_vulkan.h>
#include <backends/imgui_impl_win32.h>

#include "app/app.h"
#include "core/diag.h"
#include "core/log.h"
#include "gpu/backend_common.h"
#include "gpu/spirv.h"
#include "gpu/texturedumper.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

using Microsoft::WRL::ComPtr;

namespace gpu {

namespace {

constexpr int kFrames = 3;
constexpr uint64_t kUploadSize = 64ull << 20;
// a draw with less than this left in the ring submits first
constexpr uint64_t kUploadReserve = 8ull << 20;
constexpr VkDeviceSize kBlockBytes = 64ull << 20;  // device memory taken at a time
constexpr size_t kSamplersMax = 2048;
constexpr uint32_t kPassConstantBytes = 256;
constexpr uint32_t kStages = 4;
constexpr uint64_t kStaleFrames = 8;  // frames a target may go unused and still be read back
constexpr uint32_t kQueries = 8192;  // occlusion queries in flight, several frames of counted draws
constexpr uint32_t kNoQuery = ~0u;
constexpr VkFormat kSwapFormat = VK_FORMAT_B8G8R8A8_UNORM;
constexpr VkFormat kDepthVk = VK_FORMAT_D32_SFLOAT_S8_UINT;  // preferred; D24S8 when the device lacks it
constexpr VkFormat kDepthFallback = VK_FORMAT_D24_UNORM_S8_UINT;
// Generic intents: a Vulkan 1.1 device has no attachment-optimal layout, so Transition maps these to the
// concrete colour or depth layout the image's aspect needs.
constexpr VkImageLayout kAttachment = static_cast<VkImageLayout>(0x7FFFFFFF);
constexpr VkImageLayout kReadOnly = static_cast<VkImageLayout>(0x7FFFFFFE);
constexpr VkImageLayout kCopySource = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
constexpr VkImageLayout kCopyDest = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
constexpr VkMemoryPropertyFlags kHostWrite = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
constexpr VkMemoryPropertyFlags kHostRead = kHostWrite | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
constexpr VkBufferUsageFlags kRingUsage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                          VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
constexpr VkImageUsageFlags kTextureUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
constexpr VkImageUsageFlags kColorUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
constexpr VkImageUsageFlags kDepthUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                          VK_IMAGE_USAGE_TRANSFER_DST_BIT;
constexpr VkColorComponentFlags kAllChannels =
    VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

// Vulkan renderers started and not yet gone: VulkanSupported leaves the loaded functions to them
std::atomic<int> g_started{0};

VkFormat Vk(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R8G8_UNORM: return VK_FORMAT_R8G8_UNORM;
        case DXGI_FORMAT_R8_UNORM: return VK_FORMAT_R8_UNORM;
        case DXGI_FORMAT_BC1_UNORM: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        case DXGI_FORMAT_BC2_UNORM: return VK_FORMAT_BC2_UNORM_BLOCK;
        case DXGI_FORMAT_BC3_UNORM: return VK_FORMAT_BC3_UNORM_BLOCK;
        case DXGI_FORMAT_BC7_UNORM: return VK_FORMAT_BC7_UNORM_BLOCK;
        case DXGI_FORMAT_R32_FLOAT: return VK_FORMAT_R32_SFLOAT;
        case DXGI_FORMAT_R32G32_FLOAT: return VK_FORMAT_R32G32_SFLOAT;
        case DXGI_FORMAT_R32G32B32_FLOAT: return VK_FORMAT_R32G32B32_SFLOAT;
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case DXGI_FORMAT_R32_UINT: return VK_FORMAT_R32_UINT;
        case DXGI_FORMAT_R16_SNORM: return VK_FORMAT_R16_SNORM;
        case DXGI_FORMAT_R16G16_SNORM: return VK_FORMAT_R16G16_SNORM;
        case DXGI_FORMAT_R16G16B16A16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
        case DXGI_FORMAT_R16_SINT: return VK_FORMAT_R16_SINT;
        case DXGI_FORMAT_R16G16_SINT: return VK_FORMAT_R16G16_SINT;
        case DXGI_FORMAT_R16G16B16A16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
        case DXGI_FORMAT_R10G10B10A2_UNORM: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        default: return VK_FORMAT_UNDEFINED;
    }
}

VkBlendFactor Blend(uint32_t v, bool alpha) {
    switch (v) {
        case 0: return VK_BLEND_FACTOR_ZERO;
        case 1: return VK_BLEND_FACTOR_ONE;
        case 0x300: return alpha ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_SRC_COLOR;
        case 0x301: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 0x302: return VK_BLEND_FACTOR_SRC_ALPHA;
        case 0x303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 0x304: return VK_BLEND_FACTOR_DST_ALPHA;
        case 0x305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case kBlendDestColor: return alpha ? VK_BLEND_FACTOR_DST_ALPHA : VK_BLEND_FACTOR_DST_COLOR;
        case 0x307: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 0x308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case 0x8001: case 0x8003: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case 0x8002: case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        default: return VK_BLEND_FACTOR_ONE;
    }
}

VkBlendOp BlendOp(uint32_t v) {
    switch (v) {
        case 0x800A: return VK_BLEND_OP_SUBTRACT;
        case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case 0x8007: return VK_BLEND_OP_MIN;
        case 0x8008: return VK_BLEND_OP_MAX;
        default: return VK_BLEND_OP_ADD;
    }
}

// CmpFunc counts from 1 as Direct3D does, Vulkan from 0
VkCompareOp Cmp(uint32_t v) { return VkCompareOp(CmpFunc(v) - 1); }

// a D3DCMP test on reversed depth: less and greater trade places
VkCompareOp ReversedCmp(uint32_t v) {
    static const uint8_t mirror[8] = {0, 4, 2, 6, 1, 5, 3, 7};
    return VkCompareOp(mirror[CmpFunc(v) - 1]);
}

VkStencilOp StencilOp(uint32_t v) {
    switch (v) {
        case 0: return VK_STENCIL_OP_ZERO;
        case 0x1E01: return VK_STENCIL_OP_REPLACE;
        case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
        case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
        case 0x150A: return VK_STENCIL_OP_INVERT;
        case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
        case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
        default: return VK_STENCIL_OP_KEEP;
    }
}

VkSamplerAddressMode Address(uint32_t v) {
    switch (v) {
        case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case 3: case 5: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

VkPrimitiveTopology Topology(const Assembled& a) {
    if (a.topology == Topology::Points) return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    if (a.topology == Topology::Lines) {
        return a.strip ? VK_PRIMITIVE_TOPOLOGY_LINE_STRIP : VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    }
    return a.strip ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

// a pipeline's topology class, PsoKey::topo; draws set the strip or list kind
VkPrimitiveTopology TopologyClass(uint32_t topo) {
    if (topo == uint32_t(Topology::Points)) return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    return topo == uint32_t(Topology::Lines) ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

// the pipeline's exact topology when the device cannot set it per draw
VkPrimitiveTopology TopologyExact(uint32_t topo, bool strip) {
    if (topo == uint32_t(Topology::Points)) return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    if (topo == uint32_t(Topology::Lines)) return strip ? VK_PRIMITIVE_TOPOLOGY_LINE_STRIP : VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    return strip ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

bool Compressed(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_BC1_UNORM || f == DXGI_FORMAT_BC2_UNORM || f == DXGI_FORMAT_BC3_UNORM ||
           f == DXGI_FORMAT_BC7_UNORM;
}

// bytes of a 4x4 block for the compressed formats, else of a texel
uint32_t FormatBytes(DXGI_FORMAT f) {
    if (f == DXGI_FORMAT_BC1_UNORM) return 8;
    return Compressed(f) ? 16 : 4;
}

VkRect2D Rect(const RECT& r) {
    uint32_t w = uint32_t(std::max<LONG>(r.right - r.left, 0));
    uint32_t h = uint32_t(std::max<LONG>(r.bottom - r.top, 0));
    return {{r.left, r.top}, {w, h}};
}

bool HasExtension(const std::vector<VkExtensionProperties>& list, const char* name) {
    auto named = [&](const VkExtensionProperties& e) { return std::strcmp(e.extensionName, name) == 0; };
    return std::any_of(list.begin(), list.end(), named);
}

// a piece of a block of device memory, and where the CPU sees it when the block is mapped
struct Allocation {
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
    VkDeviceSize size = 0;
    uint8_t* map = nullptr;
    int block = -1;
};

// device memory in kBlockBytes blocks handed out first fit, buffers and images in blocks of their own kind (their
// granularity); a resource over half a block takes a block of its own
class Memory {
public:
    void Init(VkPhysicalDevice pd, VkDevice dev) {
        vkGetPhysicalDeviceMemoryProperties(pd, &props_);
        dev_ = dev;
    }
    bool Allocate(const VkMemoryRequirements& r, VkMemoryPropertyFlags want, bool linear, Allocation& out);
    void Free(Allocation& a);
    void Release();

private:
    struct Block {
        VkDeviceMemory memory = VK_NULL_HANDLE;
        uint8_t* map = nullptr;
        uint32_t type = 0;
        bool linear = false;
        bool own = false;
        std::map<VkDeviceSize, VkDeviceSize> free;  // offset to size
    };
    int Type(uint32_t bits, VkMemoryPropertyFlags want) const;
    int NewBlock(uint32_t type, VkDeviceSize size, bool linear, bool own);
    static bool Carve(Block& b, const VkMemoryRequirements& r, VkDeviceSize& at);

    VkDevice dev_ = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties props_{};
    std::vector<Block> blocks_;
};

int Memory::Type(uint32_t bits, VkMemoryPropertyFlags want) const {
    for (uint32_t i = 0; i < props_.memoryTypeCount; i++) {
        if ((bits >> i & 1) && (props_.memoryTypes[i].propertyFlags & want) == want) return int(i);
    }
    return -1;
}

// an empty slot is used again
int Memory::NewBlock(uint32_t type, VkDeviceSize size, bool linear, bool own) {
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = size;
    ai.memoryTypeIndex = type;
    Block b;
    if (vkAllocateMemory(dev_, &ai, nullptr, &b.memory) != VK_SUCCESS) return -1;
    if (props_.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
        void* p = nullptr;
        vkMapMemory(dev_, b.memory, 0, VK_WHOLE_SIZE, 0, &p);
        b.map = static_cast<uint8_t*>(p);
    }
    b.type = type;
    b.linear = linear;
    b.own = own;
    if (!own) b.free[0] = size;
    auto empty = std::find_if(blocks_.begin(), blocks_.end(), [](const Block& o) { return !o.memory; });
    if (empty != blocks_.end()) {
        *empty = std::move(b);
        return int(empty - blocks_.begin());
    }
    blocks_.push_back(std::move(b));
    return int(blocks_.size() - 1);
}

// first fit of r in b's free ranges, the rest of the range kept free
bool Memory::Carve(Block& b, const VkMemoryRequirements& r, VkDeviceSize& at) {
    for (auto it = b.free.begin(); it != b.free.end(); ++it) {
        VkDeviceSize first = it->first;
        VkDeviceSize end = first + it->second;
        VkDeviceSize start = (first + r.alignment - 1) & ~(r.alignment - 1);
        if (start + r.size > end) continue;
        b.free.erase(it);
        if (start > first) b.free[first] = start - first;
        if (start + r.size < end) b.free[start + r.size] = end - start - r.size;
        at = start;
        return true;
    }
    return false;
}

bool Memory::Allocate(const VkMemoryRequirements& r, VkMemoryPropertyFlags want, bool linear, Allocation& out) {
    int type = Type(r.memoryTypeBits, want);
    if (type < 0) return false;
    bool own = r.size > kBlockBytes / 2;
    VkDeviceSize at = 0;
    int index = -1;
    for (size_t i = 0; !own && i < blocks_.size(); i++) {
        Block& b = blocks_[i];
        bool fits = b.memory && !b.own && b.type == uint32_t(type) && b.linear == linear;
        if (fits && Carve(b, r, at)) {
            index = int(i);
            break;
        }
    }
    if (index < 0) {
        index = NewBlock(uint32_t(type), own ? r.size : kBlockBytes, linear, own);
        if (index < 0) return false;
        if (!own && !Carve(blocks_[size_t(index)], r, at)) return false;
    }
    Block& b = blocks_[size_t(index)];
    out = {b.memory, at, r.size, b.map ? b.map + at : nullptr, index};
    return true;
}

// the range goes back, joined to its free neighbours; a block of its own goes whole
void Memory::Free(Allocation& a) {
    if (a.block < 0) return;
    Block& b = blocks_[size_t(a.block)];
    if (b.own) {
        vkFreeMemory(dev_, b.memory, nullptr);
        b = Block{};
        a = {};
        return;
    }
    VkDeviceSize start = a.offset;
    VkDeviceSize size = a.size;
    auto next = b.free.lower_bound(start);
    if (next != b.free.begin()) {
        auto prev = std::prev(next);
        if (prev->first + prev->second == start) {
            start = prev->first;
            size += prev->second;
            b.free.erase(prev);
        }
    }
    if (next != b.free.end() && start + size == next->first) {
        size += next->second;
        b.free.erase(next);
    }
    b.free[start] = size;
    a = {};
}

void Memory::Release() {
    for (Block& b : blocks_) {
        if (b.memory) vkFreeMemory(dev_, b.memory, nullptr);
    }
    blocks_.clear();
}

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    Allocation mem;
};

struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;    // what shaders read: the colour, or a depth image's depth
    VkImageView attach = VK_NULL_HANDLE;  // a depth image's depth and stencil as an attachment
    Allocation mem;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t w = 0;
    uint32_t h = 0;
};

// what CreateImage makes: 3D with depth over 1, a cube with six faces
struct ImageDesc {
    VkFormat format;
    uint32_t w;
    uint32_t h;
    VkImageUsageFlags usage;
    uint32_t depth = 1;
    uint32_t levels = 1;
    bool cube = false;
};

// what a frame lets go of once the GPU is past it
struct Garbage {
    std::vector<Image> images;
    std::vector<Buffer> buffers;
    std::vector<VkSampler> samplers;
};

// a piece of the frame's upload ring, or of a buffer of its own for what does not fit
struct Alloc {
    VkBuffer buffer;
    VkDeviceSize offset;
    uint8_t* cpu;
};

struct Target : TargetBase {
    Image img;
    Image fb;  // a copy read by draws that sample the target they render to
};

struct Tex {
    Image img;
    TextureDesc d;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT src_fmt = DXGI_FORMAT_UNKNOWN;  // the BC format DecodeDxt reads when decode is set
    bool decode = false;                        // CPU DXT decode: the device has no BC textures
    uint32_t levels = 1;
    uint32_t w = 0;  // as created, BC sizes rounded up to whole blocks
    uint32_t h = 0;
    uint64_t sig = 0;
    uint64_t frame = 0;
    uint64_t palette = 0;  // hash of the colours a P8 texture was decoded with
    Tex* swap = nullptr;        // the texture pack's image drawn in its place
    uint64_t pack_key = 0;      // its pack image is still loading
    uint32_t pack_gen = 0;      // texturedumper::Generation the key was taken at, 0 after new bytes
};

// a draw's four texture stages: BindStageTexturesAndTargets fills them, the constants, views and samplers read them
struct DrawTextures : StageInfo {
    VkImageView view[kStages];
    uint32_t levels[kStages];  // mip levels of the view
};

// what a draw or a pass binds: the constants at b0 and b1, views at t0 to t3, samplers at s0 to s3
struct Bindings {
    VkDescriptorBufferInfo cb[2];
    VkImageView views[kStages];
    VkSampler samplers[kStages];
};

// a sampler as a stage asks for it: filters, address modes, anisotropy, the comparison (+1, 0 for none), level range
// and the border colour, which is left zero unless an address mode reads it
struct SamplerDesc {
    uint32_t min;
    uint32_t mag;
    uint32_t mip;
    uint32_t u;
    uint32_t v;
    uint32_t w;
    uint32_t aniso;
    uint32_t compare;
    float bias;
    float min_lod;
    float max_lod;
    float border[4];
};

// a full screen pass's pipeline: its source and entry points, the target's format, its blend and the channels it
// writes; an undefined format writes depth alone
struct PassKey {
    const char* hlsl;
    const char* vs;
    const char* ps;
    VkFormat format;
    bool over = false;  // premultiplied colour over the target, which keeps its alpha
    VkColorComponentFlags mask = kAllChannels;
};

// Shrink's settings past the source and the size
struct ShrinkOptions {
    uint32_t taps = 1;
    float mul = 1;
};

// what a pipeline is made of past its shaders, the parts draws and passes differ in; gs: points drawn as quads
struct PipelineParts {
    VkShaderModule vs;
    VkShaderModule gs;
    VkShaderModule ps;
    const VkPipelineVertexInputStateCreateInfo* input;
    VkPrimitiveTopology topology;
    const VkPipelineRasterizationStateCreateInfo* raster;
    const VkPipelineDepthStencilStateCreateInfo* depth;
    const VkPipelineColorBlendAttachmentState* blend;  // null without a colour target
    VkFormat color;
    VkFormat depth_format;  // undefined without a depth target
    std::span<const VkDynamicState> dynamic;
};

// the acquire and present semaphores of a frame that is shown
struct Presenting {
    VkSemaphore acquired;
    VkSemaphore rendered;
};

constexpr VkDynamicState kPassDynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
// a draw sets its strip or list kind and, with vertex buffers, their strides
constexpr VkDynamicState kDrawDynamic[] = {
    VK_DYNAMIC_STATE_VIEWPORT,           VK_DYNAMIC_STATE_SCISSOR,
    VK_DYNAMIC_STATE_BLEND_CONSTANTS,    VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE};
// 1.1 devices without VK_EXT_extended_dynamic_state: the pipeline carries the exact topology and vertex strides
constexpr VkDynamicState kDrawDynamicCore[] = {
    VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
    VK_DYNAMIC_STATE_STENCIL_REFERENCE};
constexpr uint32_t kDrawDynamicNoVertices = uint32_t(std::size(kDrawDynamic)) - 1;

// a generic intent as the concrete layout a Vulkan 1.0/1.1 barrier understands
VkImageLayout Concrete(VkImageLayout l, bool depth) {
    if (l == kAttachment) {
        return depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    }
    if (l == kReadOnly) return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    return l;
}

// the stages and accesses an image's layout stands for, on either side of a barrier
struct Use {
    VkPipelineStageFlags stage;
    VkAccessFlags access;
};

Use UseOf(VkImageLayout l, bool depth) {
    (void)depth;
    switch (l) {
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            return {VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
            return {VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            return {VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT};
        case kCopySource: return {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT};
        case kCopyDest: return {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT};
        // undefined and present: a swap chain image's acquire semaphore is waited at colour output
        default: return {VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VkAccessFlags(0)};
    }
}

class VulkanBackend final : public Backend {
public:
    ~VulkanBackend() override;
    bool Init(uint32_t width, uint32_t height) override;
    void Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z,
               uint32_t stencil) override;
    void Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) override;
    void Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects, uint32_t dst_points,
              float src_kx, float src_ky) override;
    void Present(const Surface& front) override;
    void Sync(uint32_t data, uint32_t size) override;
    void SyncLate(uint32_t data) override;
    bool DeliverLate(uint32_t data) override;
    void RecordLate(uint32_t data) override;
    // the GPU is idle after it: every report asked for so far is written, as a title waiting on one expects
    void Flush() override {
        Submit(true);
        DeliverReports();
    }
    void SetGamma(const uint8_t* ramp) override;
    void ClearReport() override { counted_.clear(); }
    void GetReport(uint32_t report) override { reports_.push_back({report, counted_}); }
    void WaitGpuFrame(uint64_t n) override;
    bool Lost() override { return lost_; }

private:
    struct Frame {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer upload = VK_NULL_HANDLE;  // texture uploads, run before cmd
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        Buffer ring;
        uint64_t used = 0;
        uint64_t value = 0;       // the value its last submit signals
        VkFence fence = VK_NULL_HANDLE;  // fence mode only
        VkSemaphore acquired = VK_NULL_HANDLE;
        // push descriptors are the fast path; a 1.1 device without them gets ordinary sets from these pools
        std::vector<VkDescriptorPool> pools;
        size_t pool_at = 0;
        std::unordered_map<uint64_t, VkDescriptorSet> sets;
        Garbage garbage;
    };

    // Init, in order, each callee right after its caller
    bool CreateInstance();
    bool CreateSurface(HWND hwnd);
    bool PickDevice();
    bool CreateDevice();
    bool CreateLayouts();
    bool CreateFrames();
    void CreateQueries();
    void CreateDummies();
    void CreateSamplers();
    bool InitUi();
    static PFN_vkVoidFunction UiFunction(const char* name, void* self);

    // resources
    bool CreateImage(const ImageDesc& d, Image& out);
    void DestroyImage(Image& i);
    bool CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags want, Buffer& out);
    void DestroyBuffer(Buffer& b);
    void Retire(Image& i);
    void Retire(Buffer& b);
    void DestroyGarbage(Garbage& g);
    Alloc Upload(uint64_t size, uint64_t align);

    // recording
    Frame& CurrentFrame() { return frames_[frame_ % kFrames]; }
    VkCommandBuffer Cmd() { return CurrentFrame().cmd; }
    void Begin();
    void Submit(bool wait, const Presenting* p = nullptr);
    void RecycleFrame(Frame& f);
    uint64_t Completed();
    void WaitValue(uint64_t v);
    void PollFences();
    void Transition(Image& img, VkImageLayout to);
    void UploadTransition(Image& img, VkImageLayout to);
    void BeginRendering(Image* color, Image* depth);
    void EndRendering();
    // dynamic rendering is 1.3; older devices draw into a render pass and framebuffer instead
    VkRenderPass Pass(VkFormat color, VkFormat depth);
    VkFramebuffer Framebuffer(VkRenderPass pass, VkImageView color, VkImageView depth, uint32_t w, uint32_t h);
    void DropFramebuffers(VkImageView view);
    void SetViewport(float x, float y, float w, float h);
    void SetScissor(const RECT& r);
    void SetFullViewport(uint32_t w, uint32_t h);
    void SetBlitTarget(Image& dst);
    void PushBindings(const Bindings& b);
    VkDescriptorSet DescriptorSet(const Bindings& b);  // without VK_KHR_push_descriptor

    // shaders and pipelines
    ID3DBlob* Compile(const std::string& src, const char* entry, const char* profile, uint64_t& hash);
    VkShaderModule EnsureModule(uint64_t hash, ID3DBlob* code);
    VkPipeline CreateGraphicsPipeline(const PipelineParts& p);
    VkPipeline EnsurePassPipeline(const PassKey& k);
    void DrawFullScreen(VkPipeline p, const void* constants, size_t bytes, const VkImageView views[kStages]);
    void Blit(VkImageView src, const float uvrect[4], const BlitOptions& o = {});
    void ClearImage(Image& img);

    // targets
    uint64_t SizedTargetKey(uint32_t data, bool depth, uint32_t gw, uint32_t gh) const;
    Target* FindTarget(const Surface& s, bool depth);
    Target* EnsureTarget(const Surface& s, bool depth);
    void ReleaseTarget(std::unordered_map<uint64_t, Target>::iterator it);
    bool CreateTargetResource(Target& t);
    void ClearWhole(Image& img, bool depth);
    void ReleaseTargets();
    void UpdateTargetUsed(uint32_t data);
    bool TargetStale(uint32_t data) const;
    void UploadTarget(Target& t, const Surface& s);
    bool CreatePixelTexture(const std::vector<uint8_t>& px, uint32_t pitch, uint32_t w, uint32_t h, Image& out);
    VkImageView Feedback(Target& t);
    float TargetScale() const;  // host pixels per console pixel of the bound target

    // Draw, in call order, each callee right after its caller
    bool DepthCopy(const State& s);
    bool BindTargets(const State& s);
    void EnsureVertexShader(const State& s, const Assembled& a, DrawShaders& sh);
    bool BindStageTexturesAndTargets(const State& s, DrawTextures& stages);
    VkImageView BindTexture(const State& s, int stage, DrawTextures& stages);
    VkImageView BindTargetTexture(const State& s, int stage, const TextureDesc& d, Target& t, DrawTextures& stages);
    VkImageView BindGuestTexture(const State& s, int stage, const TextureDesc& d, const FormatInfo& fi,
                                 DrawTextures& stages);
    bool CreateTexture(Tex& tx, const TextureDesc& d, const FormatInfo& fi, uint64_t key);
    void UploadTexture(Tex& tx, const TextureDesc& d, const uint8_t* p, const uint32_t* colours);
    void UploadTextureLevel(Tex& tx, uint32_t f, uint32_t l, const std::vector<uint8_t>& px, uint32_t pitch);
    void LatchPackKey(Tex& tx, const TextureDesc& d, const FormatInfo& fi, const uint32_t* colours);
    void LatchPackImage(Tex& tx);
    void CreatePackTexture(Tex& r, const texturedumper::Image& img);
    void ReleasePackTextures();
    void EnsurePixelShader(const PixelKey& pk, DrawShaders& sh);
    void BuildPipelineKey(const State& s, const Assembled& a, uint64_t vh, uint64_t ph, PsoKey& k);
    VkPipeline EnsurePipeline(const PsoKey& k, ID3DBlob* vs, ID3DBlob* ps);
    VkPipeline CreatePipeline(const PsoKey& k, ID3DBlob* vs, ID3DBlob* ps);
    VkShaderModule EnsurePointShader(bool sprite);
    bool UploadConstants(const State& s, const DrawShaders& sh, const PsoKey& k, const DrawTextures& stages,
                         GuestExtent size, DrawConstants& c, Bindings& b);
    void SetTextureViewsAndSamplers(const State& s, const Assembled& a, const DrawTextures& stages, Bindings& b);
    VkSampler EnsureSampler(const SamplerDesc& d);
    void SetViewportScissor(const State& s, uint32_t gw);
    void SetBlendFactorStencilRef(const State& s);
    void CaptureTextures(const State& s, const DrawTextures& stages);
    void DrawGeometry(const Assembled& a);

    // visibility tests
    uint32_t BeginCountedDraw(const State& s);
    void EndCountedDraw(uint32_t query);
    float SamplesPerPixel() const;
    void DeliverReports();

    // Clear's arguments past the state
    struct ClearArgs {
        uint32_t count;
        const uint8_t* rects;
        uint32_t flags;
        uint32_t color;
        float z;
        uint32_t stencil;
    };
    void ClearTarget(Target& t, const State& s, const ClearArgs& c, std::vector<RECT>& rs);
    void ClearChannels(Target& t, const float col[4], uint8_t mask, const std::vector<VkClearRect>& cr);
    // Copy's guest lists: count src_rects, dst_points 0 or one per rect
    struct CopyList {
        uint32_t count;
        uint32_t src_rects;
        uint32_t dst_points;
        float kx = 1, ky = 1;  // Copy's src_kx, src_ky
    };
    void CopyByDraw(Target& src_t, Target& dst_t, const CopyList& l);
    void CopyByRegion(Target& src_t, Target& dst_t, const CopyList& l);

    // Present, in call order, each callee right after its caller
    void FinishCapture(const Surface& front);
    void DetectHdr();
    void ResizeSwap();
    bool CreateSwapChain(uint32_t w, uint32_t h, bool vsync, bool hdr);
    VkPresentModeKHR PresentMode(bool vsync);
    void DestroySwapImages();
    void UploadGammaRamp();
    bool Acquire(VkSemaphore acquired, uint32_t& index);
    void DrawFrame(Target* t, uint32_t index);
    bool EnsureOutTargets();
    void DrawHdr10Frame(Target* t, Image& bb);
    void BlitFrame(Target& t);
    void RenderUi();
    void PresentImage(uint32_t index);
    void ResetFrame();
    void ReleaseOldTextures();
    void CountFps();
    void ApplySettings();

    // reading targets back
    bool Shrink(Image& src, Image& down, uint32_t w, uint32_t h, const ShrinkOptions& o);
    Image* PrepareCopySource(Target& t, Image& down);
    void CopyToBuffer(Image& src, const Buffer& b, uint32_t w, uint32_t h);
    bool ReadBack(Image& src, uint32_t w, uint32_t h, std::vector<uint8_t>& out);
    struct Late;
    void ResetLate(Late& l, const Target& t);
    void RecordLateCopy(Late& l, uint32_t slot, Image& src);

    // F3 capture: an image CapSave shrinks to w x h and writes, colour times mul
    void CapSave(Image& src, uint32_t w, uint32_t h, float mul, const char* name);
    void CapSave(Target& t, const char* name);
    void CapStep(const Surface& rt);

    VkInstance instance_ = VK_NULL_HANDLE;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props_{};
    uint32_t family_ = 0;
    VkDevice device_ = VK_NULL_HANDLE;
    bool device_ready_ = false;  // every device function loaded
    bool started_ = false;       // Init succeeded
    VkQueue queue_ = VK_NULL_HANDLE;
    Memory memory_;
    // optional features the device has
    bool aniso_ = false;
    bool wireframe_ = false;
    bool robust_ = false;
    bool custom_border_ = false;
    bool precise_ = false;  // occlusion queries count samples, not just whether any passed
    uint32_t custom_borders_ = 0;
    uint32_t custom_borders_max_ = 0;
    bool depth_linear_ = false;  // depth compares filter
    VkDeviceSize ubo_align_ = 256;

    // Core 1.3 features become fallbacks on a 1.1 device; XBE_VULKAN_FORCE_1_1 forces every one for testing.
    bool dynamic_ = false;    // dynamic rendering, else a render pass
    bool timeline_ok_ = false;  // timeline semaphores, else a fence per frame
    bool bc_ = true;          // BC textures, else CPU DXT decode
    bool push_ = false;       // push descriptors, else an ordinary descriptor set
    bool ext_dyn_ = false;    // extended dynamic state, else topology and strides in the pipeline
    bool force11_ = false;
    uint32_t api_ = VK_API_VERSION_1_1;
    VkFormat depth_vk_ = kDepthVk;
    uint64_t completed_ = 0;  // fence mode: the last submit its fence reported done

    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;

    std::unordered_map<uint64_t, VkRenderPass> passes_;  // by colour and depth format
    struct CachedFramebuffer {
        VkImageView color;
        VkImageView depth;
        VkFramebuffer fb;
    };
    std::unordered_map<uint64_t, CachedFramebuffer> framebuffers_;

    Frame frames_[kFrames];
    uint64_t frame_ = 0;
    VkSemaphore timeline_ = VK_NULL_HANDLE;
    uint64_t value_ = 0;  // the last value a submit signals
    std::atomic<bool> lost_{false};
    std::atomic<uint64_t> present_value_[kFrames + 1] = {};  // by presents_, for WaitGpuFrame

    // the open render pass instance
    bool rendering_ = false;
    Image* open_color_ = nullptr;
    Image* open_depth_ = nullptr;
    bool attachments_written_ = false;  // an instance ended since the last barrier over attachment writes

    bool colorspace_ext_ = false;  // the instance can ask swap chains for HDR10
    // Windows HDR on the window's display: the swap chain is HDR10, SDR encoded as Windows shows it, rather than left
    // to the driver, whose SDR shows darker than Direct3D's
    ComPtr<IDXGIFactory4> factory_;
    HMONITOR hdr_mon_ = nullptr;
    bool hdr_display_ = false;
    bool hdr_want_ = false;  // the swap chain was made for a display with Windows HDR on
    bool hdr_out_ = false;   // the swap chain is HDR10
    float paper_nits_ = kDefaultPaperNits;
    Image out_[2];  // the frame and the panel, each drawn alone before they go out together

    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    std::vector<Image> swap_images_;
    std::vector<VkSemaphore> rendered_;  // per swap chain image, waited by its present
    uint32_t bb_w_ = 0;
    uint32_t bb_h_ = 0;
    bool vsync_ = true;
    bool swap_stale_ = false;  // out of date or suboptimal: made again at the next present
    bool minimized_ = false;
    VkDescriptorPool ui_pool_ = VK_NULL_HANDLE;
    bool ui_ready_ = false;

    // a stage without a texture reads zero from one of its kind
    Image dummy_[4];  // by TexKind, none as 2D
    VkSampler linear_ = VK_NULL_HANDLE;
    VkSampler point_ = VK_NULL_HANDLE;
    Image lut_;
    uint8_t ramp_[768] = {};
    bool ramp_dirty_ = false;
    bool gamma_ = false;

    std::unordered_map<uint64_t, ComPtr<ID3DBlob>> blobs_;
    std::unordered_map<uint64_t, uint64_t> shader_src_;  // vertex and pixel program keys to source hash
    std::unordered_map<uint64_t, VkShaderModule> modules_;  // by source hash
    VkShaderModule point_gs_[2] = {};  // PointHlsl, SpriteHlsl
    std::unordered_map<uint64_t, VkPipeline> pipelines_;
    std::unordered_map<uint64_t, VkPipeline> pass_pipelines_;  // null when a pass's shaders failed
    std::unordered_map<uint64_t, VkSampler> samplers_;

    std::unordered_map<uint64_t, Target> targets_;
    std::unordered_map<uint32_t, uint64_t> target_used_;  // target address to the frame it was last used
    std::array<UsedTarget, 4> recent_used_{};
    uint32_t recent_used_next_ = 0;
    std::unordered_map<uint64_t, Tex> textures_;  // by data address, a P8 texture's with its palette's above
    std::unordered_map<uint64_t, Tex> pack_textures_;  // texture pack images by key, kept for the run
    Target* bound_rt_ = nullptr;
    Target* bound_ds_ = nullptr;
    Target* draw_rt_ = nullptr;  // the draw's targets, the bound ones go when a texture's target is made again
    Target* draw_ds_ = nullptr;
    uint32_t guest_w_ = 640;
    uint32_t guest_h_ = 480;
    float scale_ = 1.0f;

    // surfaces locked without a wait: copies in flight, the newest finished one goes to guest memory
    struct Late {
        Buffer rb[kFrames];
        uint64_t value[kFrames] = {};
        uint64_t frame[kFrames] = {};
        uint64_t delivered = 0;
        Image down;
        uint32_t gw = 0;
        uint32_t gh = 0;
        uint32_t next = 0;
    };
    std::unordered_map<uint32_t, Late> late_;
    std::mutex late_lock_;                    // DeliverLate runs on the title's thread
    std::atomic<uint64_t> presents_seen_{0};  // presents_ for DeliverLate

    // visibility tests: an occlusion query per counted draw, summed into report memory once the GPU is done
    struct Query {
        uint32_t index;
        float samples_per_pixel;  // host samples one console pixel covers
    };
    struct Report {
        uint32_t va;
        std::vector<Query> queries;
    };
    VkQueryPool query_pool_ = VK_NULL_HANDLE;
    std::vector<uint64_t> query_value_ = std::vector<uint64_t>(kQueries);  // the submit that last ran each
    uint32_t query_next_ = 0;
    std::vector<Query> counted_;  // since the last ClearReport
    std::deque<Report> reports_;

    CaptureLog cap_;
    // a texture a captured draw read, by its textures_ key: saved as the frame ends
    struct CapTex {
        uint64_t key;
        uint32_t data;
        uint32_t w;
        uint32_t h;
    };
    std::vector<CapTex> cap_tex_;

    Assembled asm_;  // kept between draws for its buffers
    uint64_t presents_ = 0;
    double fps_ = 0;
    std::chrono::steady_clock::time_point fps_t_ = std::chrono::steady_clock::now();
    uint64_t fps_n_ = 0;
};

bool VulkanBackend::Init(uint32_t width, uint32_t height) {
    g_reversed_depth = true;
    guest_w_ = width;
    guest_h_ = height;
    HWND hwnd = static_cast<HWND>(app::Window());
    if (!LoadVulkan()) {
        LOGE("vulkan: vulkan-1.dll not found");
        return false;
    }
    if (!CreateInstance() || !CreateSurface(hwnd) || !PickDevice() || !CreateDevice()) return false;
    memory_.Init(physical_, device_);
    if (!CreateLayouts() || !CreateFrames()) return false;
    // a minimized window gets its swap chain once it is back
    RECT rc;
    GetClientRect(hwnd, &rc);
    uint32_t w = uint32_t(std::max<LONG>(rc.right - rc.left, 1));
    uint32_t h = uint32_t(std::max<LONG>(rc.bottom - rc.top, 1));
    DetectHdr();
    if (!CreateSwapChain(w, h, app::Get().vsync, hdr_display_) && !minimized_) return false;
    Begin();
    CreateQueries();
    CreateDummies();
    CreateSamplers();
    if (!InitUi()) return false;
    scale_ = app::RenderScale(guest_h_);
    texturedumper::Update();
    LOGR("vulkan: %ux%u guest, %ux%u window, render scale %.3f", width, height, bb_w_, bb_h_, scale_);
    started_ = true;
    g_started++;
    return true;
}

// another renderer may take the window next: the GPU finishes, the swap chain and the surface go
VulkanBackend::~VulkanBackend() {
    if (started_) g_started--;
    if (device_ && device_ready_) {
        vkDeviceWaitIdle(device_);
        if (ui_ready_) {
            std::lock_guard lock(app::UiLock());
            ImGui_ImplVulkan_Shutdown();
        }
        DestroySwapImages();
        if (swapchain_) vkDestroySwapchainKHR(device_, swapchain_, nullptr);
        for (auto& [key, t] : targets_) {
            DestroyImage(t.img);
            DestroyImage(t.fb);
        }
        for (auto& [key, tx] : textures_) DestroyImage(tx.img);
        for (auto& [key, tx] : pack_textures_) DestroyImage(tx.img);
        for (auto& [data, l] : late_) {
            for (Buffer& b : l.rb) DestroyBuffer(b);
            DestroyImage(l.down);
        }
        for (Frame& f : frames_) {
            DestroyGarbage(f.garbage);
            DestroyBuffer(f.ring);
            vkDestroyCommandPool(device_, f.pool, nullptr);
            vkDestroySemaphore(device_, f.acquired, nullptr);
            if (f.fence) vkDestroyFence(device_, f.fence, nullptr);
            for (VkDescriptorPool p : f.pools) vkDestroyDescriptorPool(device_, p, nullptr);
        }
        if (timeline_) vkDestroySemaphore(device_, timeline_, nullptr);
        vkDestroyQueryPool(device_, query_pool_, nullptr);
        for (auto& [h, p] : pipelines_) vkDestroyPipeline(device_, p, nullptr);
        for (auto& [h, p] : pass_pipelines_) vkDestroyPipeline(device_, p, nullptr);
        for (auto& [h, fb] : framebuffers_) vkDestroyFramebuffer(device_, fb.fb, nullptr);
        for (auto& [h, rp] : passes_) vkDestroyRenderPass(device_, rp, nullptr);
        for (auto& [h, m] : modules_) vkDestroyShaderModule(device_, m, nullptr);
        for (auto& [h, s] : samplers_) vkDestroySampler(device_, s, nullptr);
        vkDestroySampler(device_, linear_, nullptr);
        vkDestroySampler(device_, point_, nullptr);
        for (Image& d : dummy_) DestroyImage(d);
        DestroyImage(lut_);
        for (Image& i : out_) DestroyImage(i);
        vkDestroyDescriptorPool(device_, ui_pool_, nullptr);
        vkDestroyPipelineLayout(device_, layout_, nullptr);
        vkDestroyDescriptorSetLayout(device_, set_layout_, nullptr);
        memory_.Release();
    }
    if (device_ && vkDestroyDevice) vkDestroyDevice(device_, nullptr);
    if (surface_) vkDestroySurfaceKHR(instance_, surface_, nullptr);
    if (instance_) vkDestroyInstance(instance_, nullptr);
}

bool VulkanBackend::CreateInstance() {
    if (const char* force = std::getenv("XBE_VULKAN_FORCE_1_1")) force11_ = force[0] != 0 && force[0] != '0';
    uint32_t version = 0;
    vkEnumerateInstanceVersion(&version);
    if (version < VK_API_VERSION_1_1) {
        LOGE("vulkan: version %u.%u, 1.1 is needed", VK_API_VERSION_MAJOR(version), VK_API_VERSION_MINOR(version));
        return false;
    }
    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.pApplicationName = app::kGame.log;
    // Ask for 1.3 where the loader has it; a 1.1 device still gets a valid instance and its own device.
    ai.apiVersion = force11_ ? VK_API_VERSION_1_1
                             : std::min<uint32_t>(std::max<uint32_t>(version, VK_API_VERSION_1_1), VK_API_VERSION_1_3);
    std::vector<const char*> extensions = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
    uint32_t n = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> available(n);
    vkEnumerateInstanceExtensionProperties(nullptr, &n, available.data());
    colorspace_ext_ = HasExtension(available, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
    if (colorspace_ext_) extensions.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ci.pApplicationInfo = &ai;
    ci.enabledExtensionCount = uint32_t(extensions.size());
    ci.ppEnabledExtensionNames = extensions.data();
    if (vkCreateInstance(&ci, nullptr, &instance_) != VK_SUCCESS) {
        instance_ = VK_NULL_HANDLE;
        LOGE("vulkan: no instance");
        return false;
    }
    LoadInstanceFunctions(instance_);
    return true;
}

bool VulkanBackend::CreateSurface(HWND hwnd) {
    VkWin32SurfaceCreateInfoKHR si{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    si.hinstance = GetModuleHandleW(nullptr);
    si.hwnd = hwnd;
    if (vkCreateWin32SurfaceKHR(instance_, &si, nullptr, &surface_) != VK_SUCCESS) {
        surface_ = VK_NULL_HANDLE;
        LOGE("vulkan: no surface for the window");
        return false;
    }
    return true;
}

// a graphics queue family that presents to the surface, -1 without one
int PresentingFamily(VkPhysicalDevice pd, VkSurfaceKHR surface) {
    uint32_t n = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, nullptr);
    std::vector<VkQueueFamilyProperties> families(n);
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, families.data());
    for (uint32_t i = 0; i < n; i++) {
        VkBool32 present = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(pd, i, surface, &present);
        if ((families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) return int(i);
    }
    return -1;
}

// What every device needs: Vulkan 1.1, a swap chain, geometry shaders for points, and a sampled stencilled
// depth. Dynamic rendering, timeline semaphores, BC textures, push descriptors and extended dynamic state are all
// optional; the renderer takes its 1.1 fallback for each one the device lacks.
bool Usable(VkPhysicalDevice pd, const VkPhysicalDeviceProperties& p) {
    if (p.apiVersion < VK_API_VERSION_1_1) return false;
    uint32_t n = 0;
    vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> ext(n);
    vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, ext.data());
    if (!HasExtension(ext, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) return false;
    constexpr VkFormatFeatureFlags depth_need =
        VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    bool depth_ok = false;
    for (VkFormat f : {kDepthVk, kDepthFallback}) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(pd, f, &fp);
        depth_ok |= (fp.optimalTilingFeatures & depth_need) == depth_need;
    }
    if (!depth_ok) return false;
    VkPhysicalDeviceFeatures2 f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    vkGetPhysicalDeviceFeatures2(pd, &f);
    return f.features.geometryShader;
}

// the dedicated GPU first on hybrid laptops, as Direct3D asks for the high performance one
int DeviceRank(VkPhysicalDeviceType t) {
    switch (t) {
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return 3;
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 2;
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return 1;
        default: return 0;
    }
}

bool VulkanBackend::PickDevice() {
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(instance_, &n, nullptr);
    std::vector<VkPhysicalDevice> devices(n);
    vkEnumeratePhysicalDevices(instance_, &n, devices.data());
    int best_rank = -1;
    for (VkPhysicalDevice pd : devices) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd, &p);
        int family = PresentingFamily(pd, surface_);
        bool usable = family >= 0 && Usable(pd, p);
        LOGR("Vulkan device: %s, Vulkan %u.%u%s", p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion),
             VK_API_VERSION_MINOR(p.apiVersion), usable ? "" : ", lacks what the renderer needs");
        if (!usable || DeviceRank(p.deviceType) <= best_rank) continue;
        best_rank = DeviceRank(p.deviceType);
        physical_ = pd;
        props_ = p;
        family_ = uint32_t(family);
    }
    if (!physical_) {
        LOGE("vulkan: no Vulkan 1.1 device with a swap chain, geometry shaders and a sampled depth");
        return false;
    }

    uint32_t en = 0;
    vkEnumerateDeviceExtensionProperties(physical_, nullptr, &en, nullptr);
    std::vector<VkExtensionProperties> ext(en);
    vkEnumerateDeviceExtensionProperties(physical_, nullptr, &en, ext.data());
    bool has_dr = HasExtension(ext, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
    bool has_tl = HasExtension(ext, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
    bool has_ed = HasExtension(ext, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
    bool has_push = HasExtension(ext, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);

    uint32_t api = std::min<uint32_t>(props_.apiVersion, VK_API_VERSION_1_3);
    VkPhysicalDeviceTimelineSemaphoreFeatures ts{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES};
    VkPhysicalDeviceDynamicRenderingFeatures dr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES};
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT ed{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
    void* tail = nullptr;
    if (has_ed) {
        ed.pNext = tail;
        tail = &ed;
    }
    if (has_tl || api >= VK_API_VERSION_1_2) {
        ts.pNext = tail;
        tail = &ts;
    }
    if (has_dr || api >= VK_API_VERSION_1_3) {
        dr.pNext = tail;
        tail = &dr;
    }
    VkPhysicalDeviceFeatures2 f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, tail};
    vkGetPhysicalDeviceFeatures2(physical_, &f);
    dynamic_ = !force11_ && (api >= VK_API_VERSION_1_3 || (has_dr && dr.dynamicRendering));
    timeline_ok_ = !force11_ && (api >= VK_API_VERSION_1_2 || (has_tl && ts.timelineSemaphore));
    // The EXT feature struct is only valid with its extension enabled, on 1.3 too; without it, bake the state.
    ext_dyn_ = !force11_ && has_ed && ed.extendedDynamicState;
    push_ = !force11_ && has_push;
    bc_ = !force11_ && f.features.textureCompressionBC;
    api_ = api;

    LOGR("Vulkan adapter: %s, driver %08X, %u.%u", props_.deviceName, props_.driverVersion,
         VK_API_VERSION_MAJOR(api), VK_API_VERSION_MINOR(api));
    LOGR("Vulkan path: %s rendering, %s, %s textures, %s, %s",
         dynamic_ ? "dynamic" : "render pass", timeline_ok_ ? "timeline semaphores" : "fences",
         bc_ ? "GPU BC" : "CPU DXT", push_ ? "push descriptors" : "descriptor sets",
         ext_dyn_ ? "extended dynamic state" : "baked dynamic state");

    ubo_align_ = std::max<VkDeviceSize>(props_.limits.minUniformBufferOffsetAlignment, 16);
    constexpr VkFormatFeatureFlags depth_need =
        VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    depth_vk_ = kDepthVk;
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(physical_, depth_vk_, &fp);
    if ((fp.optimalTilingFeatures & depth_need) != depth_need) {
        depth_vk_ = kDepthFallback;
        vkGetPhysicalDeviceFormatProperties(physical_, depth_vk_, &fp);
    }
    depth_linear_ = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
    return true;
}

bool VulkanBackend::CreateDevice() {
    uint32_t n = 0;
    vkEnumerateDeviceExtensionProperties(physical_, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> ext(n);
    vkEnumerateDeviceExtensionProperties(physical_, nullptr, &n, ext.data());
    // Direct3D's border colours are any colour: the extension where the device has it
    bool has_border = HasExtension(ext, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    VkPhysicalDeviceCustomBorderColorFeaturesEXT border{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 has{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    if (has_border) has.pNext = &border;
    vkGetPhysicalDeviceFeatures2(physical_, &has);
    custom_border_ = has_border && border.customBorderColors && border.customBorderColorWithoutFormat;
    if (custom_border_) {
        VkPhysicalDeviceCustomBorderColorPropertiesEXT bp{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &bp};
        vkGetPhysicalDeviceProperties2(physical_, &p2);
        custom_borders_max_ = bp.maxCustomBorderColorSamplers;
    }
    aniso_ = has.features.samplerAnisotropy;
    wireframe_ = has.features.fillModeNonSolid;
    robust_ = has.features.robustBufferAccess;
    precise_ = has.features.occlusionQueryPrecise;

    std::vector<const char*> names = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    if (push_) names.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    if (dynamic_ && api_ < VK_API_VERSION_1_3) {
        names.push_back(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
        names.push_back(VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME);
        names.push_back(VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME);
    }
    if (timeline_ok_ && api_ < VK_API_VERSION_1_2) names.push_back(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
    if (ext_dyn_) names.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
    if (custom_border_) names.push_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);

    VkPhysicalDeviceTimelineSemaphoreFeatures ts{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES};
    VkPhysicalDeviceDynamicRenderingFeatures dr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES};
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT ed{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT want_border{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    void* next = nullptr;
    if (custom_border_) {
        want_border.customBorderColors = want_border.customBorderColorWithoutFormat = VK_TRUE;
        want_border.pNext = next;
        next = &want_border;
    }
    if (ext_dyn_) {
        ed.extendedDynamicState = VK_TRUE;
        ed.pNext = next;
        next = &ed;
    }
    if (timeline_ok_) {
        ts.timelineSemaphore = VK_TRUE;
        ts.pNext = next;
        next = &ts;
    }
    if (dynamic_) {
        dr.dynamicRendering = VK_TRUE;
        dr.pNext = next;
        next = &dr;
    }
    VkPhysicalDeviceFeatures2 want{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, next};
    VkPhysicalDeviceFeatures& f = want.features;
    f.textureCompressionBC = bc_ ? VK_TRUE : VK_FALSE;
    f.geometryShader = VK_TRUE;
    f.samplerAnisotropy = aniso_;
    f.fillModeNonSolid = wireframe_;
    // vertices past a buffer's end read zero, as Direct3D's do
    f.robustBufferAccess = robust_;
    f.occlusionQueryPrecise = precise_;

    float priority = 1.0f;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = family_;
    qi.queueCount = 1;
    qi.pQueuePriorities = &priority;
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &want};
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    di.enabledExtensionCount = uint32_t(names.size());
    di.ppEnabledExtensionNames = names.data();
    if (vkCreateDevice(physical_, &di, nullptr, &device_) != VK_SUCCESS) {
        device_ = VK_NULL_HANDLE;
        LOGE("vulkan: no device");
        return false;
    }
    if (const char* missing = LoadDeviceFunctions(device_)) {
        LOGE("vulkan: the driver lacks %s", missing);
        return false;
    }
    // Optional entry points can still be missing despite an advertised extension: take the fallback, not a failure.
    if (dynamic_ && !vkCmdBeginRendering) {
        LOGR("vulkan: no vkCmdBeginRendering, using render passes");
        dynamic_ = false;
    }
    if (timeline_ok_ && (!vkWaitSemaphores || !vkGetSemaphoreCounterValue)) {
        LOGR("vulkan: no timeline semaphore entry points, using fences");
        timeline_ok_ = false;
    }
    if (ext_dyn_ && (!vkCmdSetPrimitiveTopology || !vkCmdBindVertexBuffers2)) {
        LOGR("vulkan: no extended dynamic state entry points, using baked pipelines");
        ext_dyn_ = false;
    }
    if (push_ && !vkCmdPushDescriptorSetKHR) {
        LOGR("vulkan: no push descriptors, using descriptor sets");
        push_ = false;
    }
    device_ready_ = true;
    vkGetDeviceQueue(device_, family_, 0, &queue_);
    LOGR("Vulkan features: anisotropy %d, wireframe %d, robust buffers %d, border colours %d, depth filter %d, "
         "precise queries %d", aniso_, wireframe_, robust_, custom_border_, depth_linear_, precise_);
    return true;
}

// one push descriptor set: the constants at b0 and b1, then the views and the samplers at their shifted bindings
bool VulkanBackend::CreateLayouts() {
    VkDescriptorSetLayoutBinding b[2 + 2 * kStages] = {};
    constexpr VkShaderStageFlags all = VK_SHADER_STAGE_ALL_GRAPHICS;
    for (uint32_t i = 0; i < 2; i++) b[i] = {i, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, all, nullptr};
    for (uint32_t i = 0; i < kStages; i++) {
        b[2 + i] = {kSpirvTextureBinding + i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, all, nullptr};
        b[2 + kStages + i] = {kSpirvSamplerBinding + i, VK_DESCRIPTOR_TYPE_SAMPLER, 1, all, nullptr};
    }
    VkDescriptorSetLayoutCreateInfo si{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    si.flags = push_ ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0;
    si.bindingCount = uint32_t(std::size(b));
    si.pBindings = b;
    if (vkCreateDescriptorSetLayout(device_, &si, nullptr, &set_layout_) != VK_SUCCESS) return false;
    VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    li.setLayoutCount = 1;
    li.pSetLayouts = &set_layout_;
    return vkCreatePipelineLayout(device_, &li, nullptr, &layout_) == VK_SUCCESS;
}

bool VulkanBackend::CreateFrames() {
    for (Frame& f : frames_) {
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.queueFamilyIndex = family_;
        if (vkCreateCommandPool(device_, &pi, nullptr, &f.pool) != VK_SUCCESS) return false;
        VkCommandBuffer cbs[2];
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = f.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 2;
        if (vkAllocateCommandBuffers(device_, &ai, cbs) != VK_SUCCESS) return false;
        f.upload = cbs[0];
        f.cmd = cbs[1];
        if (!CreateBuffer(kUploadSize, kRingUsage, kHostWrite, f.ring)) return false;
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (vkCreateSemaphore(device_, &si, nullptr, &f.acquired) != VK_SUCCESS) return false;
        if (!timeline_ok_) {
            VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if (vkCreateFence(device_, &fi, nullptr, &f.fence) != VK_SUCCESS) return false;
        }
    }
    if (!timeline_ok_) return true;
    VkSemaphoreTypeCreateInfo ti{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &ti};
    return vkCreateSemaphore(device_, &si, nullptr, &timeline_) == VK_SUCCESS;
}

// without one visibility tests stay pending, as they do on a renderer that has none
void VulkanBackend::CreateQueries() {
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_OCCLUSION;
    qi.queryCount = kQueries;
    if (vkCreateQueryPool(device_, &qi, nullptr, &query_pool_) == VK_SUCCESS) return;
    query_pool_ = VK_NULL_HANDLE;
    LOGE("vulkan: no occlusion queries, visibility tests stay pending");
}

// zero filled stand ins for missing stages, and the gamma lookup, cleared until the first ramp
void VulkanBackend::CreateDummies() {
    ImageDesc d2{VK_FORMAT_B8G8R8A8_UNORM, 1, 1, kTextureUsage};
    ImageDesc d3 = d2;
    d3.depth = 2;
    ImageDesc cube = d2;
    cube.cube = true;
    ImageDesc lut{VK_FORMAT_B8G8R8A8_UNORM, 256, 1, kTextureUsage};
    CreateImage(d2, dummy_[kTexNone]);
    CreateImage(d2, dummy_[kTex2D]);
    CreateImage(d3, dummy_[kTex3D]);
    CreateImage(cube, dummy_[kTexCube]);
    CreateImage(lut, lut_);
    VkClearColorValue zero{};
    VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    for (Image* img : {&dummy_[0], &dummy_[1], &dummy_[2], &dummy_[3], &lut_}) {
        if (!img->image) continue;
        UploadTransition(*img, kCopyDest);
        vkCmdClearColorImage(CurrentFrame().upload, img->image, kCopyDest, &zero, 1, &all);
        UploadTransition(*img, kReadOnly);
    }
}

// the full screen passes' clamp samplers: linear at slot 0, point after
void VulkanBackend::CreateSamplers() {
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = VK_LOD_CLAMP_NONE;
    vkCreateSampler(device_, &si, nullptr, &linear_);
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    vkCreateSampler(device_, &si, nullptr, &point_);
}

// Vulkan 1.3 names the KHR dynamic rendering functions ImGui asks for without their suffix
PFN_vkVoidFunction VulkanBackend::UiFunction(const char* name, void* self) {
    auto* b = static_cast<VulkanBackend*>(self);
    PFN_vkVoidFunction f = vkGetDeviceProcAddr(b->device_, name);
    if (!f) f = vkGetInstanceProcAddr(b->instance_, name);
    std::string_view n(name);
    if (!f && n.ends_with("KHR")) f = vkGetDeviceProcAddr(b->device_, std::string(n.substr(0, n.size() - 3)).c_str());
    return f;
}

bool VulkanBackend::InitUi() {
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    pi.maxSets = 8;
    pi.poolSizeCount = 1;
    pi.pPoolSizes = &ps;
    if (vkCreateDescriptorPool(device_, &pi, nullptr, &ui_pool_) != VK_SUCCESS) return false;
    ImGui_ImplVulkan_InitInfo ii{};
    ii.Instance = instance_;
    ii.PhysicalDevice = physical_;
    ii.Device = device_;
    ii.QueueFamily = family_;
    ii.Queue = queue_;
    ii.DescriptorPool = ui_pool_;
    ii.MinImageCount = 2;
    ii.ImageCount = kFrames;
    ii.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    ii.UseDynamicRendering = dynamic_;
    if (dynamic_) {
        ii.PipelineRenderingCreateInfo = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        ii.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
        ii.PipelineRenderingCreateInfo.pColorAttachmentFormats = &kSwapFormat;
    } else {
        ii.RenderPass = Pass(kSwapFormat, VK_FORMAT_UNDEFINED);
    }
    std::lock_guard lock(app::UiLock());
    if (!ImGui_ImplVulkan_LoadFunctions(UiFunction, this) || !ImGui_ImplVulkan_Init(&ii)) {
        LOGE("vulkan: the overlay could not be set up");
        return false;
    }
    ui_ready_ = true;
    return true;
}

bool VulkanBackend::CreateImage(const ImageDesc& d, Image& out) {
    out = {};
    bool depth = d.format == depth_vk_;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.flags = d.cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    ci.imageType = d.depth > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ci.format = d.format;
    ci.extent = {d.w, d.h, d.depth};
    ci.mipLevels = d.levels;
    ci.arrayLayers = d.cube ? 6 : 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = d.usage;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(device_, &ci, nullptr, &out.image) != VK_SUCCESS) {
        out.image = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(device_, out.image, &req);
    bool bound = memory_.Allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false, out.mem) &&
                 vkBindImageMemory(device_, out.image, out.mem.memory, out.mem.offset) == VK_SUCCESS;
    out.format = d.format;
    out.aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    out.w = d.w;
    out.h = d.h;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = out.image;
    vi.viewType = d.depth > 1 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    if (d.cube) vi.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
    vi.format = d.format;
    VkImageAspectFlags read = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange = {read, 0, d.levels, 0, ci.arrayLayers};
    bool viewed = bound && vkCreateImageView(device_, &vi, nullptr, &out.view) == VK_SUCCESS;
    if (viewed && depth) {
        vi.subresourceRange.aspectMask = out.aspect;
        viewed = vkCreateImageView(device_, &vi, nullptr, &out.attach) == VK_SUCCESS;
    }
    if (!viewed) {
        DestroyImage(out);
        return false;
    }
    return true;
}

void VulkanBackend::DestroyImage(Image& i) {
    DropFramebuffers(i.view);
    DropFramebuffers(i.attach);
    if (i.view) vkDestroyImageView(device_, i.view, nullptr);
    if (i.attach) vkDestroyImageView(device_, i.attach, nullptr);
    if (i.image) vkDestroyImage(device_, i.image, nullptr);
    memory_.Free(i.mem);
    i = {};
}

// host memory that reads back prefers the CPU's cache
bool VulkanBackend::CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags want,
                                 Buffer& out) {
    out = {};
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = std::max<VkDeviceSize>(size, 4);
    bi.usage = usage;
    if (vkCreateBuffer(device_, &bi, nullptr, &out.buffer) != VK_SUCCESS) {
        out.buffer = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device_, out.buffer, &req);
    constexpr VkMemoryPropertyFlags cached = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    bool allocated = memory_.Allocate(req, want, true, out.mem) ||
                     ((want & cached) && memory_.Allocate(req, want & ~cached, true, out.mem));
    if (!allocated || vkBindBufferMemory(device_, out.buffer, out.mem.memory, out.mem.offset) != VK_SUCCESS) {
        DestroyBuffer(out);
        return false;
    }
    return true;
}

void VulkanBackend::DestroyBuffer(Buffer& b) {
    if (b.buffer) vkDestroyBuffer(device_, b.buffer, nullptr);
    memory_.Free(b.mem);
    b = {};
}

// freed once the GPU is past the frame that may still use it; an instance drawing to it ends first, as the Image
// that held it may hold another next
void VulkanBackend::Retire(Image& i) {
    if (open_color_ == &i || open_depth_ == &i) EndRendering();
    if (i.image) CurrentFrame().garbage.images.push_back(i);
    i = {};
}

void VulkanBackend::Retire(Buffer& b) {
    if (b.buffer) CurrentFrame().garbage.buffers.push_back(b);
    b = {};
}

void VulkanBackend::DestroyGarbage(Garbage& g) {
    for (Image& i : g.images) DestroyImage(i);
    for (Buffer& b : g.buffers) DestroyBuffer(b);
    for (VkSampler s : g.samplers) vkDestroySampler(device_, s, nullptr);
    g = {};
}

Alloc VulkanBackend::Upload(uint64_t size, uint64_t align) {
    g_perf.upload += size;
    Frame& f = CurrentFrame();
    uint64_t o = (f.used + align - 1) & ~(align - 1);
    if (o + size <= kUploadSize) {
        f.used = o + size;
        return {f.ring.buffer, o, f.ring.mem.map + o};
    }
    // too big for the ring: a buffer of its own, released with the frame
    g_perf.overflow++;
    Buffer b;
    if (!CreateBuffer(size, kRingUsage, kHostWrite, b)) {
        LOGE("vulkan: no %llu byte upload buffer", (unsigned long long)size);
        return {VK_NULL_HANDLE, 0, nullptr};
    }
    f.garbage.buffers.push_back(b);
    return {b.buffer, 0, b.mem.map};
}

void VulkanBackend::Begin() {
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(CurrentFrame().upload, &bi);
    vkBeginCommandBuffer(CurrentFrame().cmd, &bi);
}

// the uploads, then the frame's commands; p: the frame goes to the swap chain image it acquired
void VulkanBackend::Submit(bool wait, const Presenting* p) {
    EndRendering();
    Frame& f = CurrentFrame();
    vkEndCommandBuffer(f.upload);
    vkEndCommandBuffer(f.cmd);
    VkSemaphore signals[2] = {};
    uint64_t signal_values[2] = {};
    uint32_t signal_count = 0;
    if (timeline_ok_) {
        signals[signal_count] = timeline_;
        signal_values[signal_count] = ++value_;
        signal_count++;
    } else {
        ++value_;  // the fence's value, the timeline's being absent
    }
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    VkCommandBuffer cbs[2] = {f.upload, f.cmd};
    si.commandBufferCount = 2;
    si.pCommandBuffers = cbs;
    if (p) {
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &p->acquired;
        si.pWaitDstStageMask = &wait_stage;
        signals[signal_count++] = p->rendered;
    }
    si.signalSemaphoreCount = signal_count;
    si.pSignalSemaphores = signals;
    VkTimelineSemaphoreSubmitInfo ts{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    uint64_t wait_value = 0;
    if (timeline_ok_) {
        ts.waitSemaphoreValueCount = p ? 1 : 0;
        ts.pWaitSemaphoreValues = &wait_value;
        ts.signalSemaphoreValueCount = signal_count;
        ts.pSignalSemaphoreValues = signal_values;
        si.pNext = &ts;
    }
    VkFence fence = VK_NULL_HANDLE;
    if (!timeline_ok_) {
        fence = f.fence;
        vkResetFences(device_, 1, &fence);
    }
    VkResult r = vkQueueSubmit(queue_, 1, &si, fence);
    if (r != VK_SUCCESS && !lost_.exchange(true)) LOGE("vulkan: submit failed (%d), the GPU is lost", int(r));
    f.value = value_;
    if (!wait) return;
    WaitValue(value_);
    RecycleFrame(f);
}

void VulkanBackend::RecycleFrame(Frame& f) {
    vkResetCommandPool(device_, f.pool, 0);
    DestroyGarbage(f.garbage);
    f.used = 0;
    for (VkDescriptorPool p : f.pools) vkResetDescriptorPool(device_, p, 0);
    f.pool_at = 0;
    f.sets.clear();
    Begin();
}

uint64_t VulkanBackend::Completed() {
    if (!timeline_ok_) {
        PollFences();
        return completed_;
    }
    uint64_t v = 0;
    vkGetSemaphoreCounterValue(device_, timeline_, &v);
    return v;
}

void VulkanBackend::PollFences() {
    for (Frame& f : frames_) {
        if (!f.fence || f.value <= completed_) continue;
        if (vkGetFenceStatus(device_, f.fence) != VK_SUCCESS) continue;
        completed_ = std::max(completed_, f.value);
    }
}

// after a lost GPU nothing it was given finishes
void VulkanBackend::WaitValue(uint64_t v) {
    if (lost_ || !v || v <= Completed()) return;
    if (!timeline_ok_) {
        for (Frame& f : frames_) {
            if (!f.fence || f.value < v) continue;
            if (vkWaitForFences(device_, 1, &f.fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
                lost_ = true;
                return;
            }
            break;
        }
        PollFences();
        return;
    }
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &timeline_;
    wi.pValues = &v;
    if (vkWaitSemaphores(device_, &wi, UINT64_MAX) == VK_ERROR_DEVICE_LOST) lost_ = true;
}

// barriers stop the open render pass instance
void VulkanBackend::Transition(Image& img, VkImageLayout to) {
    bool depth = (img.aspect & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
    VkImageLayout dst_layout = Concrete(to, depth);
    if (img.layout == dst_layout || !img.image) return;
    EndRendering();
    Use src = UseOf(img.layout, depth);
    Use dst = UseOf(dst_layout, depth);
    if (img.layout == VK_IMAGE_LAYOUT_UNDEFINED) src.stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    // presenting waits on the submit's semaphore, nothing in the queue after it
    if (dst_layout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) dst = {VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                                              VkAccessFlags(0)};
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src.access;
    b.dstAccessMask = dst.access;
    b.oldLayout = img.layout;
    b.newLayout = dst_layout;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img.image;
    b.subresourceRange = {img.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    vkCmdPipelineBarrier(Cmd(), src.stage, dst.stage, 0, 0, nullptr, 0, nullptr, 1, &b);
    img.layout = dst_layout;
}

// on the upload commands, which run before the frame's: only images the frame reads, which end up readable
void VulkanBackend::UploadTransition(Image& img, VkImageLayout to) {
    VkImageLayout dst_layout = Concrete(to, false);
    if (img.layout == dst_layout) return;
    Use src = UseOf(img.layout, false);
    Use dst = UseOf(dst_layout, false);
    if (img.layout == VK_IMAGE_LAYOUT_UNDEFINED) src.stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src.access;
    b.dstAccessMask = dst.access;
    b.oldLayout = img.layout;
    b.newLayout = dst_layout;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img.image;
    b.subresourceRange = {img.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    vkCmdPipelineBarrier(CurrentFrame().upload, src.stage, dst.stage, 0, 0, nullptr, 0, nullptr, 1, &b);
    img.layout = dst_layout;
}

// the instance stays open while the draws keep these targets; a new one waits for the attachment writes before it
void VulkanBackend::BeginRendering(Image* color, Image* depth) {
    if (rendering_ && open_color_ == color && open_depth_ == depth) return;
    EndRendering();
    if (color) Transition(*color, kAttachment);
    if (depth) Transition(*depth, kAttachment);
    if (attachments_written_) {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        mb.dstAccessMask = mb.srcAccessMask | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                           VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                      VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                      VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        vkCmdPipelineBarrier(Cmd(), stages, stages, 0, 1, &mb, 0, nullptr, 0, nullptr);
        attachments_written_ = false;
    }
    const Image* sized = color ? color : depth;
    if (!dynamic_) {
        VkRenderPass pass = Pass(color ? color->format : VK_FORMAT_UNDEFINED,
                                 depth ? depth->format : VK_FORMAT_UNDEFINED);
        VkFramebuffer fb = pass ? Framebuffer(pass, color ? color->view : VK_NULL_HANDLE,
                                              depth ? depth->attach : VK_NULL_HANDLE, sized->w, sized->h)
                                : VK_NULL_HANDLE;
        if (!fb) return;
        VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        bi.renderPass = pass;
        bi.framebuffer = fb;
        bi.renderArea = {{0, 0}, {sized->w, sized->h}};
        vkCmdBeginRenderPass(Cmd(), &bi, VK_SUBPASS_CONTENTS_INLINE);
        rendering_ = true;
        open_color_ = color;
        open_depth_ = depth;
        return;
    }
    VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    VkRenderingAttachmentInfo da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    for (VkRenderingAttachmentInfo* a : {&ca, &da}) {
        a->loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        a->storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {sized->w, sized->h}};
    ri.layerCount = 1;
    if (color) {
        ca.imageView = color->view;
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
    }
    if (depth) {
        da.imageView = depth->attach;
        da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        ri.pDepthAttachment = &da;
        ri.pStencilAttachment = &da;
    }
    vkCmdBeginRendering(Cmd(), &ri);
    rendering_ = true;
    open_color_ = color;
    open_depth_ = depth;
}

void VulkanBackend::EndRendering() {
    if (!rendering_) return;
    if (dynamic_) {
        vkCmdEndRendering(Cmd());
    } else {
        vkCmdEndRenderPass(Cmd());
    }
    rendering_ = false;
    open_color_ = open_depth_ = nullptr;
    attachments_written_ = true;
}

// the render pass a pipeline and its targets share; load, as clears go through vkCmdClearAttachments
VkRenderPass VulkanBackend::Pass(VkFormat color, VkFormat depth) {
    uint64_t key = Hash(&color, sizeof(color));
    key = Hash(&depth, sizeof(depth), key);
    if (auto it = passes_.find(key); it != passes_.end()) return it->second;
    VkAttachmentDescription at[2] = {};
    VkAttachmentReference cr{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference dr{0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp{};
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    uint32_t n = 0;
    if (color != VK_FORMAT_UNDEFINED) {
        at[n] = {0, color, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE,
                 VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        cr.attachment = n++;
        sp.colorAttachmentCount = 1;
        sp.pColorAttachments = &cr;
    }
    if (depth != VK_FORMAT_UNDEFINED) {
        at[n] = {0, depth, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE,
                 VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE,
                 VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                 VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        dr.attachment = n++;
        sp.pDepthStencilAttachment = &dr;
    }
    VkRenderPassCreateInfo ci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    ci.attachmentCount = n;
    ci.pAttachments = at;
    ci.subpassCount = 1;
    ci.pSubpasses = &sp;
    VkRenderPass pass = VK_NULL_HANDLE;
    if (vkCreateRenderPass(device_, &ci, nullptr, &pass) != VK_SUCCESS) {
        LOGE("vulkan: render pass for formats %d/%d failed", int(color), int(depth));
        return VK_NULL_HANDLE;
    }
    passes_[key] = pass;
    return pass;
}

VkFramebuffer VulkanBackend::Framebuffer(VkRenderPass pass, VkImageView color, VkImageView depth, uint32_t w,
                                         uint32_t h) {
    uint64_t key = Hash(&color, sizeof(color));
    key = Hash(&depth, sizeof(depth), key);
    key = Hash(&w, sizeof(w), key);
    key = Hash(&h, sizeof(h), key);
    if (auto it = framebuffers_.find(key); it != framebuffers_.end()) return it->second.fb;
    VkImageView views[2];
    uint32_t n = 0;
    if (color) views[n++] = color;
    if (depth) views[n++] = depth;
    VkFramebufferCreateInfo ci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    ci.renderPass = pass;
    ci.attachmentCount = n;
    ci.pAttachments = views;
    ci.width = w;
    ci.height = h;
    ci.layers = 1;
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (vkCreateFramebuffer(device_, &ci, nullptr, &fb) != VK_SUCCESS) {
        LOGE("vulkan: framebuffer %ux%u failed", w, h);
        return VK_NULL_HANDLE;
    }
    framebuffers_[key] = {color, depth, fb};
    return fb;
}

void VulkanBackend::DropFramebuffers(VkImageView view) {
    if (!view || framebuffers_.empty()) return;
    for (auto it = framebuffers_.begin(); it != framebuffers_.end();) {
        if (it->second.color == view || it->second.depth == view) {
            vkDestroyFramebuffer(device_, it->second.fb, nullptr);
            it = framebuffers_.erase(it);
        } else {
            ++it;
        }
    }
}

// y flipped: Vulkan's clip space points down, Direct3D's up
void VulkanBackend::SetViewport(float x, float y, float w, float h) {
    VkViewport vp{x, y + h, w, -h, 0, 1};
    vkCmdSetViewport(Cmd(), 0, 1, &vp);
}

void VulkanBackend::SetScissor(const RECT& r) {
    VkRect2D s = Rect(r);
    vkCmdSetScissor(Cmd(), 0, 1, &s);
}

void VulkanBackend::SetFullViewport(uint32_t w, uint32_t h) {
    SetViewport(0, 0, float(w), float(h));
    SetScissor({0, 0, LONG(w), LONG(h)});
}

// dst alone as the open target for a Blit, over all of it
void VulkanBackend::SetBlitTarget(Image& dst) {
    BeginRendering(&dst, nullptr);
    SetFullViewport(dst.w, dst.h);
}

// views left null read zero, samplers left null filter by point
void VulkanBackend::PushBindings(const Bindings& b) {
    VkDescriptorImageInfo views[kStages];
    VkDescriptorImageInfo samplers[kStages];
    for (uint32_t i = 0; i < kStages; i++) {
        views[i] = {VK_NULL_HANDLE, b.views[i] ? b.views[i] : dummy_[kTex2D].view,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        samplers[i] = {b.samplers[i] ? b.samplers[i] : point_, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
    }
    VkWriteDescriptorSet w[4] = {};
    for (VkWriteDescriptorSet& x : w) x.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    for (uint32_t i = 0; i < 2; i++) {
        w[i].dstBinding = i;
        w[i].descriptorCount = 1;
        w[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        w[i].pBufferInfo = &b.cb[i];
    }
    // one write each fills the four consecutive bindings
    w[2].dstBinding = kSpirvTextureBinding;
    w[2].descriptorCount = kStages;
    w[2].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    w[2].pImageInfo = views;
    w[3].dstBinding = kSpirvSamplerBinding;
    w[3].descriptorCount = kStages;
    w[3].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    w[3].pImageInfo = samplers;
    if (push_) {
        vkCmdPushDescriptorSetKHR(Cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 4, w);
        return;
    }
    VkDescriptorSet set = DescriptorSet(b);
    if (set) vkCmdBindDescriptorSets(Cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set, 0, nullptr);
}

// the same bindings in an ordinary set, taken from the frame's pool and cached by their contents
VkDescriptorSet VulkanBackend::DescriptorSet(const Bindings& b) {
    Frame& f = CurrentFrame();
    uint64_t key = Hash(&b, sizeof(b));
    if (auto it = f.sets.find(key); it != f.sets.end()) return it->second;
    if (f.pool_at == f.pools.size()) {
        VkDescriptorPoolSize sizes[3] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 * 1024},
                                         {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 4 * 1024},
                                         {VK_DESCRIPTOR_TYPE_SAMPLER, 4 * 1024}};
        VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pi.maxSets = 1024;
        pi.poolSizeCount = 3;
        pi.pPoolSizes = sizes;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        if (vkCreateDescriptorPool(device_, &pi, nullptr, &pool) != VK_SUCCESS) return VK_NULL_HANDLE;
        f.pools.push_back(pool);
    }
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = f.pools[f.pool_at];
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &set_layout_;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(device_, &ai, &set) != VK_SUCCESS) {
        f.pool_at++;
        return DescriptorSet(b);
    }
    VkDescriptorImageInfo views[kStages];
    VkDescriptorImageInfo samplers[kStages];
    for (uint32_t i = 0; i < kStages; i++) {
        views[i] = {VK_NULL_HANDLE, b.views[i] ? b.views[i] : dummy_[kTex2D].view,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        samplers[i] = {b.samplers[i] ? b.samplers[i] : point_, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
    }
    VkWriteDescriptorSet w[4] = {};
    for (VkWriteDescriptorSet& x : w) {
        x.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        x.dstSet = set;
    }
    for (uint32_t i = 0; i < 2; i++) {
        w[i].dstBinding = i;
        w[i].descriptorCount = 1;
        w[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        w[i].pBufferInfo = &b.cb[i];
    }
    w[2].dstBinding = kSpirvTextureBinding;
    w[2].descriptorCount = kStages;
    w[2].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    w[2].pImageInfo = views;
    w[3].dstBinding = kSpirvSamplerBinding;
    w[3].descriptorCount = kStages;
    w[3].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    w[3].pImageInfo = samplers;
    vkUpdateDescriptorSets(device_, 4, w, 0, nullptr);
    f.sets[key] = set;
    return set;
}

ID3DBlob* VulkanBackend::Compile(const std::string& src, const char* entry, const char* profile, uint64_t& hash) {
    // one source can hold several entry points
    uint64_t profile_seed = Hash(profile, std::strlen(profile));
    uint64_t entry_seed = Hash(entry, std::strlen(entry), profile_seed);
    hash = Hash(src.data(), src.size(), entry_seed);
    auto it = blobs_.find(hash);
    if (it != blobs_.end()) return it->second.Get();
    PerfScope perf_compile{g_perf.compile};
    g_perf.shaders++;
    std::string errors;
    ComPtr<ID3DBlob> code = CompileSpirv(src, entry, profile, errors);
    if (!code) {
        LOGE("vulkan: %s compile failed: %s", profile, errors.c_str());
        LOGE("%s", src.c_str());
    }
    blobs_[hash] = code;
    return code.Get();
}

VkShaderModule VulkanBackend::EnsureModule(uint64_t hash, ID3DBlob* code) {
    VkShaderModule& m = modules_[hash];
    if (m) return m;
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = code->GetBufferSize();
    ci.pCode = static_cast<const uint32_t*>(code->GetBufferPointer());
    if (vkCreateShaderModule(device_, &ci, nullptr, &m) != VK_SUCCESS) m = VK_NULL_HANDLE;
    return m;
}

// null when the driver refuses it
VkPipeline VulkanBackend::CreateGraphicsPipeline(const PipelineParts& p) {
    VkPipelineShaderStageCreateInfo stages[3] = {};
    uint32_t n = 0;
    auto stage = [&](VkShaderStageFlagBits bit, VkShaderModule m) {
        stages[n++] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, bit, m, "main"};
    };
    stage(VK_SHADER_STAGE_VERTEX_BIT, p.vs);
    if (p.gs) stage(VK_SHADER_STAGE_GEOMETRY_BIT, p.gs);
    stage(VK_SHADER_STAGE_FRAGMENT_BIT, p.ps);
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = p.topology;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    uint32_t colors = p.blend ? 1 : 0;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = colors;
    cb.pAttachments = p.blend;
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = uint32_t(p.dynamic.size());
    dy.pDynamicStates = p.dynamic.data();
    VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ri.colorAttachmentCount = colors;
    ri.pColorAttachmentFormats = &p.color;
    ri.depthAttachmentFormat = ri.stencilAttachmentFormat = p.depth_format;
    VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, dynamic_ ? &ri : nullptr};
    if (!dynamic_) {
        gi.renderPass = Pass(p.color, p.depth_format);
        gi.subpass = 0;
    }
    gi.stageCount = n;
    gi.pStages = stages;
    gi.pVertexInputState = p.input;
    gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vp;
    gi.pRasterizationState = p.raster;
    gi.pMultisampleState = &ms;
    gi.pDepthStencilState = p.depth;
    gi.pColorBlendState = &cb;
    gi.pDynamicState = &dy;
    gi.layout = layout_;
    VkPipeline out = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &gi, nullptr, &out) != VK_SUCCESS) out = VK_NULL_HANDLE;
    return out;
}

uint64_t PassHash(const PassKey& k) {
    uint64_t h = Hash(&k.hlsl, sizeof(k.hlsl));
    h = Hash(k.vs, std::strlen(k.vs), h);
    h = Hash(k.ps, std::strlen(k.ps), h);
    const uint32_t tail[3] = {uint32_t(k.format), uint32_t(k.over), uint32_t(k.mask)};
    return Hash(tail, sizeof(tail), h);
}

// a full screen pass's pipeline, made once; null when its shaders can't be made
VkPipeline VulkanBackend::EnsurePassPipeline(const PassKey& k) {
    uint64_t h = PassHash(k);
    auto it = pass_pipelines_.find(h);
    if (it != pass_pipelines_.end()) return it->second;
    VkPipeline& p = pass_pipelines_[h];
    uint64_t vh;
    uint64_t ph;
    ID3DBlob* vs = Compile(k.hlsl, k.vs, "vs_6_0", vh);
    ID3DBlob* ps = Compile(k.hlsl, k.ps, "ps_6_0", ph);
    VkShaderModule vm = vs ? EnsureModule(vh, vs) : VK_NULL_HANDLE;
    VkShaderModule pm = ps ? EnsureModule(ph, ps) : VK_NULL_HANDLE;
    if (!vm || !pm) return VK_NULL_HANDLE;
    VkPipelineVertexInputStateCreateInfo input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1;
    VkPipelineColorBlendAttachmentState blend{};
    blend.colorWriteMask = k.mask;
    if (k.over) {
        blend.blendEnable = VK_TRUE;
        blend.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    }
    bool depth_only = k.format == VK_FORMAT_UNDEFINED;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.depthTestEnable = ds.depthWriteEnable = depth_only;
    ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    PipelineParts parts{.vs = vm, .gs = VK_NULL_HANDLE, .ps = pm, .input = &input,
                        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, .raster = &rs, .depth = &ds,
                        .blend = depth_only ? nullptr : &blend, .color = k.format,
                        .depth_format = depth_only ? depth_vk_ : VK_FORMAT_UNDEFINED, .dynamic = kPassDynamic};
    p = CreateGraphicsPipeline(parts);
    if (!p) LOGE("vulkan: the %s pass's pipeline failed", k.ps);
    return p;
}

// the full screen triangle into the open target: constants at b0 and b1, views at t0 to t3, the clamp samplers
void VulkanBackend::DrawFullScreen(VkPipeline p, const void* constants, size_t bytes,
                                   const VkImageView views[kStages]) {
    Alloc cb = Upload(kPassConstantBytes, ubo_align_);
    if (!cb.cpu) return;
    std::memcpy(cb.cpu, constants, bytes);
    vkCmdBindPipeline(Cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    Bindings b{};
    b.cb[0] = b.cb[1] = {cb.buffer, cb.offset, kPassConstantBytes};
    for (uint32_t i = 0; i < kStages; i++) b.views[i] = views[i];
    b.samplers[0] = linear_;
    PushBindings(b);
    vkCmdDraw(Cmd(), 3, 1, 0, 0);
}

// into the open target, which SetBlitTarget or the caller set with its viewport; src readable
void VulkanBackend::Blit(VkImageView src, const float uvrect[4], const BlitOptions& o) {
    VkPipeline p = EnsurePassPipeline({kBlitHlsl, "vs", "psmain", Vk(o.rtv), o.over});
    if (!p) return;
    float c[8] = {uvrect[0], uvrect[1], uvrect[2], uvrect[3],
                  o.gamma ? 1.0f : 0.0f, o.alpha ? 1.0f : 0.0f, float(o.taps), o.mul};
    const VkImageView views[kStages] = {src, lut_.view};
    DrawFullScreen(p, c, sizeof(c), views);
}

void VulkanBackend::ClearImage(Image& img) {
    Transition(img, kCopyDest);
    EndRendering();
    VkClearColorValue zero{};
    VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(Cmd(), img.image, kCopyDest, &zero, 1, &all);
}

// a smaller depth surface laid on the depth buffer's memory is a target of its own
uint64_t VulkanBackend::SizedTargetKey(uint32_t data, bool depth, uint32_t gw, uint32_t gh) const {
    uint64_t key = TargetMapKey(data, depth);
    bool small_depth = depth && (gw != guest_w_ || gh != guest_h_);
    if (!small_depth) return key;
    return key | uint64_t(gw) << kKeyWidthShift | uint64_t(gh) << kKeyHeightShift;
}

// the surface's target at its size, null when there is none
Target* VulkanBackend::FindTarget(const Surface& s, bool depth) {
    if (!s.header) return nullptr;
    uint32_t data = mem::VirtualFromPhysical(s.data);
    uint32_t gw;
    uint32_t gh;
    SurfaceSize(s, gw, gh);
    auto it = targets_.find(SizedTargetKey(data, depth, gw, gh));
    if (it == targets_.end() || it->second.gw != gw || it->second.gh != gh) return nullptr;
    UpdateTargetUsed(data);
    return &it->second;
}

// the surface's target, made again at its size when that changed
Target* VulkanBackend::EnsureTarget(const Surface& s, bool depth) {
    if (!s.header) return nullptr;
    uint32_t data = mem::VirtualFromPhysical(s.data);
    uint32_t gw;
    uint32_t gh;
    SurfaceSize(s, gw, gh);
    uint64_t key = SizedTargetKey(data, depth, gw, gh);
    UpdateTargetUsed(data);
    auto it = targets_.find(key);
    if (it != targets_.end() && it->second.gw == gw && it->second.gh == gh) return &it->second;
    if (it != targets_.end()) ReleaseTarget(it);
    Target t;
    t.depth = depth;
    t.gw = gw;
    t.gh = gh;
    if (!CreateTargetResource(t)) return nullptr;
    g_perf.targets++;
    t.data = data;
    t.bytes = depth ? gw * gh * 4 : GuestPitch(gw) * gh;
    t.epoch = DirtyEpoch(data);
    t.sig = MemSig(data, t.bytes);
    auto& ref = targets_[key] = std::move(t);
    return &ref;
}

// a resized target goes, after the instance drawing to it
void VulkanBackend::ReleaseTarget(std::unordered_map<uint64_t, Target>::iterator it) {
    Target& t = it->second;
    if (bound_rt_ == &t || bound_ds_ == &t) bound_rt_ = bound_ds_ = nullptr;
    Retire(t.img);
    Retire(t.fb);
    targets_.erase(it);
}

// the host image of a new target at render scale, cleared as a new Direct3D target starts
bool VulkanBackend::CreateTargetResource(Target& t) {
    t.w = std::max(1u, uint32_t(std::lround(t.gw * scale_)));
    t.h = std::max(1u, uint32_t(std::lround(t.gh * scale_)));
    ImageDesc d{t.depth ? depth_vk_ : Vk(t.fmt), t.w, t.h, t.depth ? kDepthUsage : kColorUsage};
    if (!CreateImage(d, t.img)) return false;
    ClearWhole(t.img, t.depth);
    return true;
}

// depth to the far plane, colour to transparent black
void VulkanBackend::ClearWhole(Image& img, bool depth) {
    EndRendering();
    Transition(img, kCopyDest);
    VkImageSubresourceRange all{img.aspect, 0, 1, 0, 1};
    if (depth) {
        VkClearDepthStencilValue cleared{kDepthFar, 0};
        vkCmdClearDepthStencilImage(Cmd(), img.image, kCopyDest, &cleared, 1, &all);
        return;
    }
    VkClearColorValue black{};
    vkCmdClearColorImage(Cmd(), img.image, kCopyDest, &black, 1, &all);
}

void VulkanBackend::ReleaseTargets() {
    EndRendering();
    for (auto& [key, t] : targets_) {
        Retire(t.img);
        Retire(t.fb);
    }
    targets_.clear();
    bound_rt_ = bound_ds_ = nullptr;
}

void VulkanBackend::UpdateTargetUsed(uint32_t data) {
    for (const UsedTarget& u : recent_used_) {
        if (u.data == data && u.frame == presents_) return;
    }
    target_used_[data] = presents_;
    recent_used_[recent_used_next_++ % recent_used_.size()] = {data, presents_};
}

// long unused: the title freed it and other data is at this address now
bool VulkanBackend::TargetStale(uint32_t data) const {
    auto it = target_used_.find(data);
    uint64_t used = it == target_used_.end() ? 0 : it->second;
    return presents_ - used > kStaleFrames;
}

// BGRA pixels into a new w x h image, readable once the uploads have run
bool VulkanBackend::CreatePixelTexture(const std::vector<uint8_t>& px, uint32_t pitch, uint32_t w, uint32_t h,
                                       Image& out) {
    if (!CreateImage({VK_FORMAT_B8G8R8A8_UNORM, w, h, kTextureUsage}, out)) return false;
    Alloc a = Upload(uint64_t(w) * h * 4, 16);
    if (!a.cpu) {
        Retire(out);
        return false;
    }
    for (uint32_t y = 0; y < h; y++) std::memcpy(a.cpu + size_t(y) * w * 4, &px[size_t(y) * pitch], w * 4);
    UploadTransition(out, kCopyDest);
    VkBufferImageCopy c{a.offset, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {w, h, 1}};
    vkCmdCopyBufferToImage(CurrentFrame().upload, a.buffer, out.image, kCopyDest, 1, &c);
    UploadTransition(out, kReadOnly);
    return true;
}

// CPU pixels of a color surface into its host target, scaled
void VulkanBackend::UploadTarget(Target& t, const Surface& s) {
    g_perf.rtups++;
    TextureDesc d;
    if (!Describe(s.header, d) || Format(d.format).depth) return;
    std::vector<uint8_t> px;
    uint32_t pitch;
    // after a Sync only the pixels the CPU changed go over the picture, which stays at render scale
    bool over = !t.drawn && d.width == t.gw && d.height == t.gh && t.read.size() == size_t(t.gw) * t.gh * 4;
    if (over) {
        pitch = t.gw * 4;
        px = LatchCpuChanges(t);
    } else {
        DecodeLevel(d, 0, 0, static_cast<const uint8_t*>(kernel::HostPtr(d.data)), nullptr, px, pitch);
    }
    Image tex;
    if (!CreatePixelTexture(px, pitch, d.width, d.height, tex)) return;
    SetBlitTarget(t.img);
    float uv[4] = {0, 0, 1, 1};
    Blit(tex.view, uv, {.alpha = true, .mul = 1 / t.range, .rtv = t.fmt, .over = over});
    Retire(tex);
    t.epoch = DirtyEpoch(t.data);
    t.sig = MemSig(t.data, t.bytes);
}

// a copy of the target to read while drawing to it
VkImageView VulkanBackend::Feedback(Target& t) {
    if (!t.fb.image && !CreateImage({Vk(t.fmt), t.w, t.h, kTextureUsage}, t.fb)) return VK_NULL_HANDLE;
    Transition(t.img, kCopySource);
    Transition(t.fb, kCopyDest);
    EndRendering();
    VkImageSubresourceLayers layer{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    VkImageCopy c{layer, {0, 0, 0}, layer, {0, 0, 0}, {t.w, t.h, 1}};
    vkCmdCopyImage(Cmd(), t.img.image, kCopySource, t.fb.image, kCopyDest, 1, &c);
    Transition(t.fb, kReadOnly);
    return t.fb.view;
}

float VulkanBackend::TargetScale() const {
    const Target* t = bound_rt_ ? bound_rt_ : bound_ds_;
    if (!t || !t->gw) return 1;
    return float(t->w) / float(t->gw);
}

// a depth buffer drawn as colour into another depth buffer's memory: copied as depth
bool VulkanBackend::DepthCopy(const State& s) {
    TextureDesc d;
    if (!s.rt.header || !s.textures[0] || !Describe(s.textures[0], d) || Format(d.format).depth || d.cube ||
        d.depth != 1) {
        return false;
    }
    uint32_t gw;
    uint32_t gh;
    SurfaceSize(s.rt, gw, gh);
    auto di = targets_.find(SizedTargetKey(mem::VirtualFromPhysical(s.rt.data), true, gw, gh));
    auto si = targets_.find(SizedTargetKey(d.data, true, d.width, d.height));
    if (di == targets_.end() || si == targets_.end() || di == si) return false;
    VkPipeline p = EnsurePassPipeline({kDepthHlsl, "vs", "psmain", VK_FORMAT_UNDEFINED});
    if (!p) return false;
    Target& dst = di->second;
    Target& src = si->second;
    if (cap_.file) fprintf(cap_.file, "%04u depth copy %08X to %08X\n", cap_.i++, src.data, dst.data);
    Transition(src.img, kReadOnly);
    BeginRendering(nullptr, &dst.img);
    SetFullViewport(dst.w, dst.h);
    const VkImageView views[kStages] = {src.img.view};
    float none[4] = {};
    DrawFullScreen(p, none, sizeof(none), views);
    dst.drawn = true;
    return true;
}

bool VulkanBackend::BindTargets(const State& s) {
    Target* rt = EnsureTarget(s.rt, false);
    Target* ds = s.rs[kRsZEnable] || s.rs[kRsStencilEnable] ? EnsureTarget(s.zs, true) : nullptr;
    if (rt && ds && (rt->w != ds->w || rt->h != ds->h)) ds = nullptr;
    if (!rt && !ds) return false;
    if (rt) {
        if (LatchCpuWrite(*rt)) UploadTarget(*rt, s.rt);
        rt->drawn = true;
    }
    if (ds) ds->drawn = true;
    bound_rt_ = rt;
    bound_ds_ = ds;
    return true;
}

// sets sh.vh and sh.vs_code, compiling the shader on a cache miss
void VulkanBackend::EnsureVertexShader(const State& s, const Assembled& a, DrawShaders& sh) {
    auto vit = shader_src_.find(sh.vkey);
    if (vit != shader_src_.end()) {
        sh.vs_code = blobs_[vit->second].Get();
        sh.vh = vit->second;
        return;
    }
    std::string src = ReversedDepthHlsl(VertexHlsl(s, a, sh));
    if (sh.quad) src = QuadHlsl(std::move(src));
    sh.vs_code = Compile(src, "main", "vs_6_0", sh.vh);
    shader_src_[sh.vkey] = sh.vh;
}

bool VulkanBackend::BindStageTexturesAndTargets(const State& s, DrawTextures& stages) {
    draw_rt_ = bound_rt_;
    draw_ds_ = bound_ds_;
    {
        PerfScope perf_bind{g_perf.bind};
        for (int i = 0; i < int(kStages); i++) stages.view[i] = BindTexture(s, i, stages);
    }
    // a texture's target may have been made again under the bound ones
    if (bound_rt_ != draw_rt_ || bound_ds_ != draw_ds_) return BindTargets(s);
    return true;
}

VkImageView VulkanBackend::BindTexture(const State& s, int stage, DrawTextures& stages) {
    TexInfo& info = stages.info[stage];
    info = {};
    stages.rt[stage] = false;
    stages.k[stage] = 1;
    stages.wide[stage] = 0;
    stages.levels[stage] = 1;
    TextureDesc d;
    if (!s.textures[size_t(stage)] || !Describe(s.textures[size_t(stage)], d)) return VK_NULL_HANDLE;
    const FormatInfo& fi = Format(d.format);
    info.kind = TextureKind(d);
    info.rect = d.linear;
    // rendered by the GPU: sample the target itself; DXT data loaded over a target's memory is not it
    auto tit = targets_.find(SizedTargetKey(d.data, fi.depth, d.width, d.height));
    if (tit != targets_.end() && !d.cube && d.depth == 1 && !fi.compressed) {
        return BindTargetTexture(s, stage, d, tit->second, stages);
    }
    return BindGuestTexture(s, stage, d, fi, stages);
}

VkImageView VulkanBackend::BindTargetTexture(const State& s, int stage, const TextureDesc& d, Target& t,
                                             DrawTextures& stages) {
    TexInfo& info = stages.info[stage];
    if (&t == draw_ds_) return VK_NULL_HANDLE;
    bool feedback = &t == draw_rt_;
    stages.rt[stage] = true;
    info.flags |= kTexTarget;
    if (!t.depth && LatchCpuWrite(t)) {
        Surface su;
        su.header = s.textures[size_t(stage)];
        UploadTarget(t, su);
    }
    info.kind = kTex2D;
    // a pass shrinking it averages each tap over a console texel, else upscaled taps skip texels and ghost
    Target* rt = FindTarget(s.rt, false);
    float k = float(t.w) / (t.gw * stages.k[stage]);
    if (!t.depth && k > kUpscaledMin && rt && rt != &t && (t.gw > rt->gw || t.gh > rt->gh)) {
        stages.wide[stage] = k;
        info.flags |= kTexWide;
    }
    // the console reads the pixels it is about to overwrite: give the draw a copy
    if (feedback) return Feedback(t);
    if (t.depth) info.shadow = ShadowDepthKind(d.format);
    Transition(t.img, kReadOnly);
    return t.img.view;
}

bool SameTexture(const Tex& tx, const TextureDesc& d) {
    return tx.img.image && tx.d.format == d.format && tx.d.width == d.width && tx.d.height == d.height &&
           tx.d.depth == d.depth && tx.d.levels == d.levels && tx.d.cube == d.cube && tx.d.pitch == d.pitch;
}

// a texture in guest memory: made again when its layout changed, uploaded again when its bytes did
VkImageView VulkanBackend::BindGuestTexture(const State& s, int stage, const TextureDesc& d, const FormatInfo& fi,
                                            DrawTextures& stages) {
    TexInfo& info = stages.info[stage];
    StagePalette palette;
    ReadStagePalette(s, stage, d, palette);
    const uint64_t key = uint64_t(palette.va) << 32 | d.data;
    const uint32_t* colours = palette.va ? palette.colours : nullptr;
    Tex& tx = textures_[key];
    uint32_t total = TotalSize(d);
    bool same = SameTexture(tx, d);
    if (!same && !CreateTexture(tx, d, fi, key)) return VK_NULL_HANDLE;
    // cheap change check once per frame: lock epochs plus a sample of the bytes
    if (tx.frame != presents_ + 1 || !same || tx.palette != palette.hash) {
        tx.frame = presents_ + 1;
        tx.palette = palette.hash;
        const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(d.data));
        auto perf_t = PerfClock::now();
        uint64_t sig = MemSig(d.data, total) ^ DirtyEpoch(d.data) ^ palette.hash;
        g_perf.sig += PerfMs(perf_t);
        if (sig != tx.sig || !same) {
            PerfScope perf_up{g_perf.texup};
            g_perf.texups++;
            g_perf.texup_bytes += total;
            tx.sig = sig;
            UploadTexture(tx, d, p, colours);
            tx.pack_gen = 0;
        }
    }
    if (tx.pack_gen != texturedumper::Generation()) LatchPackKey(tx, d, fi, colours);
    if (tx.pack_key) LatchPackImage(tx);
    const Tex& drawn = tx.swap ? *tx.swap : tx;
    stages.levels[stage] = drawn.levels;
    if (fi.depth) info.shadow = ShadowDepthKind(d.format);
    return drawn.img.view;
}

// false when the texture could not be made, its entry dropped
bool VulkanBackend::CreateTexture(Tex& tx, const TextureDesc& d, const FormatInfo& fi, uint64_t key) {
    g_perf.newtex++;
    Retire(tx.img);
    tx = Tex{};
    tx.d = d;
    tx.src_fmt = HostFormat(fi.host);
    tx.decode = fi.compressed && !bc_;
    tx.fmt = tx.decode ? DXGI_FORMAT_B8G8R8A8_UNORM : tx.src_fmt;
    if (tx.decode && tx.src_fmt == DXGI_FORMAT_BC7_UNORM) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            LOGE("vulkan: BC7 textures need textureCompressionBC; leaving this one undecoded");
        }
        textures_.erase(key);
        return false;
    }
    tx.w = d.width;
    tx.h = d.height;
    tx.levels = d.levels;
    if (fi.compressed && ((tx.w & 3) || (tx.h & 3))) {
        tx.w = (tx.w + 3) & ~3u;
        tx.h = (tx.h + 3) & ~3u;
        tx.levels = 1;
    }
    ImageDesc id{Vk(tx.fmt), tx.w, tx.h, kTextureUsage};
    id.depth = d.depth;
    id.levels = tx.levels;
    id.cube = d.cube;
    if (!CreateImage(id, tx.img)) {
        textures_.erase(key);
        return false;
    }
    return true;
}

// rows of row_size bytes into out, rows apart by row_size, slices of rows each; rows px lacks are zero
void FillLevelRows(uint8_t* out, uint32_t row_size, uint32_t rows, uint32_t slices, const std::vector<uint8_t>& px,
                   uint32_t pitch) {
    size_t src_rows = pitch ? px.size() / pitch / std::max(slices, 1u) : 0;
    for (uint32_t z = 0; z < slices; z++) {
        for (uint32_t y = 0; y < rows; y++) {
            uint8_t* dst = out + (size_t(z) * rows + y) * row_size;
            if (y < src_rows) {
                std::memcpy(dst, &px[(size_t(z) * src_rows + y) * pitch], std::min<size_t>(pitch, row_size));
            } else {
                std::memset(dst, 0, row_size);
            }
        }
    }
}

// CPU DXT1/3/5 decode for GPUs without textureCompressionBC (Mali, PowerVR, older Intel)
void Rgb565(uint16_t c, uint8_t* bgr) {
    uint32_t r = (c >> 11) & 31;
    uint32_t g = (c >> 5) & 63;
    uint32_t b = c & 31;
    bgr[2] = uint8_t((r << 3) | (r >> 2));
    bgr[1] = uint8_t((g << 2) | (g >> 4));
    bgr[0] = uint8_t((b << 3) | (b >> 2));
}

void ColourBlock(const uint8_t* b, bool dxt1, uint8_t* out) {
    uint16_t c0 = uint16_t(b[0] | (b[1] << 8));
    uint16_t c1 = uint16_t(b[2] | (b[3] << 8));
    uint8_t pal[4][4] = {};
    Rgb565(c0, pal[0]);
    Rgb565(c1, pal[1]);
    for (int i = 0; i < 4; i++) pal[i][3] = 255;
    for (int k = 0; k < 3; k++) {
        if (c0 > c1 || !dxt1) {
            pal[2][k] = uint8_t((2 * pal[0][k] + pal[1][k] + 1) / 3);
            pal[3][k] = uint8_t((pal[0][k] + 2 * pal[1][k] + 1) / 3);
        } else {
            pal[2][k] = uint8_t((pal[0][k] + pal[1][k]) / 2);
            pal[3][k] = 0;
        }
    }
    if (dxt1 && c0 <= c1) pal[3][3] = 0;
    uint32_t bits = uint32_t(b[4]) | (uint32_t(b[5]) << 8) | (uint32_t(b[6]) << 16) | (uint32_t(b[7]) << 24);
    for (int i = 0; i < 16; i++) std::memcpy(out + i * 4, pal[(bits >> (i * 2)) & 3], 4);
}

void DecodeDxt(DXGI_FORMAT fmt, const std::vector<uint8_t>& in, uint32_t pitch, uint32_t w, uint32_t h, uint32_t z,
               std::vector<uint8_t>& out) {
    out.assign(size_t(w) * h * z * 4, 0);
    if (fmt != DXGI_FORMAT_BC1_UNORM && fmt != DXGI_FORMAT_BC2_UNORM && fmt != DXGI_FORMAT_BC3_UNORM) return;
    uint32_t block = fmt == DXGI_FORMAT_BC1_UNORM ? 8 : 16;
    uint32_t bw = std::max(1u, (w + 3) / 4);
    uint32_t bh = std::max(1u, (h + 3) / 4);
    uint8_t px[64];
    for (uint32_t s = 0; s < z; s++) {
        for (uint32_t by = 0; by < bh; by++) {
            for (uint32_t bx = 0; bx < bw; bx++) {
                size_t at = (size_t(s) * bh + by) * pitch + size_t(bx) * block;
                if (at + block > in.size()) continue;
                const uint8_t* b = &in[at];
                ColourBlock(fmt == DXGI_FORMAT_BC1_UNORM ? b : b + 8, fmt == DXGI_FORMAT_BC1_UNORM, px);
                if (fmt == DXGI_FORMAT_BC2_UNORM) {
                    for (int i = 0; i < 16; i++)
                        px[i * 4 + 3] = uint8_t(((b[i / 2] >> ((i & 1) * 4)) & 15) * 17);
                } else if (fmt == DXGI_FORMAT_BC3_UNORM) {
                    uint8_t a[8] = {b[0], b[1]};
                    if (a[0] > a[1]) {
                        for (int i = 1; i < 7; i++) a[i + 1] = uint8_t(((7 - i) * a[0] + i * a[1] + 3) / 7);
                    } else {
                        for (int i = 1; i < 5; i++) a[i + 1] = uint8_t(((5 - i) * a[0] + i * a[1] + 2) / 5);
                        a[6] = 0;
                        a[7] = 255;
                    }
                    uint64_t bits = 0;
                    for (int i = 0; i < 6; i++) bits |= uint64_t(b[2 + i]) << (8 * i);
                    for (int i = 0; i < 16; i++) px[i * 4 + 3] = a[(bits >> (3 * i)) & 7];
                }
                for (uint32_t y = 0; y < 4 && by * 4 + y < h; y++) {
                    for (uint32_t x = 0; x < 4 && bx * 4 + x < w; x++) {
                        std::memcpy(&out[((size_t(s) * h + by * 4 + y) * w + bx * 4 + x) * 4],
                                    px + (y * 4 + x) * 4, 4);
                    }
                }
            }
        }
    }
}

// on the upload commands, the image already a copy destination
void VulkanBackend::UploadTextureLevel(Tex& tx, uint32_t f, uint32_t l, const std::vector<uint8_t>& px,
                                       uint32_t pitch) {
    uint32_t w = std::max(1u, tx.w >> l);
    uint32_t h = std::max(1u, tx.h >> l);
    uint32_t slices = std::max(1u, tx.d.depth >> l);
    if (tx.decode) {
        std::vector<uint8_t> decoded;
        DecodeDxt(tx.src_fmt, px, pitch, w, h, slices, decoded);
        uint32_t row_size = w * 4;
        Alloc a = Upload(uint64_t(row_size) * h * slices, 16);
        if (!a.cpu) return;
        FillLevelRows(a.cpu, row_size, h, slices, decoded, row_size);
        VkBufferImageCopy c{a.offset, w, h, {VK_IMAGE_ASPECT_COLOR_BIT, l, f, 1}, {0, 0, 0}, {w, h, slices}};
        vkCmdCopyBufferToImage(CurrentFrame().upload, a.buffer, tx.img.image, kCopyDest, 1, &c);
        return;
    }
    bool bc = Compressed(tx.fmt);
    uint32_t blocks_w = bc ? (w + 3) / 4 : w;
    uint32_t rows = bc ? (h + 3) / 4 : h;
    uint32_t row_size = blocks_w * FormatBytes(tx.fmt);
    Alloc a = Upload(uint64_t(row_size) * rows * slices, 16);
    if (!a.cpu) return;
    FillLevelRows(a.cpu, row_size, rows, slices, px, pitch);
    // the buffer's rows in texels: whole blocks for BC
    VkBufferImageCopy c{a.offset, bc ? blocks_w * 4 : w, bc ? rows * 4 : h, {VK_IMAGE_ASPECT_COLOR_BIT, l, f, 1},
                        {0, 0, 0}, {w, h, slices}};
    vkCmdCopyBufferToImage(CurrentFrame().upload, a.buffer, tx.img.image, kCopyDest, 1, &c);
}

void VulkanBackend::UploadTexture(Tex& tx, const TextureDesc& d, const uint8_t* p, const uint32_t* colours) {
    UploadTransition(tx.img, kCopyDest);
    uint32_t faces = d.cube ? 6 : 1;
    std::vector<uint8_t> px;
    for (uint32_t f = 0; f < faces; f++) {
        for (uint32_t l = 0; l < tx.levels; l++) {
            uint32_t pitch;
            DecodeLevel(d, l, f, p, colours, px, pitch);
            UploadTextureLevel(tx, f, l, px, pitch);
        }
    }
    UploadTransition(tx.img, kReadOnly);
}

// after new bytes or a texture setting change: the name the pack and the dumps know the bytes by
void VulkanBackend::LatchPackKey(Tex& tx, const TextureDesc& d, const FormatInfo& fi, const uint32_t* colours) {
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(d.data));
    tx.pack_gen = texturedumper::Generation();
    tx.swap = nullptr;
    uint64_t key = texturedumper::Key(d, fi, p, colours);
    texturedumper::Dump(key, d, p, colours);
    // dumping alone keys the bytes too: the pack image is not drawn then
    tx.pack_key = texturedumper::Replacing() ? key : 0;
}

// the pack image for tx's bytes once it has loaded; textures with the same bytes share its GPU copy
void VulkanBackend::LatchPackImage(Tex& tx) {
    auto it = pack_textures_.find(tx.pack_key);
    if (it == pack_textures_.end()) {
        texturedumper::Image img;
        texturedumper::Lookup got = texturedumper::Take(tx.pack_key, img);
        if (got == texturedumper::Lookup::Loading) return;
        if (got == texturedumper::Lookup::None) {
            tx.pack_key = 0;
            return;
        }
        it = pack_textures_.emplace(tx.pack_key, Tex{}).first;
        CreatePackTexture(it->second, img);
    }
    if (it->second.img.view) tx.swap = &it->second;
    tx.pack_key = 0;
}

void VulkanBackend::CreatePackTexture(Tex& r, const texturedumper::Image& img) {
    r.src_fmt = img.format;
    r.decode = Compressed(img.format) && !bc_;
    r.fmt = r.decode ? DXGI_FORMAT_B8G8R8A8_UNORM : img.format;
    if (r.decode && img.format == DXGI_FORMAT_BC7_UNORM) {
        LOGE("texture pack: BC7 needs textureCompressionBC; skipping a %ux%u image", img.width, img.height);
        return;
    }
    r.levels = uint32_t(img.levels.size());
    r.w = img.width;
    r.h = img.height;
    ImageDesc d{Vk(r.fmt), r.w, r.h, kTextureUsage};
    d.levels = r.levels;
    if (!CreateImage(d, r.img)) {
        LOGE("texture pack: a %ux%u image could not be made", img.width, img.height);
        return;
    }
    UploadTransition(r.img, kCopyDest);
    for (uint32_t l = 0; l < r.levels; l++) UploadTextureLevel(r, 0, l, img.levels[l].px, img.levels[l].pitch);
    UploadTransition(r.img, kReadOnly);
}

// the pack's files changed: each image is made again when next drawn; Generation moved on, so every texture lets
// go of its old copy before it draws
void VulkanBackend::ReleasePackTextures() {
    for (auto& [key, tx] : pack_textures_) Retire(tx.img);
    pack_textures_.clear();
}

// sets sh.ph and sh.ps_code, compiling the shader on a cache miss
void VulkanBackend::EnsurePixelShader(const PixelKey& pk, DrawShaders& sh) {
    // pixel shaders share the map with vertex shaders, the salt keeps their keys apart
    auto pit = shader_src_.find(sh.pkey ^ kPixelKeySalt);
    if (pit != shader_src_.end()) {
        sh.ps_code = blobs_[pit->second].Get();
        sh.ph = pit->second;
        return;
    }
    sh.ps_code = Compile(PixelHlsl(pk), "main", "ps_6_0", sh.ph);
    shader_src_[sh.pkey ^ kPixelKeySalt] = sh.ph;
}

void VulkanBackend::BuildPipelineKey(const State& s, const Assembled& a, uint64_t vh, uint64_t ph, PsoKey& k) {
    std::memset(&k, 0, sizeof(k));
    k.vs = vh;
    k.ps = ph;
    k.regs = a.regs;
    for (int r = 0; r < 16; r++) {
        if ((a.regs >> r) & 1) {
            const VertexElement& e = a.elements[size_t(r)];
            k.elements[r] = e.format | uint32_t(e.buffer) << 8 | uint32_t(e.offset) << 16;
        }
    }
    k.topo = uint32_t(a.topology);
    if (!ext_dyn_) {
        k.strip = a.strip ? 1u : 0u;
        for (uint32_t i = 0; i < a.buffer_count && i < 16; i++) k.strides[i] = a.buffers[i].stride;
    }
    k.has_rt = bound_rt_ != nullptr;
    k.has_ds = bound_ds_ != nullptr;
    k.rtfmt = bound_rt_ ? bound_rt_->fmt : 0;
    KeyBlend(s, k);
    if (k.has_ds) KeyDepthStencil(s, a, bound_ds_, k);
    KeyRasterizer(s, a, k);
}

// the pipeline for the key, made once; null when it can't be
VkPipeline VulkanBackend::EnsurePipeline(const PsoKey& k, ID3DBlob* vs, ID3DBlob* ps) {
    uint64_t h = Hash(&k, sizeof(k));
    auto it = pipelines_.find(h);
    if (it != pipelines_.end()) return it->second;
    g_perf.psos++;
    VkPipeline p = CreatePipeline(k, vs, ps);
    pipelines_[h] = p;
    return p;
}

VkPipeline VulkanBackend::CreatePipeline(const PsoKey& k, ID3DBlob* vs, ID3DBlob* ps) {
    bool points = k.topo == uint32_t(Topology::Points);
    VkShaderModule vm = EnsureModule(k.vs, vs);
    VkShaderModule pm = EnsureModule(k.ps, ps);
    VkShaderModule gm = points ? EnsurePointShader(k.sprite != 0) : VK_NULL_HANDLE;
    if (!vm || !pm || (points && !gm)) return VK_NULL_HANDLE;
    // ATTR0 to ATTR15 in register order, as the vertex shaders declare their inputs
    VkVertexInputAttributeDescription attrs[16];
    VkVertexInputBindingDescription binds[16];
    uint32_t na = 0;
    uint32_t nb = 0;
    for (uint32_t r = 0; r < 16; r++) {
        if (!((k.regs >> r) & 1)) continue;
        uint32_t e = k.elements[r];
        uint32_t buffer = (e >> 8) & 0xFF;
        attrs[na] = {na, buffer, Vk(DXGI_FORMAT(e & 0xFF)), e >> 16};
        na++;
        nb = std::max(nb, buffer + 1);
    }
    for (uint32_t b = 0; b < nb; b++) {
        binds[b] = {b, ext_dyn_ ? 0u : k.strides[b], VK_VERTEX_INPUT_RATE_VERTEX};
    }
    VkPipelineVertexInputStateCreateInfo input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    input.vertexBindingDescriptionCount = nb;
    input.pVertexBindingDescriptions = binds;
    input.vertexAttributeDescriptionCount = na;
    input.pVertexAttributeDescriptions = attrs;

    // points are drawn by the geometry shader solid, front facing and never culled
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    bool wire = k.fill == kFillWireframe && wireframe_ && !points;
    rs.polygonMode = wire ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
    rs.cullMode = k.cull && !points ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    rs.frontFace = k.ccw && !points ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    rs.depthBiasEnable = k.zbias || k.zslope;
    rs.depthBiasConstantFactor = float(k.zbias);
    rs.depthBiasSlopeFactor = k.zslope;
    rs.lineWidth = 1;

    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.depthTestEnable = k.zen;
    ds.depthWriteEnable = k.zwrite;
    ds.depthCompareOp = ReversedCmp(k.zfunc);
    ds.stencilTestEnable = k.sten;
    ds.front = {StencilOp(k.sfail), StencilOp(k.spass), StencilOp(k.szfail), Cmp(k.sfunc), k.smask, k.swmask, 0};
    ds.back = ds.front;

    VkPipelineColorBlendAttachmentState blend{};
    blend.blendEnable = k.blend;
    blend.srcColorBlendFactor = Blend(k.src, false);
    blend.dstColorBlendFactor = Blend(k.dst, false);
    blend.colorBlendOp = BlendOp(k.op);
    blend.srcAlphaBlendFactor = Blend(k.src, true);
    blend.dstAlphaBlendFactor = Blend(k.dst, true);
    blend.alphaBlendOp = BlendOp(k.op);
    blend.colorWriteMask = k.wmask;

    const VkDynamicState* dynamic_states = ext_dyn_ ? kDrawDynamic : kDrawDynamicCore;
    uint32_t dynamic = ext_dyn_ ? (nb ? uint32_t(std::size(kDrawDynamic)) : kDrawDynamicNoVertices)
                                : uint32_t(std::size(kDrawDynamicCore));
    VkPrimitiveTopology topology = ext_dyn_ ? TopologyClass(k.topo) : TopologyExact(k.topo, k.strip != 0);
    PipelineParts parts{.vs = vm, .gs = gm, .ps = pm, .input = &input, .topology = topology,
                        .raster = &rs, .depth = &ds, .blend = k.has_rt ? &blend : nullptr,
                        .color = k.has_rt ? Vk(DXGI_FORMAT(k.rtfmt)) : VK_FORMAT_UNDEFINED,
                        .depth_format = k.has_ds ? depth_vk_ : VK_FORMAT_UNDEFINED,
                        .dynamic = std::span(dynamic_states, dynamic)};
    VkPipeline p = CreateGraphicsPipeline(parts);
    if (!p) LOGE("vulkan: pipeline creation failed");
    return p;
}

// a point is drawn as its whole console pixel, or a sprite as its square, by a geometry shader
VkShaderModule VulkanBackend::EnsurePointShader(bool sprite) {
    VkShaderModule& gs = point_gs_[sprite];
    if (gs) return gs;
    uint64_t h;
    ID3DBlob* code = Compile(sprite ? SpriteHlsl() : PointHlsl(), "main", "gs_6_0", h);
    if (code) gs = EnsureModule(h, code);
    return gs;
}

// false when the ring has no room left for them
bool VulkanBackend::UploadConstants(const State& s, const DrawShaders& sh, const PsoKey& k,
                                    const DrawTextures& stages, GuestExtent size, DrawConstants& c, Bindings& b) {
    FillSurfaceConstants(s, size, c);
    // points: host pixels per console pixel, also keeps them off the far edge pull out of screen passes
    if (k.topo == uint32_t(Topology::Points)) c.surf[3] = TargetScale();
    FillFogConstants(s, sh.prog, c);
    FillCombinerConstants(s, c);
    FillDepthConstants(s, sh, k, c);
    bool reads_target = stages.rt[0] || stages.rt[1] || stages.rt[2] || stages.rt[3];
    float rt_shift = reads_target ? RenderTargetShift(s, sh, TargetScale()) : 0.0f;
    FillTextureConstants(s, stages, rt_shift, c);
    if (sh.fixed_transform) {
        FillTransformConstants(s, size, c);
        FillLightConstants(s, sh.fk, c);
    }
    Alloc vc = Upload(sizeof(s.vsc), ubo_align_);
    Alloc dc = Upload(sizeof(c), ubo_align_);
    if (!vc.cpu || !dc.cpu) return false;
    std::memcpy(vc.cpu, s.vsc.data(), sizeof(s.vsc));
    std::memcpy(dc.cpu, &c, sizeof(c));
    b.cb[0] = {vc.buffer, vc.offset, sizeof(s.vsc)};
    b.cb[1] = {dc.buffer, dc.offset, sizeof(c)};
    return true;
}

// the console's built in border colours where one matches, else one of its own while the device has room
VkBorderColor BorderColor(const float c[4], bool custom) {
    bool black = c[0] == 0 && c[1] == 0 && c[2] == 0;
    bool white = c[0] == 1 && c[1] == 1 && c[2] == 1;
    if (black && c[3] == 0) return VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    if (black && c[3] == 1) return VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    if (white && c[3] == 1) return VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    if (custom) return VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
    if (c[3] < 0.5f) return VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    return c[0] + c[1] + c[2] < 1.5f ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK : VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
}

VkSampler VulkanBackend::EnsureSampler(const SamplerDesc& d) {
    uint64_t key = Hash(&d, sizeof(d));
    auto it = samplers_.find(key);
    if (it != samplers_.end()) return it->second;
    if (samplers_.size() >= kSamplersMax) {
        for (auto& [k, s] : samplers_) CurrentFrame().garbage.samplers.push_back(s);
        samplers_.clear();
        custom_borders_ = 0;
    }
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = VkFilter(d.mag);
    si.minFilter = VkFilter(d.min);
    si.mipmapMode = VkSamplerMipmapMode(d.mip);
    si.addressModeU = VkSamplerAddressMode(d.u);
    si.addressModeV = VkSamplerAddressMode(d.v);
    si.addressModeW = VkSamplerAddressMode(d.w);
    // the title can ask past the range the hardware takes
    si.mipLodBias = std::clamp(d.bias, -props_.limits.maxSamplerLodBias, props_.limits.maxSamplerLodBias);
    si.anisotropyEnable = d.aniso > 1 && aniso_;
    si.maxAnisotropy = std::min(float(d.aniso), props_.limits.maxSamplerAnisotropy);
    si.compareEnable = d.compare != 0;
    si.compareOp = d.compare ? VkCompareOp(d.compare - 1) : VK_COMPARE_OP_NEVER;
    si.minLod = d.min_lod;
    si.maxLod = d.max_lod;
    VkSamplerCustomBorderColorCreateInfoEXT custom{VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    si.borderColor = BorderColor(d.border, custom_border_ && custom_borders_ < custom_borders_max_);
    if (si.borderColor == VK_BORDER_COLOR_FLOAT_CUSTOM_EXT) {
        std::memcpy(custom.customBorderColor.float32, d.border, sizeof(d.border));
        si.pNext = &custom;
        custom_borders_++;
    }
    VkSampler s = VK_NULL_HANDLE;
    vkCreateSampler(device_, &si, nullptr, &s);
    return samplers_[key] = s;
}

SamplerDesc StageSampler(const State& s, int i, const DrawTextures& stages, bool clamp, bool fixed, uint32_t aniso,
                         bool depth_linear) {
    SamplerDesc sd{};
    const auto& t = s.tss[size_t(i)];
    uint32_t mag = t[kTssMagFilter];
    uint32_t min = t[kTssMinFilter];
    uint32_t mip = t[kTssMipFilter];
    auto lin = [](uint32_t f) { return f >= kTexfLinear; };
    sd.min = lin(min) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sd.mag = lin(mag) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sd.mip = mip == kTexfLinear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    bool anisotropic = min == kTexfAnisotropic || mag == kTexfAnisotropic;
    uint32_t an = anisotropic ? std::max<uint32_t>(t[kTssMaxAnisotropy], 1) : 1;
    // forced only where the title filters across mip levels and the texture has them
    if (aniso && lin(min) && mip && stages.levels[i] > 1 && !stages.info[i].shadow) an = aniso;
    sd.aniso = std::min<uint32_t>(an, 16);
    // Direct3D's anisotropic filter is linear at every step
    if (sd.aniso > 1) {
        sd.min = sd.mag = VK_FILTER_LINEAR;
        sd.mip = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    }
    // clamp: the draw's coordinates all lie in 0..1 (UnitTexcoords), so wrap is read as clamp, unless the fixed
    // function moves this stage's out of that range with a texture matrix or generates them
    if (fixed && ((t[kTssTexCoordIndex] >> 16 & 7) || (t[kTssTextureTransformFlags] & 7))) clamp = false;
    sd.u = Address(clamp && t[kTssAddressU] == kTaddressWrap ? kTaddressClamp : t[kTssAddressU]);
    sd.v = Address(clamp && t[kTssAddressV] == kTaddressWrap ? kTaddressClamp : t[kTssAddressV]);
    sd.w = Address(t[kTssAddressW]);
    sd.bias = Bits(t[kTssMipLodBias]);
    sd.min_lod = float(t[kTssMaxMipLevel]);
    sd.max_lod = mip ? VK_LOD_CLAMP_NONE : sd.min_lod;
    bool border = sd.u == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER || sd.v == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
                  sd.w == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    if (border) Color(t[kTssBorderColor], sd.border);
    if (stages.info[i].shadow) {
        // the console tests texel OP r, Vulkan tests r OP texel; both reversed (g_reversed_depth) keep the OP
        bool filtered = (lin(min) || lin(mag)) && depth_linear;
        sd.min = sd.mag = filtered ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sd.mip = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sd.compare = CmpFunc(s.rs[kRsShadowFunc]);
        sd.aniso = 1;
    }
    return sd;
}

// a stage without a texture reads zero from a stand in of its kind
void VulkanBackend::SetTextureViewsAndSamplers(const State& s, const Assembled& a, const DrawTextures& stages,
                                               Bindings& b) {
    bool fixed = !a.pretransformed && !((s.vs_handle & 1) && s.vs && !s.vs->program.empty());
    bool clamp = AnyStageWraps(s) && UnitTexcoords(a);
    uint32_t aniso = app::Get().aniso;
    for (int i = 0; i < int(kStages); i++) {
        b.views[i] = stages.view[i] ? stages.view[i] : dummy_[stages.info[i].kind].view;
        b.samplers[i] = EnsureSampler(StageSampler(s, i, stages, clamp, fixed, aniso, depth_linear_));
    }
}

// viewport covers the target, the guest viewport is in the shader; scissor clips to it
void VulkanBackend::SetViewportScissor(const State& s, uint32_t gw) {
    float W = float(bound_rt_ ? bound_rt_->w : bound_ds_->w);
    float H = float(bound_rt_ ? bound_rt_->h : bound_ds_->h);
    SetViewport(0, 0, W, H);
    SetScissor(ViewportScissorRect(s, gw, W, H));
}

void VulkanBackend::SetBlendFactorStencilRef(const State& s) {
    float bf[4];
    Color(SimpleState(s, kMBlendColor), bf);
    vkCmdSetBlendConstants(Cmd(), bf);
    vkCmdSetStencilReference(Cmd(), VK_STENCIL_FACE_FRONT_AND_BACK, SimpleState(s, kMStencilRef) & 0xFF);
}

void VulkanBackend::CaptureTextures(const State& s, const DrawTextures& stages) {
    for (int i = 0; i < int(kStages); i++) {
        TextureDesc d;
        if (!s.textures[size_t(i)] || !Describe(s.textures[size_t(i)], d)) continue;
        bool tg = targets_.count(SizedTargetKey(d.data, Format(d.format).depth, d.width, d.height));
        VkImageView view = stages.view[i];
        fprintf(cap_.file, " | t%d %08X fmt %X %ux%u%s%s", i, d.data, d.format, d.width, d.height,
                tg ? " target" : "", view ? "" : " unbound");
        if (!view || tg || stages.info[i].kind != kTex2D || !cap_.seen.insert(d.data).second) continue;
        StagePalette palette;
        ReadStagePalette(s, i, d, palette);
        cap_tex_.push_back({uint64_t(palette.va) << 32 | d.data, d.data, d.width, d.height});
    }
}

void VulkanBackend::DrawGeometry(const Assembled& a) {
    VkBuffer bufs[16];
    VkDeviceSize offsets[16];
    VkDeviceSize strides[16];
    for (uint32_t i = 0; i < a.buffer_count; i++) {
        const VertexBuffer& b = a.buffers[i];
        Alloc vb = Upload(b.bytes, 16);
        if (!vb.cpu) return;
        std::memcpy(vb.cpu, b.src, b.bytes);
        bufs[i] = vb.buffer;
        offsets[i] = vb.offset;
        strides[i] = b.stride;
    }
    if (ext_dyn_) {
        if (a.buffer_count) vkCmdBindVertexBuffers2(Cmd(), 0, a.buffer_count, bufs, offsets, nullptr, strides);
        vkCmdSetPrimitiveTopology(Cmd(), Topology(a));
    } else if (a.buffer_count) {
        // the pipeline carries the stride and exact topology
        vkCmdBindVertexBuffers(Cmd(), 0, a.buffer_count, bufs, offsets);
    }
    if (!a.index_count) {
        vkCmdDraw(Cmd(), a.draw_count, 1, 0, 0);
        return;
    }
    uint32_t ibytes = a.index_count * (a.index16 ? 2 : 4);
    Alloc ib = Upload(ibytes, 4);
    if (!ib.cpu) return;
    std::memcpy(ib.cpu, a.index_src, ibytes);
    vkCmdBindIndexBuffer(Cmd(), ib.buffer, ib.offset, a.index16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
    vkCmdDrawIndexed(Cmd(), a.index_count, 1, 0, a.base_vertex, 0);
}

void VulkanBackend::Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) {
    if (SpriteOnStage3(s, prim)) {
        Draw(SpriteStageZero(s), prim, start, count, indices);
        return;
    }
    PerfScope perf_draw{g_perf.draw};
    g_perf.draws++;
    if (cap_.file) CapStep(s.rt);
    if (DepthCopy(s)) return;
    Assembled& a = asm_;
    {
        PerfScope perf_assemble{g_perf.assemble};
        if (!Assemble(s, prim, start, count, indices, a)) return;
    }
    g_perf.verts += a.vertex_count;
    g_perf.raw += a.vertices.empty();
    // a level's first frame may draw everything once: past the ring every upload would be a buffer of its own
    if (CurrentFrame().used > kUploadSize - kUploadReserve) Submit(true);
    if (!BindTargets(s)) return;

    // vertex shader
    DrawShaders sh = ClassifyShaders(s, a, count);
    if (sh.prog) EnsureProgramHash(s);
    sh.vkey = VertexKey(s, a, sh);
    EnsureVertexShader(s, a, sh);

    // stage textures, then the pixel shader made for them
    DrawTextures stages;
    if (!BindStageTexturesAndTargets(s, stages)) return;
    PixelKey pk = MakePixelKey(s, stages.info);
    pk.quad = sh.quad;
    sh.pkey = Hash(&pk, sizeof(pk));
    EnsurePixelShader(pk, sh);
    if (!sh.vs_code || !sh.ps_code) return;

    // pipeline
    PsoKey k;
    BuildPipelineKey(s, a, sh.vh, sh.ph, k);
    k.sprite = sh.sprite;
    VkPipeline pipeline = EnsurePipeline(k, sh.vs_code, sh.ps_code);
    if (!pipeline) return;

    // constants, texture views and samplers, then the draw in its targets' instance
    GuestExtent size;
    SurfaceSize(bound_rt_ ? s.rt : s.zs, size.w, size.h);
    DrawConstants c{};
    Bindings b{};
    if (!UploadConstants(s, sh, k, stages, size, c, b)) return;
    if (cap_.file) {
        WriteDrawLine(cap_, s, {prim, count, bound_ds_ ? s.zs.data : 0}, k, c);
        CaptureTextures(s, stages);
        EndDrawLine(cap_, s, a, count, c);
        CaptureShaders(cap_, s, a, sh, pk);
    }
    SetTextureViewsAndSamplers(s, a, stages, b);
    BeginRendering(bound_rt_ ? &bound_rt_->img : nullptr, bound_ds_ ? &bound_ds_->img : nullptr);
    vkCmdBindPipeline(Cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    PushBindings(b);
    SetViewportScissor(s, size.w);
    SetBlendFactorStencilRef(s);

    // geometry, counted while the title runs a visibility test
    uint32_t query = BeginCountedDraw(s);
    DrawGeometry(a);
    EndCountedDraw(query);
}

// a draw while the title counts visible pixels gets an occlusion query of its own, kNoQuery otherwise; a query
// the GPU has not run since its last use leaves the draw uncounted
uint32_t VulkanBackend::BeginCountedDraw(const State& s) {
    if (!s.simple[kMCountEnable >> 2] || !query_pool_) return kNoQuery;
    uint32_t query = query_next_ % kQueries;
    if (query_value_[query] > Completed()) return kNoQuery;
    query_next_++;
    // the reset runs with the uploads, before the frame's commands
    vkCmdResetQueryPool(CurrentFrame().upload, query_pool_, query, 1);
    vkCmdBeginQuery(Cmd(), query_pool_, query, precise_ ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    query_value_[query] = value_ + 1;  // the next Submit signals it
    return query;
}

void VulkanBackend::EndCountedDraw(uint32_t query) {
    if (query == kNoQuery) return;
    vkCmdEndQuery(Cmd(), query_pool_, query);
    counted_.push_back({query, SamplesPerPixel()});
}

// the console counts its own pixels: the bound target's scale comes out
float VulkanBackend::SamplesPerPixel() const {
    const Target* t = bound_rt_ ? bound_rt_ : bound_ds_;
    if (!t || !t->gw || !t->gh) return 1;
    return float(t->w) * float(t->h) / (float(t->gw) * float(t->gh));
}

// reports whose queries the GPU has finished, in order, written as the console's GPU writes them: time, count, then 0
// for done
void VulkanBackend::DeliverReports() {
    constexpr uint32_t kTime = 0;
    constexpr uint32_t kTimeHigh = 4;
    constexpr uint32_t kCount = 8;
    constexpr uint32_t kStatus = 12;
    uint64_t done = Completed();
    while (!reports_.empty()) {
        const Report& r = reports_.front();
        double pixels = 0;
        for (const Query& q : r.queries) {
            uint64_t n = 0;
            if (query_value_[q.index] > done) return;
            VkResult got = vkGetQueryPoolResults(device_, query_pool_, q.index, 1, sizeof(n), &n, sizeof(n),
                                                 VK_QUERY_RESULT_64_BIT);
            if (got != VK_SUCCESS) return;
            pixels += double(n) / q.samples_per_pixel;
        }
        kernel::W32(r.va + kTime, uint32_t(presents_));
        kernel::W32(r.va + kTimeHigh, 0);
        kernel::W32(r.va + kCount, uint32_t(std::lround(pixels)));
        std::atomic_thread_fence(std::memory_order_release);
        kernel::W32(r.va + kStatus, 0);
        reports_.pop_front();
    }
}

// rs: the rects buffer, reused across targets; the instance drawing to t clears it, else one of its own
void VulkanBackend::ClearTarget(Target& t, const State& s, const ClearArgs& c, std::vector<RECT>& rs) {
    rs.clear();
    if (c.count && c.rects) {
        for (uint32_t i = 0; i < c.count; i++) {
            int32_t r[4];
            std::memcpy(r, c.rects + size_t(i) * sizeof(r), sizeof(r));
            rs.push_back(ScaledRect(t, r[0], r[1], r[2], r[3]));
        }
    } else {
        const auto& v = s.viewport;
        rs.push_back(ScaledRect(t, int(v.x), int(v.y), int(v.x + v.w), int(v.y + v.h)));
    }
    float col[4] = {};
    uint8_t mask = 0;
    if (!t.depth) {
        // pixels the CPU wrote before this clear go in first, a later upload would paint over the clear
        if (LatchCpuWrite(t)) UploadTarget(t, s.rt);
        Color(c.color, col);
        for (int i = 0; t.range != 1 && i < 3; i++) col[i] /= t.range;
        // D3DCLEAR_TARGET_R/G/B/A are bits 4 to 7, Vulkan's colour write mask has the same order
        mask = uint8_t((c.flags & kClearTarget) >> 4);
    }
    std::vector<VkClearRect> cr;
    for (const RECT& r : rs) {
        if (r.right > r.left && r.bottom > r.top) cr.push_back({Rect(r), 0, 1});
    }
    t.drawn = true;
    if (cr.empty()) return;
    if (!t.depth && mask != kAllChannels) {
        ClearChannels(t, col, mask, cr);
        return;
    }
    VkClearAttachment ca{};
    if (t.depth) {
        ca.aspectMask = ((c.flags & kClearZ) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                        ((c.flags & kClearStencil) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        ca.clearValue.depthStencil = {1 - std::clamp(c.z, 0.0f, 1.0f), c.stencil & 0xFF};
    } else {
        ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        std::memcpy(ca.clearValue.color.float32, col, sizeof(col));
    }
    bool open = rendering_ && (open_color_ == &t.img || open_depth_ == &t.img);
    if (!open) BeginRendering(t.depth ? nullptr : &t.img, t.depth ? &t.img : nullptr);
    vkCmdClearAttachments(Cmd(), 1, &ca, uint32_t(cr.size()), cr.data());
}

// a quad per rect, scissored to it, writing only the channels in mask
void VulkanBackend::ClearChannels(Target& t, const float col[4], uint8_t mask, const std::vector<VkClearRect>& cr) {
    VkPipeline p = EnsurePassPipeline({kClearHlsl, "vs", "psmain", t.img.format, false, mask});
    if (!p) return;
    BeginRendering(&t.img, nullptr);
    SetViewport(0, 0, float(t.w), float(t.h));
    const VkImageView none[kStages] = {};
    for (const VkClearRect& r : cr) {
        vkCmdSetScissor(Cmd(), 0, 1, &r.rect);
        DrawFullScreen(p, col, 4 * sizeof(float), none);
    }
}

void VulkanBackend::Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color,
                          float z, uint32_t stencil) {
    PerfScope perf_clear{g_perf.clear};
    if (cap_.file) {
        CapStep(s.rt);
        fprintf(cap_.file, "%04u clear rt %08X ds %08X flags %X color %08X z %.3f\n", cap_.i++, s.rt.data, s.zs.data,
                flags, color, z);
    }
    Target* rt = (flags & kClearTarget) ? EnsureTarget(s.rt, false) : nullptr;
    Target* ds = (flags & (kClearZ | kClearStencil)) ? EnsureTarget(s.zs, true) : nullptr;
    std::vector<RECT> rs;
    ClearArgs c{.count = count, .rects = rects, .flags = flags, .color = color, .z = z, .stencil = stencil};
    for (Target* t : {rt, ds}) {
        if (t) ClearTarget(*t, s, c, rs);
    }
}

// one Blit per rect: for formats or scales that differ
void VulkanBackend::CopyByDraw(Target& src_t, Target& dst_t, const CopyList& l) {
    Transition(src_t.img, kReadOnly);
    BeginRendering(&dst_t.img, nullptr);
    // the source in the guest pixels the rects use
    float gw = src_t.gw * l.kx;
    float gh = src_t.gh * l.ky;
    float src_scale = float(src_t.w) / gw;
    float dst_scale = float(dst_t.w) / dst_t.gw;
    bool listed = l.count && l.src_rects;
    uint32_t n = listed ? l.count : 1;
    for (uint32_t i = 0; i < n; i++) {
        float whole_w = std::min(gw, float(dst_t.gw));
        float whole_h = std::min(gh, float(dst_t.gh));
        DrawnRect r{.x0 = 0, .y0 = 0, .x1 = whole_w, .y1 = whole_h};
        if (listed) r = ReadDrawnRect(l.src_rects, l.dst_points, i);
        if (r.x1 <= r.x0 || r.y1 <= r.y0) continue;
        float x = r.dx * dst_scale;
        float y = r.dy * dst_scale;
        float w = (r.x1 - r.x0) * dst_scale;
        float h = (r.y1 - r.y0) * dst_scale;
        // a Vulkan scissor starts inside the target
        RECT scissor{std::max(LONG(x), 0L), std::max(LONG(y), 0L), std::min(LONG(x + w), LONG(dst_t.w)),
                     std::min(LONG(y + h), LONG(dst_t.h))};
        if (scissor.right <= scissor.left || scissor.bottom <= scissor.top) continue;
        SetViewport(x, y, w, h);
        SetScissor(scissor);
        float uv[4] = {r.x0 / gw, r.y0 / gh, (r.x1 - r.x0) / gw, (r.y1 - r.y0) / gh};
        uint32_t taps = uint32_t(std::ceil(std::max(src_scale / dst_scale, 1.0f) - kTapsSlack));
        Blit(src_t.img.view, uv, {.alpha = true, .taps = taps, .mul = 1 / dst_t.range, .rtv = dst_t.fmt});
    }
    dst_t.drawn = true;
}

// one image copy per rect, clamped to both targets
void VulkanBackend::CopyByRegion(Target& src_t, Target& dst_t, const CopyList& l) {
    Transition(src_t.img, kCopySource);
    Transition(dst_t.img, kCopyDest);
    EndRendering();
    float dst_scale = float(dst_t.w) / dst_t.gw;
    bool listed = l.count && l.src_rects;
    uint32_t n = listed ? l.count : 1;
    std::vector<VkImageCopy> regions;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t left = 0;
        uint32_t top = 0;
        uint32_t right = std::min(src_t.w, dst_t.w);
        uint32_t bottom = std::min(src_t.h, dst_t.h);
        uint32_t dx = 0;
        uint32_t dy = 0;
        if (listed) {
            GuestRect r = ReadGuestRect(l.src_rects, i);
            left = ScaleUnsigned(r.left, dst_scale);
            top = ScaleUnsigned(r.top, dst_scale);
            right = std::min(ScaleUnsigned(r.right, dst_scale), src_t.w);
            bottom = std::min(ScaleUnsigned(r.bottom, dst_scale), src_t.h);
            dx = left;
            dy = top;
            if (l.dst_points) {
                GuestPoint p = ReadGuestPoint(l.dst_points, i);
                dx = ScaleUnsigned(p.x, dst_scale);
                dy = ScaleUnsigned(p.y, dst_scale);
            }
        }
        if (right <= left || bottom <= top || dx >= dst_t.w || dy >= dst_t.h) continue;
        right = std::min(right, left + dst_t.w - dx);
        bottom = std::min(bottom, top + dst_t.h - dy);
        VkImageSubresourceLayers layer{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        regions.push_back({layer, {int32_t(left), int32_t(top), 0}, layer, {int32_t(dx), int32_t(dy), 0},
                           {right - left, bottom - top, 1}});
    }
    if (!regions.empty()) {
        vkCmdCopyImage(Cmd(), src_t.img.image, kCopySource, dst_t.img.image, kCopyDest, uint32_t(regions.size()),
                       regions.data());
    }
    dst_t.drawn = true;
}

void VulkanBackend::Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects,
                         uint32_t dst_points, float src_kx, float src_ky) {
    PerfScope perf_copy{g_perf.copy};
    Target* src_t = FindTarget(src, false);
    if (cap_.file) {
        const char* from = "memory";
        if (src_t) from = src_t->drawn ? "target" : "idle target";
        fprintf(cap_.file, "%04u copy %08X %s to %08X\n", cap_.i++, src.data, from, dst.data);
    }
    // pixels the CPU made: the copy happens in memory, textures and targets pick it up from there
    if (!src_t || !src_t->drawn) {
        if (CopySurfaceMemory(src, dst, count, src_rects, dst_points)) {
            if (Target* dst_t = FindTarget(dst, false)) UploadTarget(*dst_t, dst);
        }
        return;
    }
    Target* dst_t = EnsureTarget(dst, false);
    if (!dst_t || src_t == dst_t) return;
    CopyList l{.count = count, .src_rects = src_rects, .dst_points = dst_points, .kx = src_kx, .ky = src_ky};
    if (src_t->fmt != dst_t->fmt || src_kx != 1 || src_ky != 1) {
        // formats or scales differ: drawn across
        CopyByDraw(*src_t, *dst_t, l);
        return;
    }
    CopyByRegion(*src_t, *dst_t, l);
    if (cap_.file) {
        char name[32];
        snprintf(name, sizeof(name), "%04u_copy_%08X", cap_.i, dst_t->data);
        CapSave(*dst_t, name);
    }
}

void VulkanBackend::FinishCapture(const Surface& front) {
    CapStep(Surface{});
    if (Target* f = FindTarget(front, false)) CapSave(*f, "final");
    for (const CapTex& t : cap_tex_) {
        auto it = textures_.find(t.key);
        if (it == textures_.end()) continue;
        Tex& drawn = it->second.swap ? *it->second.swap : it->second;
        char name[32];
        snprintf(name, sizeof(name), "tex_%08X", t.data);
        CapSave(drawn.img, t.w, t.h, 1, name);
    }
    fclose(cap_.file);
    cap_.file = nullptr;
    cap_tex_.clear();
    LOGR("vulkan: frame captured to %s", cap_.dir.string().c_str());
}

// a factory made before Windows HDR was switched no longer tells
void VulkanBackend::DetectHdr() {
    HMONITOR mon = MonitorFromWindow(static_cast<HWND>(app::Window()), MONITOR_DEFAULTTONEAREST);
    if (factory_ && mon == hdr_mon_ && factory_->IsCurrent()) return;
    hdr_mon_ = mon;
    if (!factory_ || !factory_->IsCurrent()) {
        factory_.Reset();
        CreateDXGIFactory2(0, IID_PPV_ARGS(&factory_));
    }
    DXGI_OUTPUT_DESC1 desc{};
    bool found = factory_ && FindOutput(factory_.Get(), mon, desc);
    hdr_display_ = found && desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    paper_nits_ = SdrWhiteNits(mon);
    LOGR("Display HDR: %s, SDR white %.0f nits", hdr_display_ ? "on" : "off", paper_nits_);
}

void VulkanBackend::ResizeSwap() {
    RECT rc;
    GetClientRect(static_cast<HWND>(app::Window()), &rc);
    uint32_t w = uint32_t(std::max<LONG>(rc.right - rc.left, 0));
    uint32_t h = uint32_t(std::max<LONG>(rc.bottom - rc.top, 0));
    bool vsync = app::Get().vsync;
    minimized_ = !w || !h;
    if (minimized_) return;
    bool same = w == bb_w_ && h == bb_h_ && vsync == vsync_ && hdr_display_ == hdr_want_;
    if (swapchain_ && !swap_stale_ && same) return;
    CreateSwapChain(w, h, vsync, hdr_display_);
}

// the old swap chain goes once the GPU is idle; hdr: HDR10 where the window can show it, else SDR
bool VulkanBackend::CreateSwapChain(uint32_t w, uint32_t h, bool vsync, bool hdr) {
    vkDeviceWaitIdle(device_);
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_, surface_, &caps);
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) {
        extent.width = std::clamp(w, caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height = std::clamp(h, caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (!extent.width || !extent.height) {
        minimized_ = true;
        return false;
    }
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(physical_, surface_, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(n);
    vkGetPhysicalDeviceSurfaceFormatsKHR(physical_, surface_, &n, formats.data());
    auto has = [&](VkFormat format, VkColorSpaceKHR space) {
        auto match = [&](const VkSurfaceFormatKHR& f) { return f.format == format && f.colorSpace == space; };
        return std::any_of(formats.begin(), formats.end(), match);
    };
    VkFormat hdr_format = Vk(kHdr10Format);
    bool hdr10 = hdr && colorspace_ext_ && has(hdr_format, VK_COLOR_SPACE_HDR10_ST2084_EXT);
    if (!hdr10 && !has(kSwapFormat, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)) {
        LOGE("vulkan: the window can't show BGRA");
        return false;
    }
    VkFormat format = hdr10 ? hdr_format : kSwapFormat;
    // on screen, queued, drawing and recording: GPU bound, Acquire never waits for a vblank flip
    uint32_t images = std::max(caps.minImageCount + 1, 4u);
    if (caps.maxImageCount) images = std::min(images, caps.maxImageCount);
    VkCompositeAlphaFlagBitsKHR composite = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & composite)) {
        composite = VkCompositeAlphaFlagBitsKHR(caps.supportedCompositeAlpha & -caps.supportedCompositeAlpha);
    }
    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = surface_;
    ci.minImageCount = images;
    ci.imageFormat = format;
    ci.imageColorSpace = hdr10 ? VK_COLOR_SPACE_HDR10_ST2084_EXT : VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    ci.imageExtent = extent;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = composite;
    ci.presentMode = PresentMode(vsync);
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = swapchain_;
    VkSwapchainKHR fresh = VK_NULL_HANDLE;
    if (vkCreateSwapchainKHR(device_, &ci, nullptr, &fresh) != VK_SUCCESS) {
        LOGE("vulkan: no swap chain");
        return false;
    }
    DestroySwapImages();
    if (swapchain_) vkDestroySwapchainKHR(device_, swapchain_, nullptr);
    swapchain_ = fresh;
    vkGetSwapchainImagesKHR(device_, swapchain_, &n, nullptr);
    std::vector<VkImage> raw(n);
    vkGetSwapchainImagesKHR(device_, swapchain_, &n, raw.data());
    for (VkImage image : raw) {
        Image i;
        i.image = image;
        i.format = format;
        i.w = extent.width;
        i.h = extent.height;
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCreateImageView(device_, &vi, nullptr, &i.view);
        swap_images_.push_back(i);
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VkSemaphore s = VK_NULL_HANDLE;
        vkCreateSemaphore(device_, &si, nullptr, &s);
        rendered_.push_back(s);
    }
    bb_w_ = extent.width;
    bb_h_ = extent.height;
    vsync_ = vsync;
    hdr_want_ = hdr;
    hdr_out_ = hdr10;
    swap_stale_ = false;
    LOGR("vulkan: swap chain %ux%u, %u images, present mode %d", bb_w_, bb_h_, n, int(ci.presentMode));
    return true;
}

// tearing without vertical sync where the display allows it
VkPresentModeKHR VulkanBackend::PresentMode(bool vsync) {
    if (vsync) return VK_PRESENT_MODE_FIFO_KHR;
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(physical_, surface_, &n, nullptr);
    std::vector<VkPresentModeKHR> modes(n);
    vkGetPhysicalDeviceSurfacePresentModesKHR(physical_, surface_, &n, modes.data());
    for (VkPresentModeKHR m : {VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR}) {
        if (std::find(modes.begin(), modes.end(), m) != modes.end()) return m;
    }
    return VK_PRESENT_MODE_FIFO_KHR;
}

void VulkanBackend::DestroySwapImages() {
    for (Image& i : swap_images_) {
        DropFramebuffers(i.view);
        vkDestroyImageView(device_, i.view, nullptr);
    }
    swap_images_.clear();
    for (VkSemaphore s : rendered_) vkDestroySemaphore(device_, s, nullptr);
    rendered_.clear();
}

void VulkanBackend::UploadGammaRamp() {
    constexpr uint32_t kRampBytes = 256 * 4;  // one BGRA texel per ramp entry
    ramp_dirty_ = false;
    Alloc a = Upload(kRampBytes, 16);
    if (!a.cpu) return;
    bool identity = true;
    for (int i = 0; i < 256; i++) {
        uint8_t* p = a.cpu + i * 4;
        p[0] = ramp_[kRampBlue + i];
        p[1] = ramp_[kRampGreen + i];
        p[2] = ramp_[kRampRed + i];
        p[3] = 255;
        identity &= ramp_[kRampRed + i] == i && ramp_[kRampGreen + i] == i && ramp_[kRampBlue + i] == i;
    }
    gamma_ = !identity;
    UploadTransition(lut_, kCopyDest);
    VkBufferImageCopy c{a.offset, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {256, 1, 1}};
    vkCmdCopyBufferToImage(CurrentFrame().upload, a.buffer, lut_.image, kCopyDest, 1, &c);
    UploadTransition(lut_, kReadOnly);
}

// false when the swap chain is out of date: made again at the next present, this frame not shown
bool VulkanBackend::Acquire(VkSemaphore acquired, uint32_t& index) {
    VkResult r = vkAcquireNextImageKHR(device_, swapchain_, UINT64_MAX, acquired, VK_NULL_HANDLE, &index);
    if (r == VK_SUBOPTIMAL_KHR || r == VK_ERROR_OUT_OF_DATE_KHR) swap_stale_ = true;
    if (r == VK_ERROR_DEVICE_LOST) lost_ = true;
    return r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
}

void VulkanBackend::DrawFrame(Target* t, uint32_t index) {
    if (t) Transition(t->img, kReadOnly);
    Image& bb = swap_images_[index];
    // what the image held is not kept
    bb.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (hdr_out_) {
        // without its targets an HDR10 swap chain image stays black
        if (EnsureOutTargets()) {
            DrawHdr10Frame(t, bb);
        } else {
            ClearImage(bb);
        }
        Transition(bb, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        return;
    }
    BeginRendering(&bb, nullptr);
    VkClearAttachment black{VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
    black.clearValue.color.float32[3] = 1;
    VkClearRect all{{{0, 0}, {bb_w_, bb_h_}}, 0, 1};
    vkCmdClearAttachments(Cmd(), 1, &black, 1, &all);
    if (t) BlitFrame(*t);
    RenderUi();
    Transition(bb, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
}

// the frame and the panel targets at the swap chain's size
bool VulkanBackend::EnsureOutTargets() {
    if (out_[1].image && out_[1].w == bb_w_ && out_[1].h == bb_h_) return true;
    for (Image& o : out_) {
        Retire(o);
        if (!CreateImage({kSwapFormat, bb_w_, bb_h_, kColorUsage}, o)) return false;
    }
    return true;
}

// the frame and the panel each into a target of their own, then both into the swap chain image at SDR white
void VulkanBackend::DrawHdr10Frame(Target* t, Image& bb) {
    VkPipeline p = EnsurePassPipeline({kSdrHdr10Hlsl, "vs", "psmain", bb.format});
    if (!p) return;
    for (Image& o : out_) ClearImage(o);
    SetBlitTarget(out_[0]);
    if (t) BlitFrame(*t);
    SetBlitTarget(out_[1]);
    RenderUi();
    Transition(out_[0], kReadOnly);
    Transition(out_[1], kReadOnly);
    SetBlitTarget(bb);
    const VkImageView views[kStages] = {out_[0].view, out_[1].view};
    float c[4] = {paper_nits_};
    DrawFullScreen(p, c, sizeof(c), views);
}

void VulkanBackend::BlitFrame(Target& t) {
    // 16:9 when the console reports a widescreen display, else 4:3
    bool wide = app::Widescreen();
    float aspect = wide ? 16.0f / 9.0f : 4.0f / 3.0f;
    float w = float(bb_w_);
    float h = float(bb_h_);
    float vw = std::min(w, h * aspect);
    float vh = vw / aspect;
    float uv[4] = {0, 0, 1, 1};
    SetViewport((w - vw) / 2, (h - vh) / 2, vw, vh);
    SetScissor({0, 0, LONG(bb_w_), LONG(bb_h_)});
    Blit(t.img.view, uv, {.gamma = gamma_});
}

void VulkanBackend::RenderUi() {
    std::lock_guard lock(app::UiLock());
    ImGui_ImplVulkan_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    if (app::kGame.ui) app::kGame.ui(fps_);
    ImGui::Render();
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), Cmd());
}

void VulkanBackend::PresentImage(uint32_t index) {
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &rendered_[index];
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain_;
    pi.pImageIndices = &index;
    VkResult r = vkQueuePresentKHR(queue_, &pi);
    if (r == VK_SUBOPTIMAL_KHR || r == VK_ERROR_OUT_OF_DATE_KHR) swap_stale_ = true;
    if (r == VK_ERROR_DEVICE_LOST) lost_ = true;
}

// the frame slot after the GPU is done with what it held three presents ago
void VulkanBackend::ResetFrame() {
    Frame& f = CurrentFrame();
    WaitValue(f.value);
    RecycleFrame(f);
}

void VulkanBackend::ReleaseOldTextures() {
    constexpr uint64_t kSweepEvery = 60;    // presents between sweeps
    constexpr size_t kTexturesKept = 2048;  // no sweep below this many
    constexpr uint64_t kIdleFrames = 600;
    // textures unused for ten seconds go, levels stream theirs in and out
    if (presents_ % kSweepEvery != 0 || textures_.size() <= kTexturesKept) return;
    for (auto it = textures_.begin(); it != textures_.end();) {
        if (it->second.frame + kIdleFrames < presents_) {
            Retire(it->second.img);
            it = textures_.erase(it);
        } else {
            ++it;
        }
    }
}

void VulkanBackend::CountFps() {
    fps_n_++;
    auto now = std::chrono::steady_clock::now();
    double el = std::chrono::duration<double>(now - fps_t_).count();
    if (el >= 0.5) {
        fps_ = fps_n_ / el;
        fps_n_ = 0;
        fps_t_ = now;
    }
}

void VulkanBackend::Present(const Surface& front) {
    PerfScope perf_present{g_perf.present};
    if (cap_.file) {
        FinishCapture(front);
    } else if (g_capture.exchange(false) && CaptureOn()) {
        StartCapture(cap_);
    }
    DetectHdr();
    ResizeSwap();
    Target* t = EnsureTarget(front, false);
    if (t && LatchCpuWrite(*t)) UploadTarget(*t, front);
    if (ramp_dirty_) UploadGammaRamp();
    Frame& f = CurrentFrame();
    uint32_t index = 0;
    auto perf_swap = PerfClock::now();
    bool show = !minimized_ && swapchain_ && Acquire(f.acquired, index);
    g_perf.swap += PerfMs(perf_swap);
    if (show) DrawFrame(t, index);
    Presenting p{f.acquired, show ? rendered_[index] : VK_NULL_HANDLE};
    Submit(false, show ? &p : nullptr);
    present_value_[presents_ % (kFrames + 1)].store(value_);
    if (show) {
        perf_swap = PerfClock::now();
        PresentImage(index);
        g_perf.swap += PerfMs(perf_swap);
    }

    DeliverReports();
    presents_++;
    presents_seen_.store(presents_);
    frame_++;
    ResetFrame();
    ReleaseOldTextures();
    CountFps();
    if (diag::Perf()) LogPerf();
    ApplySettings();
}

// the slot is not reused before the caller's wait: the title runs at most one present ahead
void VulkanBackend::WaitGpuFrame(uint64_t n) { WaitValue(present_value_[n % (kFrames + 1)].load()); }

void VulkanBackend::ApplySettings() {
    if (texturedumper::Update()) ReleasePackTextures();
    float want = app::RenderScale(guest_h_);
    if (std::fabs(want - scale_) <= 1e-4f) return;
    ReleaseTargets();
    scale_ = want;
}

// filters src into down, a w x h BGRA image made on first use, left as a copy source
bool VulkanBackend::Shrink(Image& src, Image& down, uint32_t w, uint32_t h, const ShrinkOptions& o) {
    g_perf.shrinks++;
    if (!down.image && !CreateImage({kSwapFormat, w, h, kColorUsage}, down)) return false;
    Transition(src, kReadOnly);
    SetBlitTarget(down);
    float uv[4] = {0, 0, 1, 1};
    Blit(src.view, uv, {.alpha = true, .taps = o.taps, .mul = o.mul});
    Transition(down, kCopySource);
    return true;
}

// the target as a guest sized BGRA copy source: itself, or down holding it shrunk; null on failure
Image* VulkanBackend::PrepareCopySource(Target& t, Image& down) {
    if (t.w != t.gw || t.h != t.gh || t.fmt != kBgra) return Shrink(t.img, down, t.gw, t.gh, {}) ? &down : nullptr;
    Transition(t.img, kCopySource);
    return &t.img;
}

// rows packed, then made visible to the CPU for when the submit is done
void VulkanBackend::CopyToBuffer(Image& src, const Buffer& b, uint32_t w, uint32_t h) {
    Transition(src, kCopySource);
    EndRendering();
    VkBufferImageCopy c{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {w, h, 1}};
    vkCmdCopyImageToBuffer(Cmd(), src.image, kCopySource, b.buffer, 1, &c);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(Cmd(), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr,
                         0, nullptr);
}

// a BGRA copy source to the CPU, rows packed; waits for the GPU
bool VulkanBackend::ReadBack(Image& src, uint32_t w, uint32_t h, std::vector<uint8_t>& out) {
    Buffer rb;
    if (!CreateBuffer(uint64_t(w) * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, kHostRead, rb)) return false;
    CopyToBuffer(src, rb, w, h);
    Flush();
    out.assign(rb.mem.map, rb.mem.map + size_t(w) * h * 4);
    DestroyBuffer(rb);
    return true;
}

// the CPU reads a surface the GPU drew: bring the pixels back
void VulkanBackend::Sync(uint32_t data, uint32_t) {
    auto it = targets_.find(TargetMapKey(data, false));
    if (it == targets_.end() || !it->second.drawn || TargetStale(data)) return;
    PerfScope perf_sync{g_perf.sync};
    g_perf.syncs++;
    Target& t = it->second;
    Image down;
    Image* src = PrepareCopySource(t, down);
    std::vector<uint8_t> px;
    bool read = src && ReadBack(*src, t.gw, t.gh, px);
    Retire(down);
    if (!read) return;
    // color targets are 32 bit linear in guest memory, the pitch rounds to 64 bytes
    uint32_t pitch = GuestPitch(t.gw);
    uint8_t* guest = static_cast<uint8_t*>(kernel::HostPtr(data));
    for (uint32_t y = 0; y < t.gh; y++) std::memcpy(guest + size_t(y) * pitch, &px[size_t(y) * t.gw * 4], t.gw * 4);
    t.read = std::move(px);
    t.drawn = false;
    t.sig = MemSig(t.data, t.bytes);
}

// A NOOVERWRITE lock: the console reads whatever the GPU has finished, so a surface locked every frame gets the newest
// finished copy (a frame or two old) and the CPU never waits on the GPU; one locked now and then still waits in Sync
void VulkanBackend::SyncLate(uint32_t data) {
    if (!DeliverLate(data)) Sync(data, 0);
    RecordLate(data);
}

bool VulkanBackend::DeliverLate(uint32_t data) {
    std::lock_guard lock(late_lock_);
    auto it = late_.find(data);
    if (it == late_.end()) return false;
    Late& l = it->second;
    uint64_t done = Completed();
    uint64_t now = presents_seen_.load();
    int best = -1;
    for (int i = 0; i < kFrames; i++) {
        bool finished = l.value[i] && l.value[i] <= done;
        bool recent = now - l.frame[i] <= uint64_t(kFrames) + 1;
        bool newest = best < 0 || l.value[i] > l.value[best];
        if (finished && recent && newest) best = i;
    }
    if (best < 0) return false;
    if (l.value[best] > l.delivered) {
        const uint8_t* p = l.rb[best].mem.map;
        uint32_t pitch = GuestPitch(l.gw);
        uint8_t* dst = static_cast<uint8_t*>(kernel::HostPtr(data));
        for (uint32_t y = 0; y < l.gh; y++) std::memcpy(dst + size_t(y) * pitch, p + size_t(y) * l.gw * 4, l.gw * 4);
        l.delivered = l.value[best];
    }
    return true;
}

// a slot set for another size: its buffers go with the frame
void VulkanBackend::ResetLate(Late& l, const Target& t) {
    for (Buffer& b : l.rb) Retire(b);
    Retire(l.down);
    l = Late{};
    l.gw = t.gw;
    l.gh = t.gh;
}

// src into the readback buffer of the slot, made on first use
void VulkanBackend::RecordLateCopy(Late& l, uint32_t slot, Image& src) {
    Buffer& rb = l.rb[slot];
    if (!rb.buffer && !CreateBuffer(uint64_t(l.gw) * l.gh * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, kHostRead, rb)) {
        return;
    }
    CopyToBuffer(src, rb, l.gw, l.gh);
    l.value[slot] = value_ + 1;  // the next Submit signals it
    l.frame[slot] = presents_;
    l.next = (slot + 1) % kFrames;
}

void VulkanBackend::RecordLate(uint32_t data) {
    auto it = targets_.find(TargetMapKey(data, false));
    if (it == targets_.end() || TargetStale(data)) return;
    Target& t = it->second;
    PerfScope perf_sync{g_perf.sync};
    g_perf.lates++;
    // what DeliverLate or Sync left in guest memory is no CPU write to upload back
    t.sig = MemSig(t.data, t.bytes);
    t.read.clear();
    std::lock_guard lock(late_lock_);
    Late& l = late_[data];
    if (l.gw != t.gw || l.gh != t.gh) ResetLate(l, t);
    // a copy for a later lock, unless the GPU is a whole ring behind
    uint32_t slot = l.next;
    if (l.value[slot] > Completed()) return;
    Image* src = PrepareCopySource(t, l.down);
    if (src) RecordLateCopy(l, slot, *src);
}

// src shrunk to w x h, colour times mul, as name.bmp
void VulkanBackend::CapSave(Image& src, uint32_t w, uint32_t h, float mul, const char* name) {
    Image down;
    std::vector<uint8_t> px;
    if (Shrink(src, down, w, h, {.mul = mul}) && ReadBack(down, w, h, px)) WriteBmp(cap_, name, px, w, h);
    Retire(down);
}

void VulkanBackend::CapSave(Target& t, const char* name) { CapSave(t.img, t.gw, t.gh, t.depth ? 1 : t.range, name); }

// the frame moves to another target: save the one it leaves
void VulkanBackend::CapStep(const Surface& rt) {
    uint32_t d = rt.header ? mem::VirtualFromPhysical(rt.data) : 0;
    if (d == cap_.rt) return;
    auto it = targets_.find(TargetMapKey(cap_.rt, false));
    if (cap_.rt && it != targets_.end()) {
        char name[32];
        snprintf(name, sizeof(name), "%04u_%08X", cap_.i, cap_.rt);
        CapSave(it->second, name);
    }
    auto z = targets_.find(TargetMapKey(cap_.rt, true));
    if (cap_.rt && z != targets_.end()) {
        char name[32];
        snprintf(name, sizeof(name), "%04u_%08X_z", cap_.i, cap_.rt);
        CapSave(z->second, name);
    }
    cap_.rt = d;
}

void VulkanBackend::SetGamma(const uint8_t* ramp) {
    std::memcpy(ramp_, ramp, sizeof(ramp_));
    ramp_dirty_ = true;
}

}  // namespace

std::unique_ptr<Backend> CreateVulkanBackend() { return std::make_unique<VulkanBackend>(); }

// a running Vulkan renderer answers it; else an instance of its own looks, its instance functions left loaded for the
// next renderer to load over
bool VulkanSupported() {
    static const bool supported = [] {
        if (g_started > 0) return true;
        uint32_t version = 0;
        if (!LoadVulkan() || vkEnumerateInstanceVersion(&version) != VK_SUCCESS || version < VK_API_VERSION_1_1) {
            return false;
        }
        VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        ai.apiVersion = std::min<uint32_t>(std::max<uint32_t>(version, VK_API_VERSION_1_1), VK_API_VERSION_1_3);
        VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ci.pApplicationInfo = &ai;
        VkInstance instance = VK_NULL_HANDLE;
        if (vkCreateInstance(&ci, nullptr, &instance) != VK_SUCCESS) return false;
        LoadInstanceFunctions(instance);
        uint32_t n = 0;
        vkEnumeratePhysicalDevices(instance, &n, nullptr);
        std::vector<VkPhysicalDevice> devices(n);
        vkEnumeratePhysicalDevices(instance, &n, devices.data());
        bool any = false;
        for (VkPhysicalDevice pd : devices) {
            VkPhysicalDeviceProperties p;
            vkGetPhysicalDeviceProperties(pd, &p);
            any |= Usable(pd, p);
        }
        vkDestroyInstance(instance, nullptr);
        LOGR("Vulkan: %s", any ? "supported" : "no device has what the renderer needs");
        return any;
    }();
    return supported;
}

}  // namespace gpu
