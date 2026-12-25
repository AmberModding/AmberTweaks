// The visible plants of one mesh are rarely next to each other in its instance buffer. The game
// draws every stretch of them on its own and sets everything up again each time: descriptors, vertex
// and index buffers. Nothing but the range differs, so here only the first stretch is set up.
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdint>

#include "tweak.h"

namespace {

template <class T>
T& At(void* p, size_t offset) { return *reinterpret_cast<T*>(static_cast<char*>(p) + offset); }

// FMeshBatch
constexpr size_t kElements = 96;  // null: the only one is inside, at 0
constexpr size_t kBits = 116;     // 0: draws from memory, 7..12: primitive type

struct Element {  // FMeshBatchElement
    char a[16];
    void* indexBuffer;
    const uint32_t* runs;  // first and last instance of each
    char b[16];
    uint32_t firstIndex, primitives, runCount, minVertex, maxVertex;
    int baseVertex;
    char c[18];
    uint16_t bits;
    char d[4];
};
static_assert(sizeof(Element) == 96);
constexpr uint16_t kIsRuns = 0x800;

constexpr size_t kContext = 32;  // FRHICommandList
constexpr int kDrawIndexed = 77;  // virtual function of IRHICommandContext

// FVulkanCommandListContext
constexpr size_t kImmediate = 40;
constexpr size_t kCountsDraws = 872;
constexpr size_t kBuffers = 360;
constexpr size_t kActiveBuffer = 48;  // FVulkanCommandBufferManager
constexpr size_t kHandle = 64;        // FVulkanCmdBuffer

void (*gDrawMesh)(void*, void*, void*, int, bool);
void* gVulkanDraw;
PFN_vkCmdDrawIndexed* gCmdDrawIndexed;
bool gOn;

void DrawMesh(void* policy, void* list, void* batch, int index, bool stereo) {
    Element* elements = At<Element*>(batch, kElements);
    Element& e = (elements ? elements : static_cast<Element*>(batch))[index];
    void* context = At<void*>(list, kContext);
    const uint32_t bits = At<uint32_t>(batch, kBits);
    if (!gOn || !(e.bits & kIsRuns) || e.runCount < 2 || !e.indexBuffer || (bits & 1) || (bits >> 7 & 0x3f) != 0 ||
        At<void**>(context, 0)[kDrawIndexed] != gVulkanDraw || (At<bool>(context, kImmediate) && At<bool>(context, kCountsDraws)))
        return gDrawMesh(policy, list, batch, index, stereo);

    const uint32_t count = e.runCount;
    e.runCount = 1;
    gDrawMesh(policy, list, batch, index, stereo);
    e.runCount = count;

    const VkCommandBuffer buffer = At<VkCommandBuffer>(At<void*>(At<void*>(context, kBuffers), kActiveBuffer), kHandle);
    for (uint32_t i = 1; i < count; ++i) {
        const uint32_t first = e.runs[2 * i], last = e.runs[2 * i + 1];
        (*gCmdDrawIndexed)(buffer, 3 * e.primitives, std::max(last + 1 - first, 1u), e.firstIndex, 0, first);
    }
}

bool Install() {
    void* drawMesh = Symbol<void*>("_ZNK18FMeshDrawingPolicy8DrawMeshER15FRHICommandListRK10FMeshBatchib");
    gVulkanDraw = Symbol<void*>("_ZN25FVulkanCommandListContext23RHIDrawIndexedPrimitiveEP15FRHIIndexBufferjijjjjj");
    gCmdDrawIndexed = Symbol<PFN_vkCmdDrawIndexed*>("_ZN16VulkanDynamicAPI16vkCmdDrawIndexedE");
    const bool* firstInstance = Symbol<bool*>("GRHISupportsFirstInstance");
    if (!drawMesh || !gVulkanDraw || !gCmdDrawIndexed || !firstInstance || !*firstInstance) return false;
    gDrawMesh = reinterpret_cast<decltype(gDrawMesh)>(api->inline_hook(drawMesh, reinterpret_cast<void*>(DrawMesh)));
    return gDrawMesh != nullptr;
}

void Changed(bool on) { gOn = on; }

}  // namespace

Tweak gFoliageDraws{"foliage_draws", Install, false, Changed};
