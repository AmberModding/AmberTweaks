// The render thread spends much of a frame inside the graphics driver. Here it only writes its
// Vulkan calls down, and a thread of its own makes them, in the same order.
//
//   submit_thread   finished frames: vkQueueSubmit, vkQueuePresentKHR (one frame ahead at most)
//   draw_thread     everything recorded into command buffers, descriptor updates, deleted objects;
//                   the framebuffers of the screen, which the game makes anew every frame, are kept
//
// The game calls Vulkan through variables, so nothing is patched: they point here. A call that is
// not written down either does not depend on the ones that are, or waits for them first.
#include <pthread.h>
#include <sys/resource.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

#include "tweak.h"

namespace {

// Written down: all arguments are plain values.
#define PLAIN(X)                                                                                   \
    X(vkEndCommandBuffer) X(vkResetCommandBuffer) X(vkCmdEndRenderPass) X(vkCmdBindPipeline)       \
    X(vkCmdBindIndexBuffer) X(vkCmdDraw) X(vkCmdDrawIndexed) X(vkCmdDrawIndirect)                  \
    X(vkCmdDrawIndexedIndirect) X(vkCmdDispatch) X(vkCmdDispatchIndirect)                          \
    X(vkCmdSetStencilReference) X(vkCmdFillBuffer) X(vkCmdBeginQuery) X(vkCmdEndQuery)             \
    X(vkCmdResetQueryPool) X(vkCmdWriteTimestamp) X(vkCmdCopyQueryPoolResults) X(vkCmdSetEvent)    \
    X(vkCmdResetEvent) X(vkCmdNextSubpass) X(vkCmdSetLineWidth) X(vkCmdSetDepthBias)               \
    X(vkCmdSetDepthBounds) X(vkCmdSetStencilCompareMask) X(vkCmdSetStencilWriteMask)
// Written down with what the arguments point to.
#define COPIED(X)                                                                                  \
    X(vkBeginCommandBuffer) X(vkResetFences) X(vkUpdateDescriptorSets) X(vkCmdBeginRenderPass)     \
    X(vkCmdBindDescriptorSets) X(vkCmdBindVertexBuffers) X(vkCmdSetViewport) X(vkCmdSetScissor)    \
    X(vkCmdPipelineBarrier) X(vkCmdCopyBuffer) X(vkCmdCopyBufferToImage) X(vkCmdCopyImage)         \
    X(vkCmdCopyImageToBuffer) X(vkCmdBlitImage) X(vkCmdResolveImage) X(vkCmdClearAttachments)      \
    X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage)
// Written down: the calls before may still use the object.
#define DELETED(X)                                                                                 \
    X(vkDestroyBuffer) X(vkDestroyBufferView) X(vkDestroyImage) X(vkDestroyImageView)              \
    X(vkDestroyFramebuffer) X(vkDestroyRenderPass) X(vkDestroySampler) X(vkDestroyPipeline)        \
    X(vkDestroyPipelineLayout) X(vkDestroyDescriptorSetLayout) X(vkDestroyFence)                   \
    X(vkDestroySemaphore) X(vkDestroyEvent) X(vkDestroyQueryPool) X(vkFreeMemory)
// Wait until everything written down is done.
#define WAITING(X)                                                                                 \
    X(vkAllocateCommandBuffers) X(vkFreeCommandBuffers) X(vkResetCommandPool)                      \
    X(vkDestroyCommandPool) X(vkFreeDescriptorSets) X(vkResetDescriptorPool)                       \
    X(vkDestroyDescriptorPool) X(vkCmdUpdateBuffer) X(vkCmdPushConstants)                          \
    X(vkCmdSetBlendConstants) X(vkCmdWaitEvents) X(vkCmdExecuteCommands) X(vkWaitForFences)        \
    X(vkQueueWaitIdle) X(vkDeviceWaitIdle) X(vkQueueBindSparse) X(vkDestroySwapchainKHR)           \
    X(vkCreateSwapchainKHR)
#define OWN(X)                                                                                     \
    X(vkQueueSubmit) X(vkQueuePresentKHR) X(vkAcquireNextImageKHR) X(vkGetFenceStatus)             \
    X(vkGetSwapchainImagesKHR) X(vkCreateImageView) X(vkCreateFramebuffer)
#define ALL(X) PLAIN(X) COPIED(X) DELETED(X) WAITING(X) OWN(X)

struct Functions {
#define X(name) PFN_##name name;
    ALL(X)
#undef X
} gDriver;

// ---- the calls written down: a ring of commands, one thread writes, one reads

struct Command {
    void (*run)(Command*);
    uint32_t size;
};

