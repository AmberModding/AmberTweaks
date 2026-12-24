// The game animates every creature inside the view angle, also those behind a hill or a cliff. Here
// a creature that the ground or one rock covers completely is treated as the game treats a creature
// behind the camera: its pose waits until it, or its shadow, can be seen.
#include <atomic>
#include <cstdint>
#include <cstring>
#include <unordered_map>

#include "tweak.h"

namespace {

struct Vec { float x, y, z; };

template <class T>
T& At(void* p, size_t offset) { return *reinterpret_cast<T*>(static_cast<char*>(p) + offset); }

// USkinnedMeshComponent
constexpr size_t kOwner = 424, kWorld = 480, kOrigin = 612, kExtent = 624, kRadius = 636, kLastRender = 1672;
constexpr size_t kNearDistance = 2596, kUpdateFlag = 2649, kMaster = 2784, kAnimInstance = 3320;
// UWorld, ULocalPlayer
constexpr size_t kGameInstance = 424, kWorldTime = 2920, kViewLocation = 120;

constexpr float kNear = 2500;         // closer creatures are always animated
constexpr float kGrow = 1.25f;        // a larger box is tested, so that the pose is ready when it comes out
constexpr float kShadowLength = 20000;
constexpr double kHiddenTime = 0.05, kSeenTime = 0.2;  // seconds between two tests

using TickFn = void (*)(void*, float, int, void*);
using TraceFn = bool (*)(void*, void*, const Vec*, const Vec*, const void*, const void*);
using ParamsFn = void (*)(void*, uint64_t, const void*, bool, void*);

TickFn gTick;
TraceFn gTrace;
void* (*gLocalPlayer)(void*, int);
bool (*gHasRider)(void*);
bool (*gMontagePlaying)(void*);
void* (*gWeakGet)(const void*);
void (*gIgnore)(void*, const void*);
ParamsFn gInitParams;
UObject *gDino, *gMesh, *gFoliage, *gVolume, *gLandscape;
int gHitComponent, gHitFace, gHitItem, gHitPoint;
alignas(16) uint8_t gParams[256];

std::atomic<bool> gOn{false};
uint32_t gFrame;

struct State { void* owner; double next; uint32_t seen; bool dino, hidden; };
std::unordered_map<void*, State> gStates;
void* gStatesWorld;

void Reset(void* world) {
    gStatesWorld = world;
    gStates.clear();
    // What it holds on the heap is only the volumes looked through on one map.
    gInitParams(gParams, 0, nullptr, true, nullptr);
    gParams[19] = 1;  // bReturnFaceIndex: tells triangles from the rough shapes around a mesh
}

// What covers the line between the points: the ground or the triangles of one solid mesh, or 0.
uint64_t Cover(void* world, const Vec& from, const Vec& to) {
    static const struct { int types; uint8_t ignore; } kStatic = {1, 0};  // WorldStatic
    for (int tries = 0; tries < 4; ++tries) {
        alignas(16) uint8_t hit[512] = {};
        if (!gTrace(world, hit, &from, &to, &kStatic, gParams)) return 0;
        void* c = gWeakGet(hit + gHitComponent);
        if (!c) return 0;
        UObject* cls = api->object_class(static_cast<UObject*>(c));
        if (cls == gLandscape) return 1;  // its parts continue each other
        if (cls == gMesh || cls == gFoliage)
            return At<int>(hit, gHitFace) < 0 ? 0 : reinterpret_cast<uint64_t>(c) ^ static_cast<uint64_t>(At<int>(hit, gHitItem)) << 48;
        if (cls != gVolume) return 0;
        gIgnore(gParams, c);  // invisible: look through it from now on
    }
    return 0;
}

bool Hidden(void* c, void* world, const Vec& eye) {
    const Vec o = At<Vec>(c, kOrigin), e = At<Vec>(c, kExtent);
    const uint64_t cover = Cover(world, eye, o);
    if (!cover) return false;
    for (int i = 0; i < 8; ++i) {
        const Vec p = {o.x + (i & 1 ? e.x : -e.x) * kGrow, o.y + (i & 2 ? e.y : -e.y) * kGrow, o.z + (i & 4 ? e.z : -e.z * 0.5f) * kGrow};
        if (Cover(world, eye, p) != cover) return false;
    }
    return true;
}

// Whether the place where the sun drops its shadow is covered too.
bool ShadowHidden(void* c, void* world, const Vec& eye) {
    float sun[3], distance;
    if (!SunShadows(sun, distance)) return true;
    const Vec o = At<Vec>(c, kOrigin), e = At<Vec>(c, kExtent);
    const float dx = o.x - eye.x, dy = o.y - eye.y, dz = o.z - eye.z, far = distance + kShadowLength;
    if (dx * dx + dy * dy + dz * dz > far * far) return true;
    static const struct { int types; uint8_t ignore; } kStatic = {1, 0};
    for (int i = 0; i < 5; ++i) {
        Vec p = o;
        if (i < 4) p = {o.x + (i & 1 ? e.x : -e.x) * kGrow, o.y + (i & 2 ? e.y : -e.y) * kGrow, o.z + e.z * kGrow};
        const Vec end = {p.x + sun[0] * kShadowLength, p.y + sun[1] * kShadowLength, p.z + sun[2] * kShadowLength};
        alignas(16) uint8_t hit[512] = {};
        if (!gTrace(world, hit, &p, &end, &kStatic, gParams)) return false;
        const Vec ground = At<Vec>(hit, gHitPoint);
        const Vec above = {ground.x - sun[0] * 50, ground.y - sun[1] * 50, ground.z - sun[2] * 50};
        if (!Cover(world, eye, above)) return false;
    }
    return true;
}

bool Test(void* c) {
    void* world = At<void*>(c, kWorld);
    void* owner = At<void*>(c, kOwner);
    if (!world || !owner || At<uint8_t>(c, kUpdateFlag) != 2 || At<void*>(c, kMaster)) return false;
    // The game leaves it alone already.
    const double now = At<double>(world, kWorldTime);
    if (At<double>(c, kLastRender) <= now - 1) return false;
    if (world != gStatesWorld) Reset(world);
    State& s = gStates[c];
    if (s.owner != owner) s = {owner, 0, 0, api->is_a(static_cast<UObject*>(owner), gDino) != 0, false};
    s.seen = gFrame;
    if (!s.dino) return false;
    if (now < s.next && s.next < now + 1) return s.hidden;  // the clock starts again with a map
    s.hidden = false;
    void* game = At<void*>(world, kGameInstance);
    void* player = game ? gLocalPlayer(game, 0) : nullptr;
    if (player) {
        const Vec eye = At<Vec>(player, kViewLocation), o = At<Vec>(c, kOrigin);
        const float x = o.x - eye.x, y = o.y - eye.y, z = o.z - eye.z, near = kNear + At<float>(c, kRadius);
        void* anim = At<void*>(c, kAnimInstance);
        s.hidden = x * x + y * y + z * z > near * near && !gHasRider(owner) && !(anim && gMontagePlaying(anim)) && Hidden(c, world, eye) && ShadowHidden(c, world, eye);
    }
    s.next = now + (s.hidden ? kHiddenTime : kSeenTime);
    return s.hidden;
}

void TickComponent(void* c, float dt, int type, void* function) {
    if (!gOn.load(std::memory_order_relaxed) || !Test(c)) return gTick(c, dt, type, function);
    constexpr double kNever = -1000;
    double rendered = At<double>(c, kLastRender);
    const float near = At<float>(c, kNearDistance);
    At<double>(c, kLastRender) = kNever;
    At<float>(c, kNearDistance) = 0;
    gTick(c, dt, type, function);
    At<float>(c, kNearDistance) = near;
    // The rendering thread may have written a newer time meanwhile.
    double expected = kNever;
    __atomic_compare_exchange(&At<double>(c, kLastRender), &expected, &rendered, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

void EveryFrame(void*) {
    if (++gFrame % 1024 == 0)
        for (auto it = gStates.begin(); it != gStates.end();) it = gFrame - it->second.seen > 600 ? gStates.erase(it) : std::next(it);
}

bool Install() {
    void* tick = Symbol<void*>("_ZN21USkinnedMeshComponent13TickComponentEf10ELevelTickP27FActorComponentTickFunction");
    gTrace = Symbol<TraceFn>("_ZNK6UWorld27LineTraceSingleByObjectTypeER10FHitResultRK7FVectorS4_RK27FCollisionObjectQueryParamsRK21FCollisionQueryParams");
    gInitParams = Symbol<ParamsFn>("_ZN21FCollisionQueryParamsC1E5FNameRK7TStatIdbPK6AActor");
    gLocalPlayer = Symbol<void* (*)(void*, int)>("_ZNK13UGameInstance21GetLocalPlayerByIndexEi");
    gHasRider = Symbol<bool (*)(void*)>("_ZN20APrimalDinoCharacter8HasRiderEv");
    gMontagePlaying = Symbol<bool (*)(void*)>("_ZNK13UAnimInstance19IsAnyMontagePlayingEv");
    gWeakGet = Symbol<void* (*)(const void*)>("_ZNK14FWeakObjectPtr3GetEv");
    gIgnore = Symbol<void (*)(void*, const void*)>("_ZN21FCollisionQueryParams19AddIgnoredComponentEPK19UPrimitiveComponent");
    gDino = api->find_object("/Script/ShooterGame.PrimalDinoCharacter");
    gMesh = api->find_object("/Script/Engine.StaticMeshComponent");
    gFoliage = api->find_object("/Script/Foliage.FoliageInstancedStaticMeshComponent");
    gVolume = api->find_object("/Script/Engine.BrushComponent");
    gLandscape = api->find_object("/Script/Landscape.LandscapeHeightfieldCollisionComponent");
    UObject* hit = api->find_object("/Script/Engine.HitResult");
    if (!tick || !gTrace || !gInitParams || !gIgnore || !gLocalPlayer || !gHasRider || !gMontagePlaying || !gWeakGet || !gDino || !gMesh || !gFoliage || !gVolume || !gLandscape || !hit)
        return false;
    gHitComponent = api->property_offset(hit, "Component");
    gHitFace = api->property_offset(hit, "FaceIndex");
    gHitItem = api->property_offset(hit, "Item");
    gHitPoint = api->property_offset(hit, "ImpactPoint");
    if (gHitComponent < 0 || gHitPoint < 0 || gHitFace < 0 || gHitItem < 0) return false;
    gTick = reinterpret_cast<TickFn>(api->inline_hook(tick, reinterpret_cast<void*>(TickComponent)));
    if (!gTick) return false;
    api->on_tick(EveryFrame, nullptr);
    return true;
}

void Changed(bool on) { gOn = on; }

}  // namespace

Tweak gHiddenAnimation{"hidden_animation", Install, false, Changed};
