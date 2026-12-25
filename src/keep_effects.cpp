// The camera loads the materials of all screen effects (poison, gas mask, heat, ..) while it waits,
// though none is shown. Nothing holds them, so they go away with the next garbage collection and
// the game stops to load them again.
#include <atomic>
#include <cstdint>
#include <vector>

#include "tweak.h"

namespace {

constexpr uint32_t kRootSet = 1u << 30;  // EInternalObjectFlags

struct Item {
    void* object;
    std::atomic<uint32_t> flags;
    int cluster, serial;
};

struct Object {
    void* vtable;
    uint32_t flags;
    int index;
};

void (*gUpdateCamera)(void*, float);
bool (*gResolve)(void*, const void*);
UObject* (*gFind)(const void*);
char* gObjects;
UObject* gMaterial;

bool gOn, gInCamera;
std::vector<Object*> gKept;

std::atomic<uint32_t>& Flags(const Object* o) { return (*reinterpret_cast<Item**>(gObjects + 16))[o->index].flags; }

void UpdateCamera(void* camera, float seconds) {
    gInCamera = true;
    gUpdateCamera(camera, seconds);
    gInCamera = false;
}

bool Resolve(void* assets, const void* reference) {
    const bool loaded = gResolve(assets, reference);
    if (loaded && gOn && gInCamera) {
        UObject* found = gFind(reference);
        if (found && api->is_a(found, gMaterial)) {
            Object* o = reinterpret_cast<Object*>(found);
            if (!(Flags(o).fetch_or(kRootSet) & kRootSet)) gKept.push_back(o);
        }
    }
    return loaded;
}

bool Install() {
    void* updateCamera = Symbol<void*>("_ZN27AShooterPlayerCameraManager12UpdateCameraEf");
    void* resolve = Symbol<void*>("_ZN13UPrimalAssets20SyncResolveReferenceERK21FStringAssetReference");
    gFind = Symbol<decltype(gFind)>("_ZNK21FStringAssetReference13ResolveObjectEv");
    gObjects = Symbol<char*>("GUObjectArray");
    gMaterial = api->find_object("/Script/Engine.MaterialInterface");
    if (!updateCamera || !resolve || !gFind || !gObjects || !gMaterial) return false;
    gUpdateCamera = reinterpret_cast<decltype(gUpdateCamera)>(api->inline_hook(updateCamera, reinterpret_cast<void*>(UpdateCamera)));
    if (!gUpdateCamera) return false;
    gResolve = reinterpret_cast<decltype(gResolve)>(api->inline_hook(resolve, reinterpret_cast<void*>(Resolve)));
    return gResolve != nullptr;
}

void Changed(bool on) {
    gOn = on;
    if (on) return;
    for (Object* o : gKept) Flags(o).fetch_and(~kRootSet);
    gKept.clear();
}

}  // namespace

Tweak gKeepEffects{"keep_effects", Install, false, Changed};