constexpr uint64_t kRing = 4 << 20;    // power of two
constexpr uint64_t kWake = 96 << 10;   // the thread is woken for this much, and for every submit

alignas(64) uint8_t gRing[kRing];
alignas(64) std::atomic<uint64_t> gTail{0};  // written
alignas(64) std::atomic<uint64_t> gHead{0};  // done
alignas(64) uint64_t gWoken = 0;             // gTail when the thread was woken last
uint64_t gCalls = 0;                         // end of the last call that is not a submit
uint64_t gPresent = 0;                       // end of the last present
std::atomic<int> gWriter{0};                 // the thread that writes

std::mutex gMutex;
std::condition_variable gAdded, gDone;
std::atomic<bool> gAsleep{false};
std::atomic<int> gWaiting{0};
std::mutex gSwapchain;  // held while an image is taken or shown

bool gStarted = false;
bool gWantDraw = false;
std::atomic<bool> gSubmit{false}, gDraw{false};
std::atomic<VkResult> gSubmitResult{VK_SUCCESS}, gPresentResult{VK_SUCCESS};

void* Work(void*) {
    pthread_setname_np(pthread_self(), "SubmitThread");
    setpriority(PRIO_PROCESS, 0, -10);  // as the game's render thread
    uint64_t head = 0, tail = 0;
    for (;;) {
        if (head == tail && head == (tail = gTail.load(std::memory_order_acquire))) {
            std::unique_lock<std::mutex> lock(gMutex);
            gAsleep = true;
            gAdded.wait(lock, [&] { return head != (tail = gTail.load()); });
            gAsleep = false;
        }
        Command* c = reinterpret_cast<Command*>(gRing + head % kRing);
        const uint32_t size = c->size;
        if (c->run) c->run(c);
        gHead = head += size;
        if (gWaiting.load()) {
            std::lock_guard<std::mutex> lock(gMutex);
            gDone.notify_all();
        }
    }
}

void Wake(uint64_t tail) {
    gWoken = tail;
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (!gAsleep.load()) return;
    std::lock_guard<std::mutex> lock(gMutex);
    gAdded.notify_one();
}

void WaitUntil(uint64_t position) {
    if (gHead.load(std::memory_order_acquire) >= position) return;
    std::unique_lock<std::mutex> lock(gMutex);
    ++gWaiting;
    gAdded.notify_one();
    gDone.wait(lock, [&] { return gHead.load() >= position; });
    --gWaiting;
}

void Finish() { WaitUntil(gTail.load(std::memory_order_acquire)); }

// Room for a command and `extra` bytes after it. Nothing else may be written before Add().
void* Room(size_t size) {
    size = (size + 15) & ~size_t{15};
    uint64_t tail = gTail.load(std::memory_order_relaxed);
    const uint64_t left = kRing - tail % kRing;
    if (left < size) {  // does not fit before the end of the ring
        WaitUntil(tail + left > kRing ? tail + left - kRing : 0);
        Command* skip = reinterpret_cast<Command*>(gRing + tail % kRing);
        skip->run = nullptr;
        skip->size = static_cast<uint32_t>(left);
        gTail.store(tail += left);
    }
    if (tail + size > kRing) WaitUntil(tail + size - kRing);
    Command* c = reinterpret_cast<Command*>(gRing + tail % kRing);
    c->size = static_cast<uint32_t>(size);
    return c;
}

template <class T>
void Add(T* command, void (*run)(T*), bool wake = false) {
    command->run = reinterpret_cast<void (*)(Command*)>(run);
    const uint64_t tail = gTail.load(std::memory_order_relaxed) + command->size;
    gTail.store(tail);
    if (!wake) gCalls = tail;
    if (wake || tail - gWoken >= kWake) Wake(tail);
}

// Whether to write this call down. If not, those written down before are done first.
bool Drawing() {
    if (gDraw.load(std::memory_order_relaxed)) return true;
    if (gHead.load(std::memory_order_acquire) < gCalls) WaitUntil(gCalls);
    return false;
}

// A command with its array(s) behind it.
template <class T>
T* New(size_t extra) { return static_cast<T*>(Room(sizeof(T) + extra)); }

template <class T>
T* Put(void*& at, const T* from, size_t n) {
    static_assert(alignof(T) <= 8);
    T* to = static_cast<T*>(at);
    std::memcpy(to, from, n * sizeof(T));
    at = static_cast<uint8_t*>(at) + ((n * sizeof(T) + 7) & ~size_t{7});
    return to;
}
template <class T>
size_t Bytes(size_t n) { return (n * sizeof(T) + 7) & ~size_t{7}; }

// ---- the functions

