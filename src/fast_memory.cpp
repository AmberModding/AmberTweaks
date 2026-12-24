// The game takes one lock for every allocation of every thread, and growing an array always copies
// it. Here each thread keeps the small blocks it frees for itself, and a block with room left grows
// in place.
//
// Blocks look like the game's: { size, address from malloc } in front, so both can free either's.
// The top byte of the size is the class of a cached block + 1 (0 = not cached).
#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "tweak.h"

namespace {

constexpr int kSlots = 21;  // virtual functions of FMalloc
enum { kMalloc = 3, kRealloc = 4, kFree = 5, kGetAllocationSize = 10 };

// Starts as the game's FMallocThreadSafeProxy, whose other functions run on this object.
struct Allocator {
    void** vtable;
    void* used;
    pthread_mutex_t mutex;
};

struct Header {
    uint64_t size;
    void* raw;
};

constexpr size_t kHeader = sizeof(Header);
constexpr int kClassShift = 56;
constexpr uint64_t kSizeMask = (1ull << kClassShift) - 1;

// 16..256 by 16, ..1024 by 64, ..4096 by 256, then up to 32 KB
constexpr uint32_t kClasses = 16 + 12 + 12 + 6;
constexpr uint32_t kLarge[] = {6144, 8192, 12288, 16384, 24576, 32768};
constexpr size_t kMaxCached = 32768;
constexpr uint32_t kBatches = 8;  // per class, given from thread to thread

uint32_t Capacity(uint32_t c) {
    if (c < 16) return (c + 1) * 16;
    if (c < 28) return 256 + (c - 15) * 64;
    if (c < 40) return 1024 + (c - 27) * 256;
    return kLarge[c - 40];
}

uint32_t ClassOf(size_t size) {
    if (size <= 256) return size ? (size - 1) / 16 : 0;
    if (size <= 1024) return 16 + (size - 257) / 64;
    if (size <= 4096) return 28 + (size - 1025) / 256;
    uint32_t c = 40;
    while (kLarge[c - 40] < size) ++c;
    return c;
}

uint32_t Limit(uint32_t c) { return std::clamp(32768 / Capacity(c), 4u, 128u); }

struct Free {
    Free* next;
};

struct Cache {
    Free* head[kClasses];
    uint32_t count[kClasses];
};

struct Shared {
    std::mutex mutex;
    std::atomic<uint32_t> count{0};
    Free* batch[kBatches];
} gShared[kClasses];

uint32_t gLimit[kClasses];
pthread_key_t gKey;
Cache* const kDead = reinterpret_cast<Cache*>(1);  // the thread is ending

Allocator* gGame;  // the game's own
Allocator gOurs;
void* gTable[kSlots];
std::atomic<bool> gOn{false};

using MallocFn = void* (*)(Allocator*, size_t, uint32_t);
using ReallocFn = void* (*)(Allocator*, void*, size_t, uint32_t);
using FreeFn = void (*)(Allocator*, void*);
using SizeFn = bool (*)(Allocator*, void*, size_t*);
template <class Fn>
Fn Game(int slot) { return reinterpret_cast<Fn>(gGame->vtable[slot]); }

Header* HeaderOf(void* p) { return static_cast<Header*>(p) - 1; }

void Release(Free* list) {
    while (list) {
        Free* next = list->next;
        free(HeaderOf(list)->raw);
        list = next;
    }
}

void EndThread(void* value) {
    pthread_setspecific(gKey, kDead);
    if (value == kDead) return;
    Cache* cache = static_cast<Cache*>(value);
    for (Free* list : cache->head) Release(list);
    free(cache);
}

Cache* GetCache() {
    Cache* cache = static_cast<Cache*>(pthread_getspecific(gKey));
    if (__builtin_expect(!cache, 0)) {
        cache = static_cast<Cache*>(calloc(1, sizeof(Cache)));
        if (cache) pthread_setspecific(gKey, cache);
    }
    return cache == kDead ? nullptr : cache;
}

// Half of a full list, for a thread that only allocates.
void GiveAway(Cache* cache, uint32_t c) {
    const uint32_t n = gLimit[c] / 2;
    Free* first = cache->head[c];
    Free* last = first;
    for (uint32_t i = 1; i < n; ++i) last = last->next;
    cache->head[c] = last->next;
    cache->count[c] -= n;
    last->next = nullptr;

    Shared& shared = gShared[c];
    {
        std::lock_guard<std::mutex> lock(shared.mutex);
        const uint32_t count = shared.count.load(std::memory_order_relaxed);
        if (count < kBatches) {
            shared.batch[count] = first;
            shared.count.store(count + 1, std::memory_order_relaxed);
            return;
        }
    }
    Release(first);
}

bool Take(Cache* cache, uint32_t c) {
    Shared& shared = gShared[c];
    if (!shared.count.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> lock(shared.mutex);
    const uint32_t count = shared.count.load(std::memory_order_relaxed);
    if (!count) return false;
    cache->head[c] = shared.batch[count - 1];
    cache->count[c] = gLimit[c] / 2;
    shared.count.store(count - 1, std::memory_order_relaxed);
    return true;
}

void* Malloc(Allocator*, size_t size, uint32_t align) {
    if (size > kMaxCached || align > 16 || !gOn.load(std::memory_order_relaxed)) return Game<MallocFn>(kMalloc)(gGame, size, align);
    const uint32_t c = ClassOf(size);
    const uint64_t tag = size | static_cast<uint64_t>(c + 1) << kClassShift;
    Cache* cache = GetCache();
    if (cache && (cache->head[c] || Take(cache, c))) {
        Free* block = cache->head[c];
        cache->head[c] = block->next;
        --cache->count[c];
        HeaderOf(block)->size = tag;
        return block;
    }
    void* raw = malloc(kHeader + Capacity(c));
    if (!raw) return Game<MallocFn>(kMalloc)(gGame, size, align);
    Header* h = static_cast<Header*>(raw);
    h->size = tag;
    h->raw = raw;
    return h + 1;
}

void FreeBlock(Allocator*, void* p) {
    if (!p) return;
    const uint64_t tag = HeaderOf(p)->size >> kClassShift;
    if (!tag) return Game<FreeFn>(kFree)(gGame, p);
    const uint32_t c = static_cast<uint32_t>(tag) - 1;
    Cache* cache = gOn.load(std::memory_order_relaxed) ? GetCache() : nullptr;
    if (!cache) return free(HeaderOf(p)->raw);
    if (cache->count[c] >= gLimit[c]) GiveAway(cache, c);
    Free* block = static_cast<Free*>(p);
    block->next = cache->head[c];
    cache->head[c] = block;
    ++cache->count[c];
}

void* Realloc(Allocator* self, void* p, size_t size, uint32_t align) {
    if (!p) return Malloc(self, size, align);
    if (!size) {
        FreeBlock(self, p);
        return nullptr;
    }
    Header* h = HeaderOf(p);
    const uint64_t tag = h->size >> kClassShift;
    const size_t old = h->size & kSizeMask;
    const size_t room = tag ? Capacity(static_cast<uint32_t>(tag) - 1) : old;
    const bool aligned = align <= 16 || reinterpret_cast<uintptr_t>(p) % align == 0;
    if (size <= room && aligned && (room <= 256 || size >= room / 2)) {
        // A block of the game's stays as large as malloc made it, but forgets the difference.
        h->size = tag << kClassShift | size;
        return p;
    }
    void* to = Malloc(self, size, align);
    if (!to) return nullptr;
    std::memcpy(to, p, std::min(old, size));
    FreeBlock(self, p);
    return to;
}

bool GetAllocationSize(Allocator*, void* p, size_t* size) {
    if (!p) return false;
    *size = HeaderOf(p)->size & kSizeMask;
    return true;
}

bool Install() {
    Allocator** current = Symbol<Allocator**>("GMalloc");
    void** proxy = Symbol<void**>("_ZTV22FMallocThreadSafeProxy");
    // Something else, or this tweak from before the mod was reloaded: it goes on until a restart.
    if (!current || !proxy || !*current || (*current)->vtable != proxy + 2) return false;
    if (pthread_key_create(&gKey, EndThread) != 0) return false;
    for (uint32_t c = 0; c < kClasses; ++c) gLimit[c] = Limit(c);
    gGame = *current;
    std::memcpy(gTable, gGame->vtable, sizeof gTable);
    gTable[kMalloc] = reinterpret_cast<void*>(Malloc);
    gTable[kRealloc] = reinterpret_cast<void*>(Realloc);
    gTable[kFree] = reinterpret_cast<void*>(FreeBlock);
    gTable[kGetAllocationSize] = reinterpret_cast<void*>(GetAllocationSize);
    gOurs.vtable = gTable;
    gOurs.used = gGame->used;
    pthread_mutex_init(&gOurs.mutex, nullptr);
    __atomic_store_n(current, &gOurs, __ATOMIC_RELEASE);
    return true;
}

void Changed(bool on) { gOn = on; }

}  // namespace

Tweak gFastMemory{"fast_memory", Install, false, Changed};
