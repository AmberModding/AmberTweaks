// The graphics driver compiles every pipeline (shaders with their state) when it is first drawn, and
// the frame waits. The driver can hand out the result, but the game never stores it, so each start
// begins anew. Here it is kept in a file in the cache folder of the game.
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "tweak.h"

namespace {

using Bytes = std::vector<uint8_t>;

struct Header {
    uint32_t magic, size, sum;
};
constexpr uint32_t kMagic = 0x31435041;  // "APC1"
constexpr size_t kDriverHeader = 32;     // of the data: device and version of the driver

PFN_vkCreateGraphicsPipelines* gGameCreate;
PFN_vkCreateGraphicsPipelines gCreate;
PFN_vkCreatePipelineCache gCreateCache;
PFN_vkDestroyPipelineCache gDestroyCache;
PFN_vkGetPipelineCacheData gGetData;

std::atomic<bool> gOn;
std::atomic<uint32_t> gCreated;
std::string gPath;
VkDevice gDevice;
VkPipelineCache gCache;
size_t gStored;  // size of the data in the file

uint32_t Sum(const Bytes& data) {  // FNV-1a
    uint32_t sum = 2166136261u;
    for (uint8_t b : data) sum = (sum ^ b) * 16777619u;
    return sum;
}

Bytes Read() {
    Bytes data;
    FILE* f = std::fopen(gPath.c_str(), "rb");
    if (!f) return data;
    Header h;
    struct stat s;
    if (std::fread(&h, sizeof h, 1, f) == 1 && h.magic == kMagic && fstat(fileno(f), &s) == 0 && s.st_size == off_t(sizeof h + h.size)) {
        data.resize(h.size);
        if (std::fread(data.data(), 1, data.size(), f) != data.size() || Sum(data) != h.sum) data.clear();
    }
    std::fclose(f);
    return data;
}

void Write(const Bytes& data) {
    const std::string part = gPath + ".part";
    FILE* f = std::fopen(part.c_str(), "wb");
    if (!f) return;
    const Header h{kMagic, uint32_t(data.size()), Sum(data)};
    bool ok = std::fwrite(&h, sizeof h, 1, f) == 1 && std::fwrite(data.data(), 1, data.size(), f) == data.size();
    ok &= std::fclose(f) == 0;
    if (!ok || std::rename(part.c_str(), gPath.c_str()) != 0) std::remove(part.c_str());
}

Bytes Data(VkPipelineCache cache) {
    size_t size = 0;
    Bytes data;
    if (gGetData(gDevice, cache, &size, nullptr) != VK_SUCCESS) return data;
    data.resize(size);
    if (gGetData(gDevice, cache, &size, data.data()) != VK_SUCCESS) size = 0;  // it grew: next time
    data.resize(size);
    return data;
}

VkPipelineCache Create(const Bytes& data) {
    VkPipelineCacheCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    info.initialDataSize = data.size();
    info.pInitialData = data.data();
    VkPipelineCache cache = VK_NULL_HANDLE;
    return gCreateCache(gDevice, &info, nullptr, &cache) == VK_SUCCESS ? cache : VK_NULL_HANDLE;
}

// Stores the cache once no new pipeline came for a while.
void* Save(void*) {
    pthread_setname_np(pthread_self(), "AmberPipelines");
    uint32_t seen = 0, saved = 0;
    size_t size = gStored;
    for (;;) {
        sleep(4);
        const uint32_t now = gCreated;
        if (now != saved && now == seen) {
            const Bytes data = Data(gCache);
            if (data.size() > kDriverHeader) {
                if (data.size() != size) Write(data);  // the same size: all were known
                size = data.size();
                saved = now;
            }
        }
        seen = now;
    }
}

void Open(VkDevice device) {
    gDevice = device;
    gCache = Create({});
    if (!gCache) return;
    const Bytes own = Data(gCache), stored = Read();
    // Data of another device or driver version is of no use.
    if (own.size() >= kDriverHeader && stored.size() > kDriverHeader && std::memcmp(own.data(), stored.data(), kDriverHeader) == 0) {
        if (VkPipelineCache filled = Create(stored)) {
            gDestroyCache(device, gCache, nullptr);
            gCache = filled;
            gStored = stored.size();
        }
    }
    pthread_t thread;
    if (pthread_create(&thread, nullptr, Save, nullptr) == 0) pthread_detach(thread);
}

VKAPI_ATTR VkResult VKAPI_CALL CreatePipelines(VkDevice device, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo* infos,
                                               const VkAllocationCallbacks* memory, VkPipeline* out) {
    if (!gOn) return gCreate(device, cache, n, infos, memory, out);
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    static VkDevice first;
    first = device;
    pthread_once(&once, [] { Open(first); });
    const VkResult result = gCreate(device, gCache && device == gDevice ? gCache : cache, n, infos, memory, out);
    gCreated += n;
    return result;
}

template <class T>
bool Function(T& f, const char* symbol) {
    T* variable = Symbol<T*>(symbol);
    return variable && (f = *variable);
}

bool Install() {
    gGameCreate = Symbol<PFN_vkCreateGraphicsPipelines*>("_ZN16VulkanDynamicAPI25vkCreateGraphicsPipelinesE");
    if (!gGameCreate || !(gCreate = *gGameCreate) || !Function(gCreateCache, "_ZN16VulkanDynamicAPI21vkCreatePipelineCacheE") ||
        !Function(gDestroyCache, "_ZN16VulkanDynamicAPI22vkDestroyPipelineCacheE") ||
        !Function(gGetData, "_ZN16VulkanDynamicAPI22vkGetPipelineCacheDataE"))
        return false;
    const std::string folder = std::string(api->mods_dir) + "/../../cache";
    mkdir(folder.c_str(), 0770);
    gPath = folder + "/ambertweaks.pipelines";
    __atomic_store_n(gGameCreate, CreatePipelines, __ATOMIC_RELEASE);
    return true;
}

void Changed(bool on) { gOn = on; }

}  // namespace

Tweak gPipelineCache{"pipeline_cache", Install, false, Changed};
