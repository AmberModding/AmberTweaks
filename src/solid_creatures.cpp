// The materials of creatures can cut out transparent pixels, and nearly all of them ask for it, even
// when the texture has no transparent place. A shader that may drop pixels keeps the graphics chip
// from skipping hidden ones early, which costs most on phones. Such a creature is drawn with a copy
// of the pipeline whose shader keeps every pixel. Creatures with real cut-outs are drawn as before.
#include <vulkan/vulkan.h>

#include <mutex>
#include <unordered_map>
#include <vector>

#include "spirv.h"
#include "tweak.h"

namespace {

struct Module {
    VkShaderModule solid = VK_NULL_HANDLE;  // the same without the cut-out
    Slot alpha{};                           // the texture that decides about it
    bool skinned = false;                   // a vertex shader that moves the vertices with bones
};
struct Pipeline {
    VkPipeline solid;
    Slot alpha;
};

bool gOn;
std::mutex gLock;
std::unordered_map<VkShaderModule, Module> gModules;
std::unordered_map<VkPipeline, Pipeline> gPipelines;
std::unordered_map<VkImageView, bool> gSolidViews;  // views without transparent places

// Commands are recorded by one thread at a time.
struct {
    VkCommandBuffer buffer = VK_NULL_HANDLE;
    VkPipeline game = VK_NULL_HANDLE, bound = VK_NULL_HANDLE;
    Pipeline pipeline{};  // solid: null when there is none
} gNow;
struct Written {
    VkDescriptorSet set;
    uint32_t binding;
    VkImageView view;
};
std::vector<Written> gWritten;  // the textures of the next draw

PFN_vkCreateShaderModule gCreateModule;
PFN_vkDestroyShaderModule gDestroyModule;
PFN_vkCreateGraphicsPipelines gCreatePipelines;
PFN_vkDestroyPipeline gDestroyPipeline;
PFN_vkCreateImageView gCreateView;
PFN_vkDestroyImageView gDestroyView;
PFN_vkCmdBindPipeline gBindPipeline;
PFN_vkUpdateDescriptorSets gUpdateSets;
PFN_vkCmdBindDescriptorSets gBindSets;

VKAPI_ATTR VkResult VKAPI_CALL CreateModule(VkDevice device, const VkShaderModuleCreateInfo* info, const VkAllocationCallbacks* memory, VkShaderModule* out) {
    const VkResult result = gCreateModule(device, info, memory, out);
    if (result != VK_SUCCESS || !gOn) return result;
    Module m;
    Words code(info->pCode, info->pCode + info->codeSize / 4);
    if (KeepPixels(code, m.alpha)) {
        VkShaderModuleCreateInfo own = *info;
        own.codeSize = code.size() * 4;
        own.pCode = code.data();
        if (gCreateModule(device, &own, memory, &m.solid) != VK_SUCCESS) m.solid = VK_NULL_HANDLE;
    } else {
        m.skinned = ReadsBones(code);
    }
    if (m.solid || m.skinned) {
        std::lock_guard<std::mutex> lock(gLock);
        gModules[*out] = m;
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL DestroyModule(VkDevice device, VkShaderModule module, const VkAllocationCallbacks* memory) {
    VkShaderModule solid = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lock(gLock);
        const auto m = gModules.find(module);
        if (m != gModules.end()) solid = m->second.solid, gModules.erase(m);
    }
    if (solid) gDestroyModule(device, solid, memory);
    gDestroyModule(device, module, memory);
}

void AddSolid(VkDevice device, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo& info, const VkAllocationCallbacks* memory, VkPipeline pipeline) {
    std::vector<VkPipelineShaderStageCreateInfo> stages(info.pStages, info.pStages + info.stageCount);
    bool skinned = false;
    Module fragment;
    {
        std::lock_guard<std::mutex> lock(gLock);
        for (auto& stage : stages) {
            const auto m = gModules.find(stage.module);
            if (m == gModules.end()) continue;
            if (stage.stage == VK_SHADER_STAGE_VERTEX_BIT) skinned = m->second.skinned;
            if (stage.stage == VK_SHADER_STAGE_FRAGMENT_BIT && m->second.solid) fragment = m->second, stage.module = fragment.solid;
        }
    }
    if (!skinned || !fragment.solid) return;
    VkGraphicsPipelineCreateInfo own = info;
    own.pStages = stages.data();
    own.flags &= ~VK_PIPELINE_CREATE_DERIVATIVE_BIT;
    own.basePipelineHandle = VK_NULL_HANDLE;
    own.basePipelineIndex = -1;
    VkPipeline solid = VK_NULL_HANDLE;
    if (gCreatePipelines(device, cache, 1, &own, memory, &solid) != VK_SUCCESS) return;
    std::lock_guard<std::mutex> lock(gLock);
    gPipelines[pipeline] = {solid, fragment.alpha};
}

VKAPI_ATTR VkResult VKAPI_CALL CreatePipelines(VkDevice device, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo* infos,
                                               const VkAllocationCallbacks* memory, VkPipeline* out) {
    const VkResult result = gCreatePipelines(device, cache, n, infos, memory, out);
    if (result == VK_SUCCESS && gOn)
        for (uint32_t i = 0; i < n; ++i) AddSolid(device, cache, infos[i], memory, out[i]);
    return result;
}

VKAPI_ATTR void VKAPI_CALL DestroyPipeline(VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks* memory) {
    VkPipeline solid = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lock(gLock);
        const auto p = gPipelines.find(pipeline);
        if (p != gPipelines.end()) solid = p->second.solid, gPipelines.erase(p);
    }
    if (solid) gDestroyPipeline(device, solid, memory);
    gDestroyPipeline(device, pipeline, memory);
}

// Formats that hold no alpha are read as fully opaque.
bool Solid(const VkImageViewCreateInfo& info) {
    if (info.components.a == VK_COMPONENT_SWIZZLE_ONE) return true;
    if (info.components.a != VK_COMPONENT_SWIZZLE_IDENTITY && info.components.a != VK_COMPONENT_SWIZZLE_A) return false;
    switch (info.format) {
        case VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK:
        case VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK:
        case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
        case VK_FORMAT_BC1_RGB_SRGB_BLOCK: return true;
        default: return false;
    }
}

VKAPI_ATTR VkResult VKAPI_CALL CreateView(VkDevice device, const VkImageViewCreateInfo* info, const VkAllocationCallbacks* memory, VkImageView* out) {
    const VkResult result = gCreateView(device, info, memory, out);
    if (result == VK_SUCCESS && Solid(*info)) {
        std::lock_guard<std::mutex> lock(gLock);
        gSolidViews[*out] = true;
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL DestroyView(VkDevice device, VkImageView view, const VkAllocationCallbacks* memory) {
    {
        std::lock_guard<std::mutex> lock(gLock);
        gSolidViews.erase(view);
    }
    gDestroyView(device, view, memory);
}

VKAPI_ATTR void VKAPI_CALL BindPipeline(VkCommandBuffer buffer, VkPipelineBindPoint point, VkPipeline pipeline) {
    gBindPipeline(buffer, point, pipeline);
    if (point != VK_PIPELINE_BIND_POINT_GRAPHICS) return;
    gNow = {buffer, pipeline, pipeline, {}};
    if (!gOn) return;
    std::lock_guard<std::mutex> lock(gLock);
    const auto p = gPipelines.find(pipeline);
    if (p != gPipelines.end()) gNow.pipeline = p->second;
}

// The game writes the textures of a draw right before it binds them.
VKAPI_ATTR void VKAPI_CALL UpdateSets(VkDevice device, uint32_t n, const VkWriteDescriptorSet* writes, uint32_t copies, const VkCopyDescriptorSet* copy) {
    gUpdateSets(device, n, writes, copies, copy);
    if (!gNow.pipeline.solid) return;
    gWritten.clear();
    for (uint32_t i = 0; i < n; ++i)
        if (writes[i].descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && writes[i].dstBinding == gNow.pipeline.alpha.binding && writes[i].pImageInfo)
            gWritten.push_back({writes[i].dstSet, writes[i].dstBinding, writes[i].pImageInfo->imageView});
}

bool TextureIsSolid(uint32_t first, uint32_t n, const VkDescriptorSet* sets) {
    const Slot& alpha = gNow.pipeline.alpha;
    if (alpha.set < first || alpha.set - first >= n) return false;
    for (const Written& w : gWritten) {
        if (w.set != sets[alpha.set - first] || w.binding != alpha.binding) continue;
        std::lock_guard<std::mutex> lock(gLock);
        return gSolidViews.count(w.view) != 0;
    }
    return false;
}

VKAPI_ATTR void VKAPI_CALL BindSets(VkCommandBuffer buffer, VkPipelineBindPoint point, VkPipelineLayout layout, uint32_t first, uint32_t n,
                                    const VkDescriptorSet* sets, uint32_t offsets, const uint32_t* offset) {
    if (gNow.pipeline.solid && point == VK_PIPELINE_BIND_POINT_GRAPHICS && buffer == gNow.buffer) {
        const VkPipeline wanted = gOn && TextureIsSolid(first, n, sets) ? gNow.pipeline.solid : gNow.game;
        if (wanted != gNow.bound) gBindPipeline(buffer, point, gNow.bound = wanted);
    }
    gBindSets(buffer, point, layout, first, n, sets, offsets, offset);
}

template <class T>
T* Find(T& next, const char* symbol) {
    T* variable = Symbol<T*>(symbol);
    return variable && (next = *variable) ? variable : nullptr;
}

bool Install() {
    auto* createModule = Find(gCreateModule, "_ZN16VulkanDynamicAPI20vkCreateShaderModuleE");
    auto* destroyModule = Find(gDestroyModule, "_ZN16VulkanDynamicAPI21vkDestroyShaderModuleE");
    auto* createPipelines = Find(gCreatePipelines, "_ZN16VulkanDynamicAPI25vkCreateGraphicsPipelinesE");
    auto* destroyPipeline = Find(gDestroyPipeline, "_ZN16VulkanDynamicAPI17vkDestroyPipelineE");
    auto* createView = Find(gCreateView, "_ZN16VulkanDynamicAPI17vkCreateImageViewE");
    auto* destroyView = Find(gDestroyView, "_ZN16VulkanDynamicAPI18vkDestroyImageViewE");
    auto* bindPipeline = Find(gBindPipeline, "_ZN16VulkanDynamicAPI17vkCmdBindPipelineE");
    auto* updateSets = Find(gUpdateSets, "_ZN16VulkanDynamicAPI22vkUpdateDescriptorSetsE");
    auto* bindSets = Find(gBindSets, "_ZN16VulkanDynamicAPI23vkCmdBindDescriptorSetsE");
    if (!createModule || !destroyModule || !createPipelines || !destroyPipeline || !createView || !destroyView || !bindPipeline || !updateSets || !bindSets) return false;
    *createModule = CreateModule;
    *destroyModule = DestroyModule;
    *createPipelines = CreatePipelines;
    *destroyPipeline = DestroyPipeline;
    *createView = CreateView;
    *destroyView = DestroyView;
    *bindPipeline = BindPipeline;
    *updateSets = UpdateSets;
    *bindSets = BindSets;
    return true;
}

}  // namespace

Tweak gSolidCreatures{"solid_creatures", Install, false, [](bool on) { gOn = on; }};
