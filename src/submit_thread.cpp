// The render thread stops until the driver has taken a finished frame. A thread of its own hands
// the frames over, while the render thread goes on with the next one (one frame ahead at most).
//
// The game calls Vulkan through variables, so nothing is patched: they point here while it is on.
#include <pthread.h>
#include <sys/resource.h>
#include <vulkan/vulkan.h>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <type_traits>

#include "tweak.h"

namespace {

constexpr int kMax = 4;    // semaphores and command buffers of one submit
constexpr int kJobs = 32;  // power of two
constexpr uint32_t kRecent = 10;  // jobs of two frames

struct Job {
    VkQueue queue;
    // submit
    VkSubmitInfo info;
    VkSemaphore wait[kMax], signal[kMax];
    VkPipelineStageFlags stages[kMax];
    VkCommandBuffer buffers[kMax];
    VkFence fence;
    // present
    bool present;
    VkSwapchainKHR swapchain;
    uint32_t image;
};

struct Pointers {
    PFN_vkQueueSubmit* submit;
    PFN_vkQueuePresentKHR* present;
    PFN_vkAcquireNextImageKHR* acquire;
    PFN_vkWaitForFences* waitForFences;
    PFN_vkGetFenceStatus* getFenceStatus;
    PFN_vkQueueWaitIdle* queueWaitIdle;
    PFN_vkDeviceWaitIdle* deviceWaitIdle;
    PFN_vkDestroySwapchainKHR* destroySwapchain;
} gGame;  // the game's variables

struct {
    PFN_vkQueueSubmit submit;
    PFN_vkQueuePresentKHR present;
    PFN_vkAcquireNextImageKHR acquire;
    PFN_vkWaitForFences waitForFences;
    PFN_vkGetFenceStatus getFenceStatus;
    PFN_vkQueueWaitIdle queueWaitIdle;
    PFN_vkDeviceWaitIdle deviceWaitIdle;
    PFN_vkDestroySwapchainKHR destroySwapchain;
} gDriver;

std::mutex gMutex;
std::mutex gSwapchain;  // held while an image is taken or shown
std::condition_variable gAdded, gDone;
Job gQueue[kJobs];
uint32_t gHead = 0, gTail = 0;  // next to run, next to add
int gPresents = 0;              // waiting or running
bool gStarted = false;
std::atomic<bool> gOn{false};
std::atomic<VkResult> gSubmitResult{VK_SUCCESS}, gPresentResult{VK_SUCCESS};

VkResult Run(const Job& j) {
    if (!j.present) return gDriver.submit(j.queue, 1, &j.info, j.fence);
    VkPresentInfoKHR p{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    p.waitSemaphoreCount = j.info.waitSemaphoreCount;
    p.pWaitSemaphores = j.wait;
    p.swapchainCount = 1;
    p.pSwapchains = &j.swapchain;
    p.pImageIndices = &j.image;
    std::lock_guard<std::mutex> lock(gSwapchain);
    return gDriver.present(j.queue, &p);
}

void* Work(void*) {
    pthread_setname_np(pthread_self(), "SubmitThread");
    setpriority(PRIO_PROCESS, 0, -10);  // as the game's render thread
    std::unique_lock<std::mutex> lock(gMutex);
    for (;;) {
        gAdded.wait(lock, [] { return gHead != gTail; });
        const Job& job = gQueue[gHead % kJobs];
        lock.unlock();
        const VkResult result = Run(job);
        lock.lock();
        if (result != VK_SUCCESS) (job.present ? gPresentResult : gSubmitResult) = result;
        if (job.present) --gPresents;
        ++gHead;
        gDone.notify_all();
    }
}

void Finish() {
    std::unique_lock<std::mutex> lock(gMutex);
    gDone.wait(lock, [] { return gHead == gTail; });
}

template <class Fill>
void Add(Fill fill) {
    std::unique_lock<std::mutex> lock(gMutex);
    gDone.wait(lock, [] { return gTail - gHead < kJobs; });
    Job& job = gQueue[gTail % kJobs];
    fill(job);
    if (job.present) {
        gDone.wait(lock, [] { return gPresents == 0; });
        ++gPresents;
    }
    ++gTail;
    gAdded.notify_one();
}

template <class T>
void Copy(T* to, const T* from, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) to[i] = from[i];
}

VkResult Submit(VkQueue queue, uint32_t count, const VkSubmitInfo* s, VkFence fence) {
    if (!gOn || count != 1 || s->pNext || s->waitSemaphoreCount > kMax || s->signalSemaphoreCount > kMax || s->commandBufferCount > kMax) {
        Finish();
        return gDriver.submit(queue, count, s, fence);
    }
    Add([&](Job& j) {
        j.present = false;
        j.queue = queue;
        j.fence = fence;
        j.info = *s;
        Copy(j.wait, s->pWaitSemaphores, s->waitSemaphoreCount);
        Copy(j.stages, s->pWaitDstStageMask, s->waitSemaphoreCount);
        Copy(j.buffers, s->pCommandBuffers, s->commandBufferCount);
        Copy(j.signal, s->pSignalSemaphores, s->signalSemaphoreCount);
        j.info.pWaitSemaphores = j.wait;
        j.info.pWaitDstStageMask = j.stages;
        j.info.pCommandBuffers = j.buffers;
        j.info.pSignalSemaphores = j.signal;
    });
    return gSubmitResult.exchange(VK_SUCCESS);
}

VkResult Present(VkQueue queue, const VkPresentInfoKHR* p) {
    if (!gOn || p->swapchainCount != 1 || p->pNext || p->pResults || p->waitSemaphoreCount > kMax) {
        Finish();
        return gDriver.present(queue, p);
    }
    Add([&](Job& j) {
        j.present = true;
        j.queue = queue;
        j.swapchain = p->pSwapchains[0];
        j.image = p->pImageIndices[0];
        j.info.waitSemaphoreCount = p->waitSemaphoreCount;
        Copy(j.wait, p->pWaitSemaphores, p->waitSemaphoreCount);
    });
    return gPresentResult.exchange(VK_SUCCESS);  // a lost surface is reported one frame later
}

VkResult Acquire(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* image) {
    {
        std::lock_guard<std::mutex> lock(gSwapchain);
        const VkResult result = gDriver.acquire(device, swapchain, timeout, semaphore, fence, image);
        if (result >= 0) return result;
    }
    Finish();  // too few images while the last one is on its way
    return gDriver.acquire(device, swapchain, timeout, semaphore, fence, image);
}

VkResult WaitForFences(VkDevice device, uint32_t n, const VkFence* fences, VkBool32 all, uint64_t timeout) {
    Finish();
    return gDriver.waitForFences(device, n, fences, all, timeout);
}
// The driver answers only after the submit it is busy with. While it is, the fences of the last two
// frames count as not ready: the game asks again on the next frame.
VkResult GetFenceStatus(VkDevice device, VkFence fence) {
    {
        std::lock_guard<std::mutex> lock(gMutex);
        if (gHead != gTail) {
            for (uint32_t age = 1; age <= kRecent && age <= gTail; ++age) {
                const Job& job = gQueue[(gTail - age) % kJobs];
                if (!job.present && job.fence == fence) return VK_NOT_READY;
            }
        }
    }
    return gDriver.getFenceStatus(device, fence);
}
VkResult QueueWaitIdle(VkQueue queue) { Finish(); return gDriver.queueWaitIdle(queue); }
VkResult DeviceWaitIdle(VkDevice device) { Finish(); return gDriver.deviceWaitIdle(device); }
void DestroySwapchain(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* a) {
    Finish();
    gDriver.destroySwapchain(device, swapchain, a);
}

bool Install() {
    auto find = [](auto*& var, const char* name) { return (var = Symbol<std::remove_reference_t<decltype(var)>>(name)) && *var; };
    return find(gGame.submit, "_ZN16VulkanDynamicAPI13vkQueueSubmitE") &&
           find(gGame.present, "_ZN16VulkanDynamicAPI17vkQueuePresentKHRE") &&
           find(gGame.acquire, "_ZN16VulkanDynamicAPI21vkAcquireNextImageKHRE") &&
           find(gGame.waitForFences, "_ZN16VulkanDynamicAPI15vkWaitForFencesE") &&
           find(gGame.getFenceStatus, "_ZN16VulkanDynamicAPI16vkGetFenceStatusE") &&
           find(gGame.queueWaitIdle, "_ZN16VulkanDynamicAPI15vkQueueWaitIdleE") &&
           find(gGame.deviceWaitIdle, "_ZN16VulkanDynamicAPI16vkDeviceWaitIdleE") &&
           find(gGame.destroySwapchain, "_ZN16VulkanDynamicAPI21vkDestroySwapchainKHRE");
}

void Changed(bool on) {
    if (on && !gStarted) {
        pthread_t thread;
        if (pthread_create(&thread, nullptr, Work, nullptr) != 0) return;
        pthread_detach(thread);
        gStarted = true;
        gDriver = {*gGame.submit, *gGame.present, *gGame.acquire, *gGame.waitForFences, *gGame.getFenceStatus, *gGame.queueWaitIdle, *gGame.deviceWaitIdle, *gGame.destroySwapchain};
        // The functions that wait for the thread first, the ones that give it work last.
        *gGame.waitForFences = WaitForFences;
        *gGame.getFenceStatus = GetFenceStatus;
        *gGame.queueWaitIdle = QueueWaitIdle;
        *gGame.deviceWaitIdle = DeviceWaitIdle;
        *gGame.destroySwapchain = DestroySwapchain;
        *gGame.acquire = Acquire;
        *gGame.present = Present;
        __atomic_store_n(gGame.submit, Submit, __ATOMIC_RELEASE);
    }
    gOn = on;  // off: the calls go straight to the driver once the thread is done
}

}  // namespace

Tweak gSubmitThread{"submit_thread", Install, false, Changed, true};