template <auto Function>
struct Of;
template <class R, class... A, R (*Functions::*Function)(A...)>
struct Of<Function> {
    struct Call : Command {
        std::tuple<A...> args;
    };
    static void Run(Call* c) { std::apply(gDriver.*Function, c->args); }
    static R Write(A... a) {
        Call* c = New<Call>(0);
        new (&c->args) std::tuple<A...>(a...);
        Add(c, Run);
        return R();  // VK_SUCCESS
    }

    static R Plain(A... a) {
        if (!Drawing()) return (gDriver.*Function)(a...);
        return Write(a...);
    }
    static R Deleted(A... a) {
        if (Drawing()) {
            if (gettid() == gWriter.load(std::memory_order_relaxed)) return Write(a...);
            Finish();
        }
        return (gDriver.*Function)(a...);
    }
    static R Waiting(A... a) {
        Finish();
        return (gDriver.*Function)(a...);
    }
};

VkResult Begin(VkCommandBuffer cb, const VkCommandBufferBeginInfo* info) {
    gWriter.store(gettid(), std::memory_order_relaxed);
    if (!Drawing()) return gDriver.vkBeginCommandBuffer(cb, info);
    if (info->pNext || info->pInheritanceInfo) {
        Finish();
        return gDriver.vkBeginCommandBuffer(cb, info);
    }
    struct Call : Command { VkCommandBuffer cb; VkCommandBufferBeginInfo info; };
    Call* c = New<Call>(0);
    c->cb = cb;
    c->info = *info;
    Add<Call>(c, [](Call* c) { gDriver.vkBeginCommandBuffer(c->cb, &c->info); });
    return VK_SUCCESS;
}

// Only what the driver looks at for the type of each write.
struct Write {
    VkDescriptorSet set;
    uint32_t binding;
    VkDescriptorType type;
    union {
        VkDescriptorImageInfo image;
        VkDescriptorBufferInfo buffer;
        VkBufferView view;
    };
};

void UpdateDescriptorSets(VkDevice device, uint32_t n, const VkWriteDescriptorSet* w, uint32_t copies, const VkCopyDescriptorSet* copy) {
    if (!Drawing()) return gDriver.vkUpdateDescriptorSets(device, n, w, copies, copy);
    constexpr uint32_t kMax = 64;
    bool simple = !copies && n <= kMax;
    for (uint32_t i = 0; simple && i < n; ++i) simple = w[i].descriptorCount == 1 && !w[i].dstArrayElement && !w[i].pNext;
    if (!simple) {
        Finish();
        return gDriver.vkUpdateDescriptorSets(device, n, w, copies, copy);
    }
    struct Call : Command { VkDevice device; uint32_t n; Write w[]; };
    Call* c = New<Call>(n * sizeof(Write));
    c->device = device;
    c->n = n;
    for (uint32_t i = 0; i < n; ++i) {
        Write& to = c->w[i];
        to.set = w[i].dstSet;
        to.binding = w[i].dstBinding;
        to.type = w[i].descriptorType;
        switch (to.type) {
            case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
            case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
                to.view = *w[i].pTexelBufferView;
                break;
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
                to.buffer = *w[i].pBufferInfo;
                break;
            default:
                to.image = *w[i].pImageInfo;
        }
    }
    Add<Call>(c, [](Call* c) {
        VkWriteDescriptorSet w[kMax];
        for (uint32_t i = 0; i < c->n; ++i) {
            Write& from = c->w[i];
            w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, from.set, from.binding, 0, 1, from.type, &from.image, &from.buffer, &from.view};
        }
        gDriver.vkUpdateDescriptorSets(c->device, c->n, w, 0, nullptr);
    });
}

void BeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo* info, VkSubpassContents contents) {
    if (!Drawing()) return gDriver.vkCmdBeginRenderPass(cb, info, contents);
    if (info->pNext) {
        Finish();
        return gDriver.vkCmdBeginRenderPass(cb, info, contents);
    }
    struct Call : Command { VkCommandBuffer cb; VkRenderPassBeginInfo info; VkSubpassContents contents; };
    Call* c = New<Call>(Bytes<VkClearValue>(info->clearValueCount));
    void* at = c + 1;
    c->cb = cb;
    c->info = *info;
    c->info.pClearValues = Put(at, info->pClearValues, info->clearValueCount);
    c->contents = contents;
    Add<Call>(c, [](Call* c) { gDriver.vkCmdBeginRenderPass(c->cb, &c->info, c->contents); });
}

void BindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint point, VkPipelineLayout layout, uint32_t first, uint32_t n, const VkDescriptorSet* sets, uint32_t m, const uint32_t* offsets) {
    if (!Drawing()) return gDriver.vkCmdBindDescriptorSets(cb, point, layout, first, n, sets, m, offsets);
    struct Call : Command { VkCommandBuffer cb; VkPipelineLayout layout; VkPipelineBindPoint point; uint32_t first, n, m; const VkDescriptorSet* sets; const uint32_t* offsets; };
    Call* c = New<Call>(Bytes<VkDescriptorSet>(n) + Bytes<uint32_t>(m));
    void* at = c + 1;
    c->cb = cb;
    c->layout = layout;
    c->point = point;
    c->first = first;
    c->n = n;
    c->m = m;
    c->sets = Put(at, sets, n);
    c->offsets = Put(at, offsets, m);
    Add<Call>(c, [](Call* c) { gDriver.vkCmdBindDescriptorSets(c->cb, c->point, c->layout, c->first, c->n, c->sets, c->m, c->offsets); });
}

void BindVertexBuffers(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer* buffers, const VkDeviceSize* offsets) {
    if (!Drawing()) return gDriver.vkCmdBindVertexBuffers(cb, first, n, buffers, offsets);
    struct Call : Command { VkCommandBuffer cb; uint32_t first, n; const VkBuffer* buffers; const VkDeviceSize* offsets; };
    Call* c = New<Call>(Bytes<VkBuffer>(n) + Bytes<VkDeviceSize>(n));
    void* at = c + 1;
    c->cb = cb;
    c->first = first;
    c->n = n;
    c->buffers = Put(at, buffers, n);
    c->offsets = Put(at, offsets, n);
    Add<Call>(c, [](Call* c) { gDriver.vkCmdBindVertexBuffers(c->cb, c->first, c->n, c->buffers, c->offsets); });
}

void PipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags from, VkPipelineStageFlags to, VkDependencyFlags flags, uint32_t n, const VkMemoryBarrier* memory, uint32_t m, const VkBufferMemoryBarrier* buffers, uint32_t k, const VkImageMemoryBarrier* images) {
    if (!Drawing()) return gDriver.vkCmdPipelineBarrier(cb, from, to, flags, n, memory, m, buffers, k, images);
    struct Call : Command { VkCommandBuffer cb; VkPipelineStageFlags from, to; VkDependencyFlags flags; uint32_t n, m, k; const VkMemoryBarrier* memory; const VkBufferMemoryBarrier* buffers; const VkImageMemoryBarrier* images; };
    Call* c = New<Call>(Bytes<VkMemoryBarrier>(n) + Bytes<VkBufferMemoryBarrier>(m) + Bytes<VkImageMemoryBarrier>(k));
    void* at = c + 1;
    c->cb = cb;
    c->from = from;
    c->to = to;
    c->flags = flags;
    c->n = n;
    c->m = m;
    c->k = k;
    c->memory = Put(at, memory, n);
    c->buffers = Put(at, buffers, m);
    c->images = Put(at, images, k);
    Add<Call>(c, [](Call* c) { gDriver.vkCmdPipelineBarrier(c->cb, c->from, c->to, c->flags, c->n, c->memory, c->m, c->buffers, c->k, c->images); });
}

// The functions whose arguments are plain values and one array with its length before it.
template <auto Function, class T, class... A>
struct WithArray {  // void f(cb, A..., uint32_t n, const T* array)
    struct Call : Command {
        VkCommandBuffer cb;
        std::tuple<A...> args;
        uint32_t n;
    };
    static void Do(VkCommandBuffer cb, A... a, uint32_t n, const T* array) {
        if (!Drawing()) return (gDriver.*Function)(cb, a..., n, array);
        Call* c = New<Call>(Bytes<T>(n));
        void* at = c + 1;
        c->cb = cb;
        new (&c->args) std::tuple<A...>(a...);
        c->n = n;
        Put(at, array, n);
        Add<Call>(c, [](Call* c) {
            std::apply([&](A... a) { (gDriver.*Function)(c->cb, a..., c->n, reinterpret_cast<const T*>(c + 1)); }, c->args);
        });
    }
};

void ClearAttachments(VkCommandBuffer cb, uint32_t n, const VkClearAttachment* a, uint32_t m, const VkClearRect* r) {
    if (!Drawing()) return gDriver.vkCmdClearAttachments(cb, n, a, m, r);
    struct Call : Command { VkCommandBuffer cb; uint32_t n, m; const VkClearAttachment* a; const VkClearRect* r; };
    Call* c = New<Call>(Bytes<VkClearAttachment>(n) + Bytes<VkClearRect>(m));
    void* at = c + 1;
    c->cb = cb;
    c->n = n;
    c->m = m;
    c->a = Put(at, a, n);
    c->r = Put(at, r, m);
    Add<Call>(c, [](Call* c) { gDriver.vkCmdClearAttachments(c->cb, c->n, c->a, c->m, c->r); });
}

