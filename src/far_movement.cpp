// The game moves a creature in the distance once in at most five frames and slides its picture along
// in between. Five frames are 170 ms at 30 frames a second but only 40 ms at 120, so the faster the
// game runs, the more often the same path is computed. Here that wait is a time, not frames.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <pthread.h>
#include <unordered_map>

#include "tweak.h"

namespace {

struct Vec { float x, y, z; };

template <class T>
T& At(void* p, size_t offset) { return *reinterpret_cast<T*>(static_cast<char*>(p) + offset); }

// UCharacterMovementComponent, USceneComponent, ACharacter
constexpr size_t kWorld = 480, kUpdated = 488, kCharacter = 640, kMode = 692, kPhase = 2332;
constexpr size_t kLocation = 656, kMesh = 1592, kFlags = 2650;
// UWorld, ULocalPlayer
constexpr size_t kGameInstance = 424, kFrame = 464, kViewLocation = 120;

constexpr float kFar = 5000;                       // from here on the game waits as long as it can
constexpr int kLongest = 5;                        // frames, the game's own limit
constexpr float kSeen = 0.167f, kUnseen = 0.25f;   // seconds
constexpr uint8_t kRendered = 0x20, kFalling = 3;

using MoveFn = void (*)(void*, float);
MoveFn gShooter, gMove;
void* (*gLocalPlayer)(void*, int);

std::atomic<bool> gOn{false};
pthread_t gThread;  // the main thread
uint32_t gTicks;

struct State { void* owner; float waited; int frames; uint32_t seen; };
std::unordered_map<void*, State> gStates;

// The call of the game that is being made: how many frames it moves the creature for.
struct Call { void* movement; float dt, whole; int frames, realFrame; bool replace; };
Call gCall;

void PerformMovement(void* m, float dt) {
    if (gCall.movement == m && pthread_equal(pthread_self(), gThread)) {
        gCall.movement = nullptr;
        gCall.frames = gCall.dt > 0 ? static_cast<int>(dt / gCall.dt + 0.5f) : 0;
        if (gCall.replace) {
            At<int>(At<void*>(m, kWorld), kFrame) = gCall.realFrame;
            dt = gCall.whole;
        }
    }
    gMove(m, dt);
}

// How long the creature may wait, 0 = as the game wants.
float Wait(void* m, void* world) {
    void* updated = At<void*>(m, kUpdated);
    void* character = At<void*>(m, kCharacter);
    void* mesh = character ? At<void*>(character, kMesh) : nullptr;
    void* game = At<void*>(world, kGameInstance);
    void* player = game ? gLocalPlayer(game, 0) : nullptr;
    if (!updated || !mesh || !player || At<uint8_t>(m, kMode) == kFalling) return 0;
    const Vec eye = At<Vec>(player, kViewLocation), at = At<Vec>(updated, kLocation);
    const float x = at.x - eye.x, y = at.y - eye.y, z = at.z - eye.z;
    if (x * x + y * y + z * z < kFar * kFar) return 0;
    return At<uint8_t>(mesh, kFlags) & kRendered ? kSeen : kUnseen;
}

void ShooterMovement(void* m, float dt) {
    void* world = At<void*>(m, kWorld);
    const int merged = gMergedFrames;
    const bool on = gOn.load(std::memory_order_relaxed);
    if ((!on && merged < 2) || !world || !pthread_equal(pthread_self(), gThread)) return gShooter(m, dt);
    State& s = gStates[m];
    void* owner = At<void*>(m, kCharacter);
    if (s.owner != owner || gTicks - s.seen > 8) s = {owner, 0, 0, 0};
    s.seen = gTicks;
    int& frame = At<int>(world, kFrame);
    const int real = frame, phase = At<uint8_t>(m, kPhase);
    // The time the game itself would wait, with the frames as they are on screen.
    const float usual = s.frames * dt / merged;
    const float wait = std::max(usual, on && s.frames == kLongest ? Wait(m, world) : 0);
    if (merged < 2 ? wait <= usual : s.frames < 2) {
        s.waited = 0;
        gCall = {m, dt, 0, 0, real, false};
        gShooter(m, dt);
        if (!gCall.movement) s.frames = gCall.frames;
        gCall.movement = nullptr;
        return;
    }
    s.waited += dt;
    // The game picks the frame by its number: 60 is a turn for every wait it knows, 61 for none.
    const bool turn = s.waited + (merged > 1 ? dt / 2 : 0) >= wait;
    frame = 120 - phase % 60 - phase / 60 * 60 + 240 + (turn ? 0 : 1);
    if (turn) {
        gCall = {m, s.waited / s.frames, s.waited, 0, real, true};
        s.waited = 0;
        gShooter(m, gCall.dt);
        if (!gCall.movement) s.frames = gCall.frames;
        gCall.movement = nullptr;
    } else {
        gShooter(m, dt);
    }
    frame = real;
}

void EveryFrame(void*) {
    gThread = pthread_self();
    if (++gTicks % 1024 == 0)
        for (auto it = gStates.begin(); it != gStates.end();) it = gTicks - it->second.seen > 600 ? gStates.erase(it) : std::next(it);
}

template <class F>
bool Hook(const char* name, F replacement, F& original) {
    void* target = Symbol<void*>(name);
    original = target ? reinterpret_cast<F>(api->inline_hook(target, reinterpret_cast<void*>(replacement))) : nullptr;
    return original != nullptr;
}

bool Install() {
    gLocalPlayer = Symbol<void* (*)(void*, int)>("_ZNK13UGameInstance21GetLocalPlayerByIndexEi");
    if (!gLocalPlayer) return false;
    gThread = pthread_self();
    api->on_tick(EveryFrame, nullptr);
    return Hook("_ZN27UCharacterMovementComponent15PerformMovementEf", PerformMovement, gMove) &&
           Hook("_ZN25UShooterCharacterMovement15PerformMovementEf", ShooterMovement, gShooter);
}

void Changed(bool on) { gOn = on; }

}  // namespace

Tweak gFarMovement{"far_movement", Install, false, Changed};
