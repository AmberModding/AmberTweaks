// The pose of a creature is computed on the other cores, but the box around that pose is measured
// afterwards on the main thread. Here the core that made the pose measures the box as well, with the
// function of the game, and the main thread takes the result if the creature is still where it was.
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <pthread.h>

#include "tweak.h"

namespace {

template <class T>
T& At(void* p, size_t offset) { return *reinterpret_cast<T*>(static_cast<char*>(p) + offset); }

// USkinnedMeshComponent
constexpr size_t kTransform = 640, kPoses = 2432, kPhysicsAsset = 2568;
constexpr size_t kUsed = 3008;  // the part of a component that the measuring looks at
constexpr size_t kPoseSize = 16, kTransformSize = 40;
constexpr size_t kMeshPhysicsAsset = 272;  // USkeletalMesh

struct Box { float corners[6]; uint8_t valid; };
using MeasureFn = Box (*)(void*, void*, const void*);
using PoseFn = void (*)(void*, void*, void*, void*, void*, void*, void*);

MeasureFn gMeasure;
PoseFn gPose;
bool (*gBlendsPhysics)(void*);

std::atomic<bool> gOn{false};
std::atomic<pthread_t> gThread;  // the main thread

struct Slot {
    std::mutex lock;
    void* component = nullptr;  // null = nothing to take
    void* asset;
    char transform[kTransformSize];
    Box box;
};
Slot gSlots[1024];

Slot& Find(void* component) {
    const auto p = reinterpret_cast<uintptr_t>(component);
    return gSlots[((p >> 4) ^ (p >> 14)) % 1024];
}

bool MainThread() { return pthread_equal(pthread_self(), gThread.load(std::memory_order_relaxed)); }

void Pose(void* c, void* mesh, void* anim, void* pose, void* local, void* root, void* curves) {
    gPose(c, mesh, anim, pose, local, root, curves);
    if (!gOn.load(std::memory_order_relaxed) || MainThread()) return;
    void* asset = At<void*>(c, kPhysicsAsset);
    if (!asset && mesh) asset = At<void*>(mesh, kMeshPhysicsAsset);
    if (!asset) return;
    // The component still has the pose of the last frame: measure a copy that has the new one.
    alignas(16) char copy[kUsed];
    std::memcpy(copy, c, kUsed);
    std::memcpy(copy + kPoses, pose, kPoseSize);
    std::memcpy(copy + kPoses + kPoseSize, pose, kPoseSize);
    const Box box = gMeasure(asset, copy, copy + kTransform);
    Slot& s = Find(c);
    std::lock_guard<std::mutex> guard(s.lock);
    s.component = c;
    s.asset = asset;
    std::memcpy(s.transform, copy + kTransform, kTransformSize);
    s.box = box;
}

Box Measure(void* asset, void* c, const void* transform) {
    if (c && gOn.load(std::memory_order_relaxed) && MainThread()) {
        Slot& s = Find(c);
        std::lock_guard<std::mutex> guard(s.lock);
        if (s.component == c) {
            s.component = nullptr;  // good for one pose
            if (s.asset == asset && !std::memcmp(s.transform, transform, kTransformSize) && !gBlendsPhysics(c)) return s.box;
        }
    }
    return gMeasure(asset, c, transform);
}

void EveryFrame(void*) { gThread = pthread_self(); }

template <class F>
bool Hook(const char* name, F replacement, F& original) {
    void* target = Symbol<void*>(name);
    original = target ? reinterpret_cast<F>(api->inline_hook(target, reinterpret_cast<void*>(replacement))) : nullptr;
    return original != nullptr;
}

bool Install() {
    gBlendsPhysics = Symbol<bool (*)(void*)>("_ZNK22USkeletalMeshComponent23ShouldBlendPhysicsBonesEv");
    if (!gBlendsPhysics) return false;
    gThread = pthread_self();
    api->on_tick(EveryFrame, nullptr);
    return Hook("_ZNK13UPhysicsAsset8CalcAABBEPK21USkinnedMeshComponentRK10FTransform", Measure, gMeasure) &&
           Hook("_ZNK22USkeletalMeshComponent26PerformAnimationEvaluationEPK13USkeletalMeshP13UAnimInstanceR6TArrayI10FTransform17FDefaultAllocatorES9_R7FVectorR17FBlendedHeapCurve", Pose, gPose);
}

void Changed(bool on) {
    if (on)  // boxes from before it was turned off are old
        for (Slot& s : gSlots) {
            std::lock_guard<std::mutex> guard(s.lock);
            s.component = nullptr;
        }
    gOn = on;
}

}  // namespace

Tweak gCreatureBounds{"creature_bounds", Install, false, Changed};