// ---- fences: asking the driver takes long while the thread is in it, so the thread asks

struct Fence {
    VkFence fence;
    uint64_t end;                    // of the last call on it that was written down
    std::atomic<uint64_t> ready{0};  // `end` of the submit that was seen to be done
};
constexpr int kFences = 64;
Fence gFences[kFences];

struct Pending {
    VkFence fence;
    uint64_t end;
    Fence* entry;
};
std::mutex gPendingMutex;
Pending gPending[kFences];  // submitted, not seen as done, oldest first
int gPendingCount = 0;

// The entry of a fence for a call that ends at `end`.
Fence* Use(VkFence fence, uint64_t end) {
    Fence* free = nullptr;
    const uint64_t head = gHead.load(std::memory_order_acquire);
    for (Fence& f : gFences) {
        if (f.fence == fence) {
            f.end = end;
            return &f;
        }
        if (!free && f.end <= head) free = &f;
    }
    if (free) {
        free->fence = fence;
        free->end = end;
    }
    return free;
}

void Forget(VkFence fence) {
    std::lock_guard<std::mutex> lock(gPendingMutex);
    int n = 0;
    for (int i = 0; i < gPendingCount; ++i)
        if (gPending[i].fence != fence) gPending[n++] = gPending[i];
    gPendingCount = n;
}

std::atomic<VkDevice> gDevice{VK_NULL_HANDLE};

void Submitted(const Pending& p) {
    VkDevice device = gDevice;
    std::lock_guard<std::mutex> lock(gPendingMutex);
    if (p.entry && gPendingCount < kFences) gPending[gPendingCount++] = p;
    int done = 0;
    while (device && done < gPendingCount && gDriver.vkGetFenceStatus(device, gPending[done].fence) == VK_SUCCESS) {
        gPending[done].entry->ready.store(gPending[done].end, std::memory_order_release);
        ++done;
    }
    gPendingCount -= done;
    std::memmove(gPending, gPending + done, gPendingCount * sizeof(Pending));
}

VkResult ResetFences(VkDevice device, uint32_t n, const VkFence* fences) {
    const bool draw = Drawing();
    if (!draw || n != 1) {
        if (draw) Finish();
        for (uint32_t i = 0; i < n; ++i) {
            Forget(fences[i]);
            if (Fence* f = Use(fences[i], 0)) f->ready = 0;
        }
        return gDriver.vkResetFences(device, n, fences);
    }
    struct Call : Command { VkDevice device; VkFence fence; };
    Call* c = New<Call>(0);
    c->device = device;
    c->fence = *fences;
    Add<Call>(c, [](Call* c) {
        Forget(c->fence);
        gDriver.vkResetFences(c->device, 1, &c->fence);
    });
    if (!Use(*fences, gCalls)) WaitUntil(gCalls);
    return VK_SUCCESS;
}

void DestroyFence(VkDevice device, VkFence fence, const VkAllocationCallbacks* a) {
    Finish();
    Forget(fence);
    for (Fence& f : gFences)
        if (f.fence == fence) f.fence = VK_NULL_HANDLE;
    gDriver.vkDestroyFence(device, fence, a);
}

VkResult GetFenceStatus(VkDevice device, VkFence fence) {
    const uint64_t head = gHead.load(std::memory_order_acquire);
    for (const Fence& f : gFences) {
        if (f.fence != fence) continue;
        if (f.end > head) return VK_NOT_READY;
        if (f.end && f.ready.load(std::memory_order_acquire) == f.end) return VK_SUCCESS;
        if (head != gTail.load(std::memory_order_relaxed)) return VK_NOT_READY;  // busy: the game asks again later
        break;
    }
    return gDriver.vkGetFenceStatus(device, fence);
}

// ---- framebuffers of the screen

struct ScreenView {
    VkImageView view;
    VkImageViewCreateInfo info;
    int used;           // times the game has it
    bool gone = false;  // deleted once the game does not have it
};
struct ScreenBuffer {
    VkFramebuffer buffer;
    VkFramebufferCreateInfo info;
    VkImageView view;
    int used;
    bool gone = false;
};
constexpr uint32_t kImages = 8;
constexpr size_t kKept = 32;

std::mutex gScreen;
VkSwapchainKHR gKnown = VK_NULL_HANDLE;
VkImage gImages[kImages];
uint32_t gImageCount = 0;
std::vector<ScreenView> gViews;
std::vector<ScreenBuffer> gBuffers;

