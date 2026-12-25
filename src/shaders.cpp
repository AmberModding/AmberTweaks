// The shaders of the game are compiled in advance and the same for every device. They are rewritten
// (spirv.cpp) when the game hands them to the graphics driver, which happens once for each.
#include <vulkan/vulkan.h>

#include "spirv.h"
#include "tweak.h"

namespace {

bool gGather, gRelax;  // for the shaders created from now on
PFN_vkCreateShaderModule gCreate;

VKAPI_ATTR VkResult VKAPI_CALL CreateModule(VkDevice device, const VkShaderModuleCreateInfo* info, const VkAllocationCallbacks* memory, VkShaderModule* out) {
    const bool gather = gGather, relax = gRelax;
    if (gather || relax) {
        Words code(info->pCode, info->pCode + info->codeSize / 4);
        bool changed = gather && GatherShadows(code);
        changed |= relax && RelaxColors(code);
        if (changed) {
            VkShaderModuleCreateInfo own = *info;
            own.codeSize = code.size() * 4;
            own.pCode = code.data();
            if (gCreate(device, &own, memory, out) == VK_SUCCESS) return VK_SUCCESS;
        }
    }
    return gCreate(device, info, memory, out);
}

bool Install() {
    if (gCreate) return true;
    auto* function = Symbol<PFN_vkCreateShaderModule*>("_ZN16VulkanDynamicAPI20vkCreateShaderModuleE");
    if (!function || !*function) return false;
    gCreate = *function;
    __atomic_store_n(function, CreateModule, __ATOMIC_RELEASE);
    return true;
}

}  // namespace

Tweak gShadowGather{"shadow_gather", Install, false, [](bool on) { gGather = on; }};
Tweak gHalfPrecision{"half_precision", Install, false, [](bool on) { gRelax = on; }};
