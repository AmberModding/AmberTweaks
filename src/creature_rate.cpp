// The game was made for 30 frames a second, but computes every creature in every frame: at 60 twice
// as often as planned, at 120 four times. Here a creature is computed about 30 times a second at any
// frame rate, each one in frames of its own, and the render thread draws the poses in between.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <pthread.h>
#include <unordered_map>
#include <vector>

#include "tweak.h"

int gMergedFrames = 1;

namespace {

struct Vec { float x, y, z; };
struct Quat { float x, y, z, w; };
struct Transform { Quat r; float t[3], s[3]; };
struct Bone { float m[4][4]; };

template <class T>
T& At(void* p, size_t offset) { return *reinterpret_cast<T*>(static_cast<char*>(p) + offset); }

// UObject, FTickFunction, AActor, ACharacter
constexpr size_t kClass = 16, kTarget = 80, kActorMesh = 1592;
// UActorComponent, USceneComponent, UPrimitiveComponent, USkinnedMeshComponent
constexpr size_t kDirty = 400, kOwner = 424, kOrigin = 612, kRadius = 636, kToWorld = 640;
constexpr size_t kLastRender = 1672, kProxy = 1968, kMeshObject = 2664;
constexpr uint32_t kPoseDirty = 0x80;
// UWorld, ULocalPlayer
constexpr size_t kGameInstance = 424, kFrame = 464, kWorldTime = 2920, kDelta = 2960, kViewLocation = 120;
// FSkeletalMeshObjectGPUSkin and the data of its pose
constexpr size_t kPose = 128, kBones = 8, kBoneCount = 16, kLod = 40;

constexpr float kStep = 1 / 30.f;    // seconds
constexpr float kNear = 1000;        // closer creatures are computed in every frame
constexpr float kJump = 400;         // moved further in one step: put there, not walked
constexpr uint32_t kCheck = 16;      // frames between two looks at the distance
constexpr int kLastGroup = 6;        // TG_LastDemotable

std::atomic<bool> gOn{false};

template <class F>
bool Find(const char* name, F& f) { return (f = Symbol<F>(name)) != nullptr; }

template <class F>
bool Hook(const char* name, F replacement, F& original) {
    void* target = Symbol<void*>(name);
    original = target ? reinterpret_cast<F>(api->inline_hook(target, reinterpret_cast<void*>(replacement))) : nullptr;
    return original != nullptr;
}

// ---- Render thread: the poses in between ----

// A mesh in one frame of the game. "show" is the moment on screen, "made" that of its last step.
struct Entry { void* object; Transform world; double show, made; bool stepped, posed; };

struct Picture {
    std::vector<Bone> from, to;  // both as seen from "world"
    Transform world;
    double fromTime, toTime;
    float part;
    int lod;
    uint32_t seen, stepped;
    bool waiting;  // the game is about to send the pose of this step
};

using UpdateFn = void (*)(void*, void*, void*, void*, void*, uint32_t);
UpdateFn gUpdate;
void (*gUpload)(void*, void*, void*, uint32_t, bool);
void (*gWait)(void*);
void* (*gCommands)();
void* (*gGraph)();
int* gRenderThread;
bool* gThreaded;
uint32_t* gFrameNumber;

std::unordered_map<void*, Picture> gPictures;
uint32_t gShown;

void Axes(const Quat& q, float (&a)[3][3]) {
    const float x = q.x, y = q.y, z = q.z, w = q.w;
    a[0][0] = 1 - 2 * (y * y + z * z); a[0][1] = 2 * (x * y + z * w); a[0][2] = 2 * (x * z - y * w);
    a[1][0] = 2 * (x * y - z * w); a[1][1] = 1 - 2 * (x * x + z * z); a[1][2] = 2 * (y * z + x * w);
    a[2][0] = 2 * (x * z + y * w); a[2][1] = 2 * (y * z - x * w); a[2][2] = 1 - 2 * (x * x + y * y);
}

// The same place in the world, seen from "b" instead of "a".
void Rebase(std::vector<Bone>& bones, const Transform& a, const Transform& b) {
    float ra[3][3], rb[3][3], d[4][3];
    Axes(a.r, ra);
    Axes(b.r, rb);
    const float move[3] = {a.t[0] - b.t[0], a.t[1] - b.t[1], a.t[2] - b.t[2]};
    for (int j = 0; j < 3; ++j) {
        for (int i = 0; i < 3; ++i)
            d[i][j] = a.s[i] * (ra[i][0] * rb[j][0] + ra[i][1] * rb[j][1] + ra[i][2] * rb[j][2]) / b.s[j];
        d[3][j] = (move[0] * rb[j][0] + move[1] * rb[j][1] + move[2] * rb[j][2]) / b.s[j];
    }
    for (Bone& bone : bones)
        for (int i = 0; i < 4; ++i) {
            float* m = bone.m[i];
            const float x = m[0], y = m[1], z = m[2], w = i == 3;
            for (int j = 0; j < 3; ++j) m[j] = x * d[0][j] + y * d[1][j] + z * d[2][j] + w * d[3][j];
        }
}

void Blend(const Picture& p, Bone* out) {
    const float *a = &p.from[0].m[0][0], *b = &p.to[0].m[0][0];
    float* o = &out[0].m[0][0];
    for (size_t i = 0, n = p.to.size() * 16; i < n; ++i) o[i] = a[i] + (b[i] - a[i]) * p.part;
}

// The game brings a new pose of a mesh.
void Update(void* object, void* cache, void* commands, void* pose, void* scene, uint32_t frame) {
    const auto it = gPictures.find(object);
    if (it != gPictures.end()) {
        Picture& p = it->second;
        Bone* bones = At<Bone*>(pose, kBones);
        const int count = At<int>(pose, kBoneCount), lod = At<int>(pose, kLod);
        if (p.waiting && bones && count > 0) {
            if (static_cast<int>(p.to.size()) != count || p.lod != lod) p.from.clear();
            p.to.assign(bones, bones + count);
            p.lod = lod;
            if (!p.from.empty()) Blend(p, bones);
        } else {
            p.to.clear();
            p.from.clear();
        }
        p.waiting = false;
    }
    gUpdate(object, cache, commands, pose, scene, frame);
}

void Step(Picture& p, const Entry& e) {
    const float x = p.world.t[0] - e.world.t[0], y = p.world.t[1] - e.world.t[1], z = p.world.t[2] - e.world.t[2];
    if (!p.to.empty() && gShown - p.stepped <= 12 && x * x + y * y + z * z < kJump * kJump) {
        // Until the new pose is here, the old one in the new place.
        p.from = p.to;
        p.fromTime = p.toTime;
        Rebase(p.from, p.world, e.world);
    } else {
        p.from.clear();
    }
    p.toTime = e.made;
    p.world = e.world;
    p.stepped = gShown;
    p.waiting = true;
}

void Show(const std::vector<Entry>& entries, uint32_t frame) {
    ++gShown;
    for (const Entry& e : entries) {
        Picture& p = gPictures[e.object];
        p.seen = gShown;
        if (e.stepped) Step(p, e);
        const double length = p.toTime - p.fromTime;
        p.part = length > 0 ? static_cast<float>(std::max(0., std::min(1., (e.show - p.fromTime) / length))) : 1;
        if (e.stepped && e.posed) continue;  // Update() does the rest
        void* pose = At<void*>(e.object, kPose);
        if (!pose || p.from.empty() || p.from.size() != p.to.size() || At<int>(pose, kLod) != p.lod ||
            At<int>(pose, kBoneCount) != static_cast<int>(p.to.size())) continue;
        gWait(e.object);
        Blend(p, At<Bone*>(pose, kBones));
        gUpload(e.object, nullptr, gCommands(), frame, false);
    }
    if (gShown % 64 == 0)
        for (auto it = gPictures.begin(); it != gPictures.end();) it = gShown - it->second.seen > 64 ? gPictures.erase(it) : std::next(it);
}

struct Task {  // FBaseGraphTask
    virtual ~Task() {}
    virtual void Execute(void*, int) { Show(entries, frame); delete this; }
    int thread, prerequisites = 0;
    char unused[48];
    std::vector<Entry> entries;
    uint32_t frame;
};

void Send(std::vector<Entry>& entries) {
    if (entries.empty()) return;
    Task* task = new Task;
    task->thread = *gRenderThread;
    task->entries.swap(entries);
    task->frame = *gFrameNumber + 1;
    void* graph = gGraph();
    (*reinterpret_cast<void (***)(void*, void*, int, int)>(graph))[0](graph, task, task->thread, 255);
}

// ---- Main thread: whose turn it is ----

struct State {
    void* cls;
    bool creature, slow, run;
    uint8_t phase;
    uint32_t seen, check, last, count, merged;
    float waited, dt;
    double made;
};

using ComponentFn = void (*)(void*, float, int, int, const void*);
using ActorFn = void (*)(void*, float, int, void*);
ComponentFn gComponent;
ActorFn gActor;
void (*gStartFrame)(void*, void*, float, int, const void*);
void (*gGroup)(void*, int, bool);
void* (*gWorld)(void*);
void* (*gLocalPlayer)(void*, int);
bool (*gHasRider)(void*);
bool (*gIsDead)(void*);
bool (*gSimulating)(void*);
uint64_t* gFrameCounter;
UObject *gDino, *gSkinned, *gPrimitive;
int gRoot, gChildren, gParent;

pthread_t gThread;
uint32_t gTicks;
float gTime, gAverage = kStep;
double gClock, gLag;
int gRate = 1;  // a creature is computed once in this many frames
uint8_t gPhase;
std::unordered_map<void*, State> gStates;
std::vector<std::pair<void*, State*>> gTouched;
std::vector<Entry> gEntries;

enum Kind { kNothing, kThing, kSkin };
std::unordered_map<void*, Kind> gKinds;

Kind KindOf(void* c) {
    const auto found = gKinds.emplace(At<void*>(c, kClass), kNothing);
    if (found.second) {
        UObject* o = static_cast<UObject*>(c);
        found.first->second = api->is_a(o, gSkinned) ? kSkin : api->is_a(o, gPrimitive) ? kThing : kNothing;
    }
    return found.first->second;
}

template <class F>
void Children(void* c, F f) {
    void** list = At<void**>(c, gChildren);
    for (int i = 0, n = At<int>(c, gChildren + 8); i < n; ++i)
        if (list[i]) f(list[i]);
}

// Only skins of its own hang on the mesh: anything else would not follow the poses in between.
bool Alone(void* c, void* owner, int depth = 0) {
    bool alone = depth < 4;
    Children(c, [&](void* child) {
        const Kind kind = KindOf(child);
        if (kind != kNothing && At<void*>(child, kProxy) && (kind == kThing || At<void*>(child, kOwner) != owner)) alone = false;
        if (alone && !Alone(child, owner, depth + 1)) alone = false;
    });
    return alone;
}

bool Slow(void* dino) {
    void* world = gWorld(dino);
    void* mesh = At<void*>(dino, kActorMesh);
    void* root = At<void*>(dino, gRoot);
    void* game = world ? At<void*>(world, kGameInstance) : nullptr;
    void* player = game ? gLocalPlayer(game, 0) : nullptr;
    if (!mesh || !root || !player || At<void*>(root, gParent)) return false;
    const Vec eye = At<Vec>(player, kViewLocation), o = At<Vec>(mesh, kOrigin);
    const float x = o.x - eye.x, y = o.y - eye.y, z = o.z - eye.z, near = kNear + At<float>(mesh, kRadius);
    if (x * x + y * y + z * z < near * near) return false;
    return !gHasRider(dino) && !gIsDead(dino) && !gSimulating(mesh) && Alone(mesh, dino);
}

// The state of a creature in this frame, null for everything else.
State* Get(void* actor) {
    void* cls = At<void*>(actor, kClass);
    State& s = gStates[actor];
    if (s.cls != cls) {
        s = {};
        s.cls = cls;
        s.creature = api->is_a(static_cast<UObject*>(actor), gDino) != 0;
        s.phase = gPhase++;
    }
    if (s.seen == gTicks) return s.creature ? &s : nullptr;
    const bool resumed = gTicks - s.seen > 1;
    s.seen = gTicks;
    if (!s.creature) return nullptr;
    if (resumed) {
        s.waited = 0;
        s.last = gTicks - 1;
    }
    if (resumed || gTicks >= s.check) {
        s.slow = Slow(actor);
        s.check = gTicks + kCheck;
    }
    s.waited += gTime;
    s.run = !s.slow || gRate == 1 || (gTicks + s.phase) % gRate == 0 || s.waited > 1.6f * kStep;
    if (s.run) {
        s.merged = std::min(8u, gTicks - s.last);
        s.last = gTicks;
        s.dt = s.waited;
        s.waited = 0;
        s.made = gClock;
        ++s.count;
    }
    gTouched.push_back({actor, &s});
    return &s;
}

// The frame the creature is in: the game divides its work by the number and asks for the length.
struct Frame {
    void* world;
    int number;
    float time;
    Frame(void* w, const State& s) : world(s.slow && gRate > 1 ? w : nullptr) {
        if (!world) return;
        number = At<int>(world, kFrame);
        time = At<float>(world, kDelta);
        At<int>(world, kFrame) = static_cast<int>(s.count);
        At<float>(world, kDelta) = s.dt;
        gMergedFrames = static_cast<int>(s.merged);
    }
    ~Frame() {
        if (!world) return;
        At<int>(world, kFrame) = number;
        At<float>(world, kDelta) = time;
        gMergedFrames = 1;
    }
};

// Things with a time of their own (another dt) are left to the game.
bool Mine(float dt) {
    return gOn.load(std::memory_order_relaxed) && dt == gTime && pthread_equal(pthread_self(), gThread);
}

void ComponentTick(void* f, float dt, int type, int thread, const void* event) {
    if (Mine(dt)) {
        void* c = At<void*>(f, kTarget);
        void* owner = c ? At<void*>(c, kOwner) : nullptr;
        if (State* s = owner ? Get(owner) : nullptr) {
            if (!s->run) return;
            Frame frame(gWorld(owner), *s);
            return gComponent(f, s->dt, type, thread, event);
        }
    }
    gComponent(f, dt, type, thread, event);
}

void ActorTick(void* actor, float dt, int type, void* f) {
    if (Mine(dt)) {
        if (State* s = Get(actor)) {
            if (!s->run) return;
            Frame frame(gWorld(actor), *s);
            return gActor(actor, s->dt, type, f);
        }
    }
    gActor(actor, dt, type, f);
}

void Add(void* c, void* owner, const State& s) {
    void* object = At<void*>(c, kMeshObject);
    if (object && At<void*>(c, kProxy))
        gEntries.push_back({object, At<Transform>(c, kToWorld), gClock - gLag, s.made, s.run, (At<uint32_t>(c, kDirty) & kPoseDirty) != 0});
    Children(c, [&](void* child) {
        if (KindOf(child) == kSkin && At<void*>(child, kOwner) == owner) Add(child, owner, s);
    });
}

void RunGroup(void* manager, int group, bool block) {
    gGroup(manager, group, block);
    if (group != kLastGroup || gTouched.empty()) return;
    if (gRate > 1)
        for (const auto& t : gTouched) {
            void* mesh = At<void*>(t.first, kActorMesh);
            void* world = gWorld(t.first);
            if (t.second->slow && mesh && world && At<double>(mesh, kLastRender) > At<double>(world, kWorldTime) - 0.2)
                Add(mesh, t.first, *t.second);
        }
    gTouched.clear();
    Send(gEntries);
}

void StartFrame(void* manager, void* world, float dt, int type, const void* levels) {
    gThread = pthread_self();
    gTime = dt;
    static uint64_t last;  // there are two of these in a frame, one for each set of levels
    if (*gFrameCounter != last) {
        last = *gFrameCounter;
        ++gTicks;
        gClock += dt;
        gTouched.clear();
        if (dt > 0 && dt < 0.2f) gAverage += (dt - gAverage) * 0.05f;
        const float rate = kStep / std::max(gAverage, 0.001f);  // 2 at 60 frames a second
        if (!*gThreaded) gRate = 1;
        else if (rate > gRate + 0.85f) ++gRate;
        else if (gRate > 1 && rate < gRate - 0.25f) --gRate;
        gLag += ((gRate - 1) * gAverage - gLag) * 0.05;
        if (gTicks % 1024 == 0)
            for (auto it = gStates.begin(); it != gStates.end();) it = gTicks - it->second.seen > 600 ? gStates.erase(it) : std::next(it);
    }
    gStartFrame(manager, world, dt, type, levels);
}

bool Install() {
    UObject* scene = api->find_object("/Script/Engine.SceneComponent");
    UObject* actor = api->find_object("/Script/Engine.Actor");
    gDino = api->find_object("/Script/ShooterGame.PrimalDinoCharacter");
    gSkinned = api->find_object("/Script/Engine.SkinnedMeshComponent");
    gPrimitive = api->find_object("/Script/Engine.PrimitiveComponent");
    if (!scene || !actor || !gDino || !gSkinned || !gPrimitive) return false;
    gRoot = api->property_offset(actor, "RootComponent");
    gChildren = api->property_offset(scene, "AttachChildren");
    gParent = api->property_offset(scene, "AttachParent");
    if (gRoot < 0 || gChildren < 0 || gParent < 0) return false;
    return Find("_ZNK6AActor8GetWorldEv", gWorld) &&
           Find("_ZNK13UGameInstance21GetLocalPlayerByIndexEi", gLocalPlayer) &&
           Find("_ZN20APrimalDinoCharacter8HasRiderEv", gHasRider) &&
           Find("_ZNK16APrimalCharacter6IsDeadEv", gIsDead) &&
           Find("_ZNK22USkeletalMeshComponent22IsAnySimulatingPhysicsEv", gSimulating) &&
           Find("_ZN26FSkeletalMeshObjectGPUSkin25ProcessUpdatedDynamicDataEP13FGPUSkinCacheR24FRHICommandListImmediatejb", gUpload) &&
           Find("_ZN26FSkeletalMeshObjectGPUSkin35WaitForRHIThreadFenceForDynamicDataEv", gWait) &&
           Find("_Z40GetImmediateCommandList_ForRenderCommandv", gCommands) &&
           Find("_ZN19FTaskGraphInterface3GetEv", gGraph) &&
           Find("_ZN13ENamedThreads12RenderThreadE", gRenderThread) &&
           Find("GIsThreadedRendering", gThreaded) &&
           Find("GFrameNumber", gFrameNumber) &&
           Find("GFrameCounter", gFrameCounter) &&
           Hook("_ZN16FTickTaskManager10StartFrameEP6UWorldf10ELevelTickRK6TArrayIP6ULevel17FDefaultAllocatorE", StartFrame, gStartFrame) &&
           Hook("_ZN16FTickTaskManager12RunTickGroupE13ETickingGroupb", RunGroup, gGroup) &&
           Hook("_ZN26FSkeletalMeshObjectGPUSkin30UpdateDynamicData_RenderThreadEP13FGPUSkinCacheR24FRHICommandListImmediateP33FDynamicSkelMeshObjectDataGPUSkinP15FSceneInterfacej", Update, gUpdate) &&
           Hook("_ZN27FActorComponentTickFunction11ExecuteTickEf10ELevelTickN13ENamedThreads4TypeERK12TRefCountPtrI11FGraphEventE", ComponentTick, gComponent) &&
           Hook("_ZN6AActor9TickActorEf10ELevelTickR18FActorTickFunction", ActorTick, gActor);
}

void Changed(bool on) { gOn = on; }

}  // namespace

Tweak gCreatureRate{"creature_rate", Install, false, Changed};
