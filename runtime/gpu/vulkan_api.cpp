#include "gpu/vulkan_api.h"

namespace gpu {

#define VK_DEFINE_FUNCTION(name) PFN_##name name = nullptr;
PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
VK_GLOBAL_FUNCTIONS(VK_DEFINE_FUNCTION)
VK_INSTANCE_FUNCTIONS(VK_DEFINE_FUNCTION)
VK_DEVICE_FUNCTIONS(VK_DEFINE_FUNCTION)
VK_OPTIONAL_FUNCTIONS(VK_DEFINE_FUNCTION)
#undef VK_DEFINE_FUNCTION

bool LoadVulkan() {
    // kept to the exit: a renderer swapped in later loads it again
    static HMODULE dll = LoadLibraryW(L"vulkan-1.dll");
    if (!dll) return false;
    auto proc = reinterpret_cast<void*>(GetProcAddress(dll, "vkGetInstanceProcAddr"));
    vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(proc);
    if (!vkGetInstanceProcAddr) return false;
#define VK_LOAD_GLOBAL(name) name = reinterpret_cast<PFN_##name>(vkGetInstanceProcAddr(nullptr, #name));
    VK_GLOBAL_FUNCTIONS(VK_LOAD_GLOBAL)
#undef VK_LOAD_GLOBAL
    return vkCreateInstance && vkEnumerateInstanceExtensionProperties && vkEnumerateInstanceVersion;
}

void LoadInstanceFunctions(VkInstance instance) {
#define VK_LOAD_INSTANCE(name) name = reinterpret_cast<PFN_##name>(vkGetInstanceProcAddr(instance, #name));
    VK_INSTANCE_FUNCTIONS(VK_LOAD_INSTANCE)
#undef VK_LOAD_INSTANCE
}

const char* LoadDeviceFunctions(VkDevice device) {
    const char* missing = nullptr;
#define VK_LOAD_DEVICE(name)                                                      \
    name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(device, #name));     \
    if (!name && !missing) missing = #name;
    VK_DEVICE_FUNCTIONS(VK_LOAD_DEVICE)
#undef VK_LOAD_DEVICE
    // Optional: a 1.1 device may name the same entry point with its extension suffix, or lack it entirely.
#define VK_LOAD_OPTIONAL(name) name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(device, #name));
    VK_OPTIONAL_FUNCTIONS(VK_LOAD_OPTIONAL)
#undef VK_LOAD_OPTIONAL
#define VK_ALIAS_CORE(core, suffix) \
    if (!core && suffix) core = reinterpret_cast<PFN_##core>(suffix)
    VK_ALIAS_CORE(vkCmdBeginRendering, vkCmdBeginRenderingKHR);
    VK_ALIAS_CORE(vkCmdEndRendering, vkCmdEndRenderingKHR);
    VK_ALIAS_CORE(vkWaitSemaphores, vkWaitSemaphoresKHR);
    VK_ALIAS_CORE(vkGetSemaphoreCounterValue, vkGetSemaphoreCounterValueKHR);
    VK_ALIAS_CORE(vkCmdBindVertexBuffers2, vkCmdBindVertexBuffers2EXT);
    VK_ALIAS_CORE(vkCmdSetPrimitiveTopology, vkCmdSetPrimitiveTopologyEXT);
#undef VK_ALIAS_CORE
    return missing;
}

}  // namespace gpu
