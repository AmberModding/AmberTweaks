// Caves, water and so on have zones with their own colours and light. Every frame the game measures
// the exact distance from the camera to the shape of every such zone on the map. Here a zone whose
// box is already farther away than its effect reaches is left out.
#include <atomic>
#include <cmath>
#include <cstdint>
#include <sys/mman.h>
#include <unistd.h>

#include "tweak.h"

namespace {

template <class T>
T& At(void* p, size_t offset) { return *reinterpret_cast<T*>(static_cast<char*>(p) + offset); }

constexpr size_t kBrush = 1512;                 // AVolume
constexpr size_t kOrigin = 612, kExtent = 624;  // USceneComponent
constexpr size_t kFace = 1544;                   // IInterface_PostProcessVolume in the volume
constexpr float kSpare = 10;                    // for rounding

using InsideFn = bool (*)(void*, float, float, float, float, float*);
InsideFn gInside;
int gReach;
std::atomic<bool> gOn{false};

bool Inside(void* face, float x, float y, float z, float radius, float* distance) {
    void* zone = static_cast<char*>(face) - kFace;
    void* brush = gOn.load(std::memory_order_relaxed) ? At<void*>(zone, kBrush) : nullptr;
    if (brush) {
        const float p[3] = {x, y, z};
        const float *o = &At<float>(brush, kOrigin), *e = &At<float>(brush, kExtent);
        float sum = 0;
        for (int i = 0; i < 3; ++i) {
            const float out = std::fabs(p[i] - o[i]) - e[i];
            if (out > 0) sum += out * out;
        }
        const float away = std::sqrt(sum);
        if (away > std::fmax(At<float>(zone, gReach), radius) + kSpare) {
            if (distance) *distance = away;
            return false;
        }
    }
    return gInside(face, x, y, z, radius, distance);
}

// Only the table of effect zones is changed: mods for other volumes hook the function behind it.
bool Install() {
    constexpr char kName[] = "_ZThn1544_N18APostProcessVolume16EncompassesPointE7FVectorfPf";
    void** table = Symbol<void**>("_ZTV18APostProcessVolume");
    void* original = Symbol<void*>(kName);
    UObject* zone = api->find_object("/Script/Engine.PostProcessVolume");
    gReach = zone ? api->property_offset(zone, "BlendRadius") : -1;
    if (!table || !original || gReach < 0) return false;
    int i = 0;
    while (i < 1000 && table[i] != original) ++i;
    if (i == 1000) return false;
    const uintptr_t page = sysconf(_SC_PAGESIZE);
    void* start = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(table + i) & ~(page - 1));
    if (mprotect(start, page, PROT_READ | PROT_WRITE) != 0) return false;
    gInside = reinterpret_cast<InsideFn>(original);
    __atomic_store_n(table + i, reinterpret_cast<void*>(Inside), __ATOMIC_RELEASE);
    mprotect(start, page, PROT_READ);
    return true;
}

void Changed(bool on) { gOn = on; }

}  // namespace

Tweak gEffectZones{"effect_zones", Install, false, Changed};
