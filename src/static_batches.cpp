// Every wall, floor and cliff rock is an object of its own for the game, with a draw call of its
// own. The engine can draw many copies of one mesh at once, as it does with trees. Here the same
// parts that stand still are handed over to such a group. The parts themselves stay in the world:
// only their drawing moves, and comes back as soon as one of them is changed or moved.
// A group is never edited: when its parts change, a new one takes its place in the same frame.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "tweak.h"

namespace {

template <class T>
T& At(const void* p, size_t offset) { return *reinterpret_cast<T*>(const_cast<char*>(static_cast<const char*>(p)) + offset); }

constexpr size_t kObjectFlags = 8;  // UObject
// UActorComponent, USceneComponent, UPrimitiveComponent, UStaticMeshComponent
constexpr size_t kWorld = 480, kTransform = 640, kFarthest = 1024, kDrawFlags = 1032, kLastRendered = 1672, kSceneProxy = 1968;
constexpr size_t kForcedLod = 2412, kLods = 2504, kLodCount = 2512, kLodStride = 176, kLodColors = 48;
constexpr size_t kPresent = 3064, kRebuildsTree = 3316;  // UHierarchicalInstancedStaticMeshComponent
constexpr size_t kFlags = 60, kMaterialFlags = 488;  // FPrimitiveSceneProxy, FStaticMeshSceneProxy
constexpr uint32_t kMaterialKinds = 0x1F0000, kTranslucent = 0x1C0000;
constexpr uint64_t kDrawFlagBits = 0xFFFFFFFFFFFBull;  // all but "known to the texture streaming"
constexpr int kInstanced = 7;     // EMaterialUsage
constexpr int kTransient = 0x40;  // EObjectFlags

constexpr size_t kFewest = 6;     // a group for less is not worth it
constexpr float kCell = 10000;    // parts of one group are near each other
constexpr double kSettled = 1;    // seconds a new part is left alone
constexpr int kRestless = 3;      // times a part may leave a group
constexpr int kLooks = 100, kBuilds = 4;  // per frame

struct Vec { float x, y, z; };
struct alignas(16) Transform { float rotation[4]; Vec move, scale; };
struct Name { int32_t index, number; };
struct Key {
    UObject* mesh = nullptr;
    std::vector<UObject*> materials;
    uint64_t flags = 0, drawFlags = 0;
    uint32_t materialFlags = 0;
    int lod = 0, mobility = 0, cell[3] = {};
    float farthest = 0;
    auto All() const { return std::tie(mesh, materials, flags, drawFlags, materialFlags, lod, mobility, cell[0], cell[1], cell[2], farthest); }
    bool operator<(const Key& o) const { return All() < o.All(); }
};
struct Group {
    UObject *actor = nullptr, *component = nullptr;
    std::vector<UObject*> members;
    bool drawn = false, changed = false;
};
struct Part {
    const Key* key = nullptr;  // of its group
    bool drawn = true;         // the game still draws it itself
    bool redrawn = false;      // my own redraw is on its way
};

void* (*gCreateProxy)(UObject*);
void (*gCreate)(UObject*);
void (*gDestroy)(UObject*);
void (*gMoved)(UObject*);
UObject* (*gConstruct)(UObject*, UObject*, Name, int, int, UObject*, bool, void*, bool);
void (*gRegister)(UObject*, UObject*);
void (*gSetMesh)(UObject*, UObject*);
void (*gSetMaterial)(UObject*, int, UObject*);
void (*gSetDistances)(UObject*, int, int);
void (*gSetMobility)(UObject*, uint8_t);
void (*gSetCollision)(UObject*, uint8_t);
void (*gRedraw)(UObject*);
int (*gAdd)(UObject*, const Transform*);
void* (*gMalloc)(size_t, uint32_t);
bool (*gBuildTree)(UObject*, bool, bool);
bool (*gHasUsage)(const UObject*, int);
void* (*gLightmap)(const UObject*, const void*);
UObject *gPartClass, *gGroupClass, *gActorClass, *gDynamicMaterial, *gMaterialInstance, *gGetMaterial, *gDestroyActor;
int gMesh, gParent, gMobility, gRoot, gMaterialSlots;

bool gOn, gFind;
UObject* gMap;
std::recursive_mutex gLock;  // the engine redraws several objects at once
std::unordered_map<UObject*, Part> gParts;
std::unordered_map<UObject*, int> gLeft;
std::vector<std::pair<UObject*, double>> gNew;
std::vector<UObject*> gJoined;
std::map<Key, Group> gGroups;
std::unordered_map<UObject*, Group*> gByComponent;

double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

void Leave(UObject* c, Part& p) {
    const auto it = gGroups.find(*p.key);
    p.key = nullptr;
    if (it == gGroups.end()) return;
    auto& m = it->second.members;
    m.erase(std::remove(m.begin(), m.end(), c), m.end());
    it->second.changed = true;
    ++gLeft[c];
}

// The engine asks for what is needed to draw the object.
void* CreateProxy(UObject* c) {
    if (gOn && api->object_class(c) == gPartClass) {
        std::lock_guard<std::recursive_mutex> lock(gLock);
        const auto it = gParts.find(c);
        if (it != gParts.end() && it->second.key) {
            it->second.drawn = false;
            return nullptr;
        }
        gParts[c] = {};
        gNew.push_back({c, Now()});
    }
    return gCreateProxy(c);
}

void Create(UObject* c) {
    if (gOn) {
        std::lock_guard<std::recursive_mutex> lock(gLock);
        const auto it = gByComponent.find(c);
        if (it != gByComponent.end()) it->second->drawn = true;
    }
    gCreate(c);
}

void Destroy(UObject* c) {
    {
        std::lock_guard<std::recursive_mutex> lock(gLock);
        const auto g = gByComponent.find(c);
        if (g != gByComponent.end()) g->second->drawn = false;
        const auto it = gParts.find(c);
        if (it != gParts.end()) {
            if (it->second.redrawn) {
                it->second.redrawn = false;
            } else {
                if (it->second.key) Leave(c, it->second);
                gParts.erase(it);
            }
        }
    }
    gDestroy(c);
}

void Moved(UObject* c) {
    if (gOn) {
        std::lock_guard<std::recursive_mutex> lock(gLock);
        const auto it = gParts.find(c);
        if (it != gParts.end()) {
            gLeft[c] = kRestless;
            if (it->second.key) {
                Leave(c, it->second);
                gRedraw(c);
            }
        }
    }
    gMoved(c);
}

bool Materials(UObject* c, std::vector<UObject*>& out) {
    UObject* mesh = At<UObject*>(c, gMesh);
    if (!mesh) return false;
    const int slots = At<int>(mesh, gMaterialSlots + 8);
    for (int i = 0; i < slots; ++i) {
        struct { int index, room; UObject* material; } p = {i, 0, nullptr};
        api->process_event(c, gGetMaterial, &p);
        if (!p.material) return false;
        out.push_back(p.material);
    }
    return slots > 0;
}

bool Describe(UObject* c, Key& key) {
    const void* proxy = At<void*>(c, kSceneProxy);
    if (!proxy || At<UObject*>(c, kWorld) != gMap) return false;
    const Transform& t = At<Transform>(c, kTransform);
    key.mesh = At<UObject*>(c, gMesh);
    key.flags = At<uint64_t>(proxy, kFlags);
    key.drawFlags = At<uint64_t>(c, kDrawFlags) & kDrawFlagBits;
    key.materialFlags = At<uint32_t>(proxy, kMaterialFlags);
    key.lod = At<int>(c, kForcedLod);
    key.mobility = At<uint8_t>(c, gMobility);
    key.farthest = At<float>(c, kFarthest);
    key.cell[0] = std::floor(t.move.x / kCell), key.cell[1] = std::floor(t.move.y / kCell), key.cell[2] = std::floor(t.move.z / kCell);
    if ((key.materialFlags & kTranslucent) || !(key.materialFlags & kMaterialKinds) || t.scale.x <= 0 || t.scale.y <= 0 || t.scale.z <= 0) return false;
    for (int i = 0; i < At<int>(c, kLodCount); ++i) {
        const char* lod = At<char*>(c, kLods) + i * kLodStride;
        if (At<void*>(lod, kLodColors) || gLightmap(c, lod)) return false;
    }
    if (!Materials(c, key.materials)) return false;
    for (UObject* m : key.materials) {
        if (api->is_a(m, gDynamicMaterial)) return false;
        while (m && api->is_a(m, gMaterialInstance)) m = At<UObject*>(m, gParent);
        if (!m || !gHasUsage(m, kInstanced)) return false;
    }
    return true;
}

void Remove(UObject* actor, UObject* component) {
    gByComponent.erase(component);
    struct { char room[16]; } none = {};
    if (actor) api->process_event(actor, gDestroyActor, &none);
}

bool Build(const Key& key, Group& g) {
    UObject* actor = api->spawn_actor(gActorClass, 0, 0, 0, 0);
    if (!actor) return false;
    At<int>(actor, kObjectFlags) |= kTransient;
    UObject* c = gConstruct(gGroupClass, actor, {0, 0}, kTransient, 0, nullptr, false, nullptr, false);
    if (!c) return false;
    At<UObject*>(actor, gRoot) = c;  // keeps it from being collected
    gSetCollision(c, 0);
    gSetMobility(c, key.mobility);
    gSetMesh(c, key.mesh);
    for (size_t i = 0; i < key.materials.size(); ++i) gSetMaterial(c, i, key.materials[i]);
    uint64_t& flags = At<uint64_t>(c, kDrawFlags);
    flags = (flags & ~kDrawFlagBits) | key.drawFlags;
    At<int>(c, kForcedLod) = key.lod;
    if (key.farthest > 0) gSetDistances(c, key.farthest, key.farthest);
    At<bool>(c, kRebuildsTree) = false;
    for (UObject* m : g.members) gAdd(c, &At<Transform>(m, kTransform));
    struct Bits { uint32_t* data; int count, room; };
    const int words = (g.members.size() + 31) / 32;
    Bits& present = At<Bits>(c, kPresent);  // the game's own list of the copies that are not harvested
    if (!present.data) {
        present = {static_cast<uint32_t*>(gMalloc(words * 4, 0)), words, words};
        std::memset(present.data, 0xff, words * 4);
    }
    gBuildTree(c, false, true);
    Remove(g.actor, g.component);
    g.actor = actor, g.component = c;
    gByComponent[c] = &g;
    gRegister(c, gMap);
    return true;
}

// The parts are drawn by the game again.
void Dissolve(Group& g) {
    if (g.drawn) Remove(g.actor, g.component);
    else gByComponent.erase(g.component);
    for (UObject* c : g.members) {
        const auto it = gParts.find(c);
        if (it == gParts.end()) continue;
        it->second.key = nullptr;
        if (!it->second.drawn || it->second.redrawn) gRedraw(c);
    }
    g.members.clear();
}

void Find() {
    api->for_each_object(gPartClass, [](UObject* c, void*) {
        if (api->object_class(c) == gPartClass && At<void*>(c, kSceneProxy) && gParts.emplace(c, Part{}).second) gNew.push_back({c, 0});
        return 1;
    }, nullptr);
}

void EveryFrame(void*) {
    std::lock_guard<std::recursive_mutex> lock(gLock);
    UObject* map = api->get_world();
    if (map != gMap) {  // the old world is gone with all its groups
        gMap = map;
        gGroups.clear(), gByComponent.clear(), gLeft.clear(), gJoined.clear();
        for (auto it = gParts.begin(); it != gParts.end();) it = it->second.key ? gParts.erase(it) : std::next(it);
    }
    if (!map) return;
    if (!gOn) {
        for (auto& [key, g] : gGroups) Dissolve(g);
        gGroups.clear(), gParts.clear(), gNew.clear(), gJoined.clear();
        return;
    }
    if (gFind) gFind = false, Find();

    // Parts that were removed or changed in the very frame they joined.
    for (UObject* c : gJoined) {
        const auto it = gParts.find(c);
        if (it == gParts.end() || !it->second.key) continue;
        Part& p = it->second;
        std::vector<UObject*> materials;
        if (p.drawn) {
            Leave(c, p);
            gParts.erase(it);
        } else if (!Materials(c, materials) || materials != p.key->materials || At<UObject*>(c, gMesh) != p.key->mesh) {
            Leave(c, p);
            gRedraw(c);
        }
    }
    gJoined.clear();

    const double now = Now();
    size_t looked = 0;
    for (; looked < gNew.size() && looked < kLooks && now - gNew[looked].second > kSettled; ++looked) {
        UObject* c = gNew[looked].first;
        const auto it = gParts.find(c);
        const auto left = gLeft.find(c);
        if (it == gParts.end() || it->second.key || (left != gLeft.end() && left->second >= kRestless)) continue;
        Key key;
        if (!Describe(c, key)) continue;
        const auto g = gGroups.emplace(std::move(key), Group{}).first;
        it->second.key = &g->first;
        g->second.members.push_back(c);
        g->second.changed = true;
    }
    gNew.erase(gNew.begin(), gNew.begin() + looked);

    int builds = 0;
    const bool settling = looked == kLooks;  // more parts are coming
    for (auto it = gGroups.begin(); it != gGroups.end() && builds < kBuilds;) {
        Group& g = it->second;
        const bool lost = g.component && !g.drawn;
        if (lost || (g.component && g.members.size() < kFewest) || g.members.empty()) {
            Dissolve(g);
            it = gGroups.erase(it);
            ++builds;
            continue;
        }
        if (g.changed && g.members.size() >= kFewest && !settling) {
            ++builds;
            g.changed = !Build(it->first, g);
            if (!g.changed) {
                for (UObject* c : g.members) {
                    Part& p = gParts[c];
                    if (!p.drawn || p.redrawn) continue;
                    p.redrawn = true;
                    gRedraw(c);
                    gJoined.push_back(c);
                }
            }
        }
        ++it;
    }

    static int frame;
    if (++frame % 4) return;
    for (auto& [key, g] : gGroups) {
        if (!g.component) continue;
        const float seen = At<float>(g.component, kLastRendered);
        for (UObject* c : g.members) At<float>(c, kLastRendered) = std::max(At<float>(c, kLastRendered), seen);
    }
}

void Changed(bool on) {
    if (on && !gOn) gFind = true;
    gOn = on;
}

bool Install() {
    gPartClass = api->find_object("/Script/Engine.StaticMeshComponent");
    gGroupClass = api->find_object("/Script/Engine.HierarchicalInstancedStaticMeshComponent");
    gActorClass = api->find_object("/Script/Engine.Actor");
    gDynamicMaterial = api->find_object("/Script/Engine.MaterialInstanceDynamic");
    gMaterialInstance = api->find_object("/Script/Engine.MaterialInstance");
    UObject* mesh = api->find_object("/Script/Engine.StaticMesh");
    if (!gPartClass || !gGroupClass || !gActorClass || !gDynamicMaterial || !gMaterialInstance || !mesh) return false;
    gGetMaterial = api->find_function(gPartClass, "GetMaterial");
    gDestroyActor = api->find_function(gActorClass, "K2_DestroyActor");
    gMesh = api->property_offset(gPartClass, "StaticMesh");
    gMobility = api->property_offset(gPartClass, "Mobility");
    gParent = api->property_offset(gMaterialInstance, "Parent");
    gRoot = api->property_offset(gActorClass, "RootComponent");
    gMaterialSlots = api->property_offset(mesh, "StaticMaterials");
    if (!gGetMaterial || !gDestroyActor || gMesh < 0 || gMobility < 0 || gParent < 0 || gRoot < 0 || gMaterialSlots < 0) return false;

    gConstruct = Symbol<decltype(gConstruct)>("_Z30StaticConstructObject_InternalP6UClassP7UObject5FName12EObjectFlags20EInternalObjectFlagsS2_bP22FObjectInstancingGraphb");
    gRegister = Symbol<decltype(gRegister)>("_ZN15UActorComponent26RegisterComponentWithWorldEP6UWorld");
    gSetMesh = Symbol<decltype(gSetMesh)>("_ZN20UStaticMeshComponent13SetStaticMeshEP11UStaticMesh");
    gSetMaterial = Symbol<decltype(gSetMaterial)>("_ZN14UMeshComponent11SetMaterialEiP18UMaterialInterface");
    gSetDistances = Symbol<decltype(gSetDistances)>("_ZN29UInstancedStaticMeshComponent16SetCullDistancesEii");
    gSetMobility = Symbol<decltype(gSetMobility)>("_ZN15USceneComponent11SetMobilityEN18EComponentMobility4TypeE");
    gSetCollision = Symbol<decltype(gSetCollision)>("_ZN19UPrimitiveComponent19SetCollisionEnabledEN17ECollisionEnabled4TypeE");
    gRedraw = Symbol<decltype(gRedraw)>("_ZN15UActorComponent20MarkRenderStateDirtyEv");
    gAdd = Symbol<decltype(gAdd)>("_ZN41UHierarchicalInstancedStaticMeshComponent11AddInstanceERK10FTransform");
    gBuildTree = Symbol<decltype(gBuildTree)>("_ZN41UHierarchicalInstancedStaticMeshComponent19BuildTreeIfOutdatedEbb");
    gHasUsage = Symbol<decltype(gHasUsage)>("_ZNK9UMaterial14GetUsageByFlagE14EMaterialUsage");
    gLightmap = Symbol<decltype(gLightmap)>("_ZNK20UStaticMeshComponent19GetMeshMapBuildDataERK27FStaticMeshComponentLODInfo");
    gMalloc = Symbol<decltype(gMalloc)>("_ZN7FMemory6MallocEyj");
    void* proxy = Symbol<void*>("_ZN20UStaticMeshComponent16CreateSceneProxyEv");
    void* create = Symbol<void*>("_ZN19UPrimitiveComponent28CreateRenderState_ConcurrentEv");
    void* destroy = Symbol<void*>("_ZN19UPrimitiveComponent29DestroyRenderState_ConcurrentEv");
    void* moved = Symbol<void*>("_ZN19UPrimitiveComponent30SendRenderTransform_ConcurrentEv");
    if (!gConstruct || !gRegister || !gSetMesh || !gSetMaterial || !gSetDistances || !gSetMobility || !gSetCollision || !gRedraw || !gAdd || !gMalloc || !gBuildTree || !gHasUsage || !gLightmap || !proxy || !create || !destroy || !moved) return false;

    gDestroy = reinterpret_cast<decltype(gDestroy)>(api->inline_hook(destroy, reinterpret_cast<void*>(Destroy)));
    if (!gDestroy) return false;
    gMoved = reinterpret_cast<decltype(gMoved)>(api->inline_hook(moved, reinterpret_cast<void*>(Moved)));
    gCreate = reinterpret_cast<decltype(gCreate)>(api->inline_hook(create, reinterpret_cast<void*>(Create)));
    gCreateProxy = reinterpret_cast<decltype(gCreateProxy)>(api->inline_hook(proxy, reinterpret_cast<void*>(CreateProxy)));
    if (!gMoved || !gCreate || !gCreateProxy) return false;
    api->on_tick(EveryFrame, nullptr);
    return true;
}

}  // namespace

Tweak gStaticBatches{"static_batches", Install, false, Changed};