void Learn(VkDevice device, VkSwapchainKHR swapchain) {
    std::lock_guard<std::mutex> lock(gScreen);
    if (gKnown == swapchain) return;
    gKnown = swapchain;
    gImageCount = kImages;
    if (gDriver.vkGetSwapchainImagesKHR(device, swapchain, &gImageCount, gImages) != VK_SUCCESS) gImageCount = 0;
}

bool Same(const VkImageViewCreateInfo& a, const VkImageViewCreateInfo& b) {
    return a.flags == b.flags && a.image == b.image && a.viewType == b.viewType && a.format == b.format &&
           !std::memcmp(&a.components, &b.components, sizeof a.components) &&
           !std::memcmp(&a.subresourceRange, &b.subresourceRange, sizeof a.subresourceRange);
}

VkResult CreateImageView(VkDevice device, const VkImageViewCreateInfo* info, const VkAllocationCallbacks* a, VkImageView* view) {
    if (gDraw && !info->pNext) {
        std::lock_guard<std::mutex> lock(gScreen);
        if (std::find(gImages, gImages + gImageCount, info->image) != gImages + gImageCount) {
            for (ScreenView& v : gViews) {
                if (v.gone || !Same(v.info, *info)) continue;
                ++v.used;
                *view = v.view;
                return VK_SUCCESS;
            }
            const VkResult result = gDriver.vkCreateImageView(device, info, a, view);
            if (result == VK_SUCCESS && gViews.size() < kKept) gViews.push_back({*view, *info, 1});
            return result;
        }
    }
    return gDriver.vkCreateImageView(device, info, a, view);
}

void DestroyImageView(VkDevice device, VkImageView view, const VkAllocationCallbacks* a) {
    {
        std::lock_guard<std::mutex> lock(gScreen);
        const auto v = std::find_if(gViews.begin(), gViews.end(), [&](const ScreenView& v) { return v.view == view; });
        if (v != gViews.end()) {
            if (--v->used || !v->gone) return;
            gViews.erase(v);
        }
    }
    Of<&Functions::vkDestroyImageView>::Deleted(device, view, a);
}

VkResult CreateFramebuffer(VkDevice device, const VkFramebufferCreateInfo* info, const VkAllocationCallbacks* a, VkFramebuffer* buffer) {
    if (gDraw && !info->pNext && info->attachmentCount == 1) {
        std::lock_guard<std::mutex> lock(gScreen);
        const VkImageView view = info->pAttachments[0];
        if (std::any_of(gViews.begin(), gViews.end(), [&](const ScreenView& v) { return v.view == view && !v.gone; })) {
            for (ScreenBuffer& b : gBuffers) {
                if (b.gone || b.view != view || b.info.renderPass != info->renderPass || b.info.flags != info->flags ||
                    b.info.width != info->width || b.info.height != info->height || b.info.layers != info->layers) continue;
                ++b.used;
                *buffer = b.buffer;
                return VK_SUCCESS;
            }
            const VkResult result = gDriver.vkCreateFramebuffer(device, info, a, buffer);
            if (result == VK_SUCCESS && gBuffers.size() < kKept) gBuffers.push_back({*buffer, *info, view, 1});
            return result;
        }
    }
    return gDriver.vkCreateFramebuffer(device, info, a, buffer);
}

void DestroyFramebuffer(VkDevice device, VkFramebuffer buffer, const VkAllocationCallbacks* a) {
    {
        std::lock_guard<std::mutex> lock(gScreen);
        const auto b = std::find_if(gBuffers.begin(), gBuffers.end(), [&](const ScreenBuffer& b) { return b.buffer == buffer; });
        if (b != gBuffers.end()) {
            if (--b->used || !b->gone) return;
            gBuffers.erase(b);
        }
    }
    Of<&Functions::vkDestroyFramebuffer>::Deleted(device, buffer, a);
}

// The screen or a render pass goes away: delete what is kept, let the game delete what it uses.
void ForgetScreen(VkDevice device) {
    Finish();
    std::lock_guard<std::mutex> lock(gScreen);
    if (!gViews.empty()) gDriver.vkDeviceWaitIdle(device);
    for (ScreenBuffer& b : gBuffers) {
        if (!b.used) gDriver.vkDestroyFramebuffer(device, b.buffer, nullptr);
        b.gone = true;
    }
    for (ScreenView& v : gViews) {
        if (!v.used) gDriver.vkDestroyImageView(device, v.view, nullptr);
        v.gone = true;
    }
    gBuffers.erase(std::remove_if(gBuffers.begin(), gBuffers.end(), [](const ScreenBuffer& b) { return !b.used; }), gBuffers.end());
    gViews.erase(std::remove_if(gViews.begin(), gViews.end(), [](const ScreenView& v) { return !v.used; }), gViews.end());
    gKnown = VK_NULL_HANDLE;
    gImageCount = 0;
}

void DestroySwapchain(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* a) {
    ForgetScreen(device);
    gDriver.vkDestroySwapchainKHR(device, swapchain, a);
}

void DestroyRenderPass(VkDevice device, VkRenderPass pass, const VkAllocationCallbacks* a) {
    ForgetScreen(device);
    gDriver.vkDestroyRenderPass(device, pass, a);
}

// ---- submit and present

VkResult Submit(VkQueue queue, uint32_t count, const VkSubmitInfo* s, VkFence fence) {
    if (!gSubmit || count != 1 || s->pNext) {
        Finish();
        return gDriver.vkQueueSubmit(queue, count, s, fence);
    }
    struct Call : Command { VkQueue queue; VkSubmitInfo info; Pending fence; };
    Call* c = New<Call>(Bytes<VkSemaphore>(s->waitSemaphoreCount) + Bytes<VkPipelineStageFlags>(s->waitSemaphoreCount) +
                        Bytes<VkCommandBuffer>(s->commandBufferCount) + Bytes<VkSemaphore>(s->signalSemaphoreCount));
    void* at = c + 1;
    c->queue = queue;
    const uint64_t end = gTail.load(std::memory_order_relaxed) + c->size;
    c->fence = {fence, end, fence ? Use(fence, end) : nullptr};
    c->info = *s;
    c->info.pWaitSemaphores = Put(at, s->pWaitSemaphores, s->waitSemaphoreCount);
    c->info.pWaitDstStageMask = Put(at, s->pWaitDstStageMask, s->waitSemaphoreCount);
    c->info.pCommandBuffers = Put(at, s->pCommandBuffers, s->commandBufferCount);
    c->info.pSignalSemaphores = Put(at, s->pSignalSemaphores, s->signalSemaphoreCount);
    Add<Call>(c, [](Call* c) {
        const VkResult result = gDriver.vkQueueSubmit(c->queue, 1, &c->info, c->fence.fence);
        if (result != VK_SUCCESS) gSubmitResult = result;
        Submitted(c->fence);
    }, true);
    if (fence && !c->fence.entry) WaitUntil(end);
    return gSubmitResult.exchange(VK_SUCCESS);
}

VkResult Present(VkQueue queue, const VkPresentInfoKHR* p) {
    if (!gSubmit || p->swapchainCount != 1 || p->pNext || p->pResults) {
        Finish();
        return gDriver.vkQueuePresentKHR(queue, p);
    }
    WaitUntil(gPresent);  // one frame ahead at most
    struct Call : Command { VkQueue queue; VkPresentInfoKHR info; VkSwapchainKHR swapchain; uint32_t image; };
    Call* c = New<Call>(Bytes<VkSemaphore>(p->waitSemaphoreCount));
    void* at = c + 1;
    c->queue = queue;
    c->info = *p;
    c->swapchain = p->pSwapchains[0];
    c->image = p->pImageIndices[0];
    c->info.pSwapchains = &c->swapchain;
    c->info.pImageIndices = &c->image;
    c->info.pWaitSemaphores = Put(at, p->pWaitSemaphores, p->waitSemaphoreCount);
    Add<Call>(c, [](Call* c) {
        std::lock_guard<std::mutex> lock(gSwapchain);
        const VkResult result = gDriver.vkQueuePresentKHR(c->queue, &c->info);
        if (result != VK_SUCCESS) gPresentResult = result;
    }, true);
    gPresent = gTail.load(std::memory_order_relaxed);
    return gPresentResult.exchange(VK_SUCCESS);  // a lost surface is reported one frame later
}

VkResult Acquire(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* image) {
    gDevice = device;
    if (gDraw) Learn(device, swapchain);
    {
        std::lock_guard<std::mutex> lock(gSwapchain);
        const VkResult result = gDriver.vkAcquireNextImageKHR(device, swapchain, timeout, semaphore, fence, image);
        if (result >= 0) return result;
    }
    Finish();  // too few images while the last one is on its way
    return gDriver.vkAcquireNextImageKHR(device, swapchain, timeout, semaphore, fence, image);
}

// ---- switching

template <class T>
T** Variable(const char* name) {
    const std::string symbol = "_ZN16VulkanDynamicAPI" + std::to_string(std::strlen(name)) + name + "E";
    return Symbol<T**>(symbol.c_str());
}

Functions gOurs;
struct {
#define X(name) PFN_##name* name;
    ALL(X)
#undef X
} gGame;  // the game's variables

bool Install() {
#define X(name) if (!(gGame.name = reinterpret_cast<PFN_##name*>(Variable<void>(#name))) || !*gGame.name) return false;
    ALL(X)
#undef X
#define X(name) gOurs.name = Of<&Functions::name>::Plain;
    PLAIN(X)
#undef X
#define X(name) gOurs.name = Of<&Functions::name>::Deleted;
    DELETED(X)
#undef X
#define X(name) gOurs.name = Of<&Functions::name>::Waiting;
    WAITING(X)
#undef X
    gOurs.vkBeginCommandBuffer = Begin;
    gOurs.vkResetFences = ResetFences;
    gOurs.vkUpdateDescriptorSets = UpdateDescriptorSets;
    gOurs.vkCmdBeginRenderPass = BeginRenderPass;
    gOurs.vkCmdBindDescriptorSets = BindDescriptorSets;
    gOurs.vkCmdBindVertexBuffers = BindVertexBuffers;
    gOurs.vkCmdPipelineBarrier = PipelineBarrier;
    gOurs.vkCmdBlitImage = Of<&Functions::vkCmdBlitImage>::Waiting;
    gOurs.vkCmdClearAttachments = ClearAttachments;
    using F = Functions;
    gOurs.vkCmdSetViewport = WithArray<&F::vkCmdSetViewport, VkViewport, uint32_t>::Do;
    gOurs.vkCmdSetScissor = WithArray<&F::vkCmdSetScissor, VkRect2D, uint32_t>::Do;
    gOurs.vkCmdCopyBuffer = WithArray<&F::vkCmdCopyBuffer, VkBufferCopy, VkBuffer, VkBuffer>::Do;
    gOurs.vkCmdCopyBufferToImage = WithArray<&F::vkCmdCopyBufferToImage, VkBufferImageCopy, VkBuffer, VkImage, VkImageLayout>::Do;
    gOurs.vkCmdCopyImage = WithArray<&F::vkCmdCopyImage, VkImageCopy, VkImage, VkImageLayout, VkImage, VkImageLayout>::Do;
    gOurs.vkCmdCopyImageToBuffer = WithArray<&F::vkCmdCopyImageToBuffer, VkBufferImageCopy, VkImage, VkImageLayout, VkBuffer>::Do;
    gOurs.vkCmdResolveImage = WithArray<&F::vkCmdResolveImage, VkImageResolve, VkImage, VkImageLayout, VkImage, VkImageLayout>::Do;
    gOurs.vkCmdClearColorImage = Of<&F::vkCmdClearColorImage>::Waiting;
    gOurs.vkCmdClearDepthStencilImage = Of<&F::vkCmdClearDepthStencilImage>::Waiting;
    gOurs.vkQueueSubmit = Submit;
    gOurs.vkQueuePresentKHR = Present;
    gOurs.vkAcquireNextImageKHR = Acquire;
    gOurs.vkGetFenceStatus = GetFenceStatus;
    gOurs.vkDestroyFence = DestroyFence;
    gOurs.vkGetSwapchainImagesKHR = *gGame.vkGetSwapchainImagesKHR;
    gOurs.vkCreateImageView = CreateImageView;
    gOurs.vkDestroyImageView = DestroyImageView;
    gOurs.vkCreateFramebuffer = CreateFramebuffer;
    gOurs.vkDestroyFramebuffer = DestroyFramebuffer;
    gOurs.vkDestroySwapchainKHR = DestroySwapchain;
    gOurs.vkDestroyRenderPass = DestroyRenderPass;
    return true;
}

void Update() { gDraw = gSubmit && gWantDraw; }

void SubmitChanged(bool on) {
    if (on && !gStarted) {
#define X(name) gDriver.name = *gGame.name;
        ALL(X)
#undef X
        pthread_t thread;
        if (pthread_create(&thread, nullptr, Work, nullptr) != 0) return;
        pthread_detach(thread);
        gStarted = true;
#define X(name) __atomic_store_n(gGame.name, gOurs.name, __ATOMIC_RELEASE);
        ALL(X)
#undef X
    }
    if (!on) gDraw = false;
    gSubmit = on;  // off: the calls go straight to the driver once the thread is done
    Update();
}

void DrawChanged(bool on) {
    gWantDraw = on;
    Update();
}

}  // namespace

Tweak gSubmitThread{"submit_thread", Install, false, SubmitChanged, true};
Tweak gDrawThread{"draw_thread", [] { return true; }, false, DrawChanged, true};
