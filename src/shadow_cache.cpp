// The game draws the shadow map of every sun cascade again each frame. Here the far cascades keep
// theirs for a moment: the drawn part of the shadow atlas stays, together with the projection it was
// drawn with. The near cascade is drawn every frame, and a far one as soon as the view leaves the
// area its map was drawn for.
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <vector>

#include "tweak.h"

namespace {

struct Vec { float x, y, z; };
template <class T>
struct Array { T* data; int num, max; };

template <class T>
T& At(void* p, size_t offset) { return *reinterpret_cast<T*>(static_cast<char*>(p) + offset); }

// FSceneRenderer; its atlases: 40 bytes, the depth target at 16, the shadows at 24
constexpr size_t kViews = 200, kViewCount = 208, kAtlases = 416, kAtlasSize = 40;
// FSceneView
constexpr size_t kViewState = 8, kProjection = 192, kInvViewProjection = 960, kPreViewTranslation = 1044;
// FProjectedShadowInfo
constexpr size_t kDepthView = 16, kProjectionStart = 68, kProjectionEnd = 352, kReceiverMatrix = 144, kRadius = 944;
constexpr size_t kSplitNear = 960, kSplitFar = 964, kPlanes = 992, kPlaneData = 1088, kPlaneCount = 1104;
constexpr size_t kPermuted = 1120, kPermutedData = 1248, kPermutedCount = 1264;
constexpr size_t kCascade = 1316, kX = 1328, kY = 1332, kSizeX = 1336, kSizeY = 1340, kMeshes = 1672;
constexpr size_t kLocalToWorld = 112;  // FPrimitiveSceneProxy

constexpr float kMargin = 0.08f;       // the area drawn for later frames is larger by this part of its radius
constexpr double kStillTime = 0.07;    // seconds a map is kept: only trees, rocks and ground in it
constexpr double kMovingTime = 0.035;  // something in it moves: by less than a texel of these maps
constexpr int kMaxCascades = 8;

struct Mesh { void* proxy; Vec place; };

struct Cascade {
    bool valid, moving;
    void *light, *state, *target;
    int count, rect[4];
    double time;
    float projection[(kProjectionEnd - kProjectionStart) / 4];
    int planeCount;
    float planes[32][4];
    std::vector<Mesh> meshes;
};

using AddFn = void (*)(void*, Array<void*>*, Array<void*>*, void*, void*);
using AllocateFn = void (*)(void*, void*, const Array<void*>*);
using RenderFn = void (*)(void*, void*);

AddFn gAdd;
AllocateFn gAllocate;
RenderFn gRender;
void (*gSetTarget)(void*, void*, void*, int, int, bool);
void (*gSetState)(void*, void*, int, void*);
void (*gClear)(void*, bool, int, const void*, bool, float, bool, unsigned);
void (*gRenderDepth)(void*, void*, void*, void*, void (*)(void*, void*, bool), void*, int);
void* (*gTargets)(void*);
void* const* (*gColorSurface)(void*, void*, int, int);
void (*gAddRef)(void*);
void (*gRelease)(void*);
bool* gDepthOnly;
void* gSkeletal;
void* gStill[4];

std::atomic<bool> gOn{false};
// Rendering thread only.
Cascade gCascades[kMaxCascades];
void* gPlanned[kMaxCascades];  // the shadow drawn or kept in this frame
bool gKept[kMaxCascades];
void* gRenderer;
void* gHeld;

std::atomic<float> gSun[4];
std::atomic<double> gSunTime{-1000};

double Now() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

void Forget() {
    std::memset(gPlanned, 0, sizeof gPlanned);
    std::memset(gKept, 0, sizeof gKept);
}

// The part of the view that a cascade is for.
void Corners(void* view, float nearDistance, float farDistance, Vec (&out)[8]) {
    const float* p = &At<float>(view, kProjection);
    const float* m = &At<float>(view, kInvViewProjection);
    const Vec t = At<Vec>(view, kPreViewTranslation);
    for (int i = 0; i < 8; ++i) {
        const float d = i & 4 ? farDistance : nearDistance;
        const float c[4] = {i & 1 ? d : -d, i & 2 ? d : -d, p[10] * d + p[14], d};
        float r[4];
        for (int k = 0; k < 4; ++k) r[k] = c[0] * m[k] + c[1] * m[4 + k] + c[2] * m[8 + k] + c[3] * m[12 + k];
        out[i] = {r[0] / r[3] - t.x, r[1] / r[3] - t.y, r[2] / r[3] - t.z};
    }
}

bool Covers(const Cascade& c, const Vec (&corners)[8]) {
    const float* t = c.projection;
    const float* m = c.projection + (kReceiverMatrix - kProjectionStart) / 4;
    for (const Vec& v : corners) {
        for (int i = 0; i < c.planeCount; ++i)
            if (v.x * c.planes[i][0] + v.y * c.planes[i][1] + v.z * c.planes[i][2] > c.planes[i][3]) return false;
        const float x = v.x + t[0], y = v.y + t[1], z = v.z + t[2];
        const float sx = x * m[0] + y * m[4] + z * m[8] + m[12], sy = x * m[1] + y * m[5] + z * m[9] + m[13];
        const float sz = x * m[2] + y * m[6] + z * m[10] + m[14];
        if (!(std::fabs(sx) <= 1 && std::fabs(sy) <= 1 && sz >= 0 && sz <= 1)) return false;
    }
    return true;
}

// Casters are chosen for the area inside these planes.
bool Widen(void* shadow, Cascade& c) {
    const int count = At<int>(shadow, kPlaneCount), groups = At<int>(shadow, kPermutedCount);
    if (count < 4 || count > 32 || groups < count || groups % 4) return false;
    const float margin = At<float>(shadow, kRadius) * kMargin;
    float* planes = At<float*>(shadow, kPlaneData);
    if (!planes) planes = &At<float>(shadow, kPlanes);
    float* permuted = At<float*>(shadow, kPermutedData);
    if (!permuted) permuted = &At<float>(shadow, kPermuted);
    for (int i = 0; i < count; ++i) planes[i * 4 + 3] += margin;
    for (int i = 0; i < groups; i += 4)
        for (int k = 0; k < 4; ++k) permuted[(i + 3) * 4 + k] += margin;
    std::memcpy(c.planes, planes, count * 16);
    c.planeCount = count;
    return true;
}

void StoreSun(void* shadow) {
    const float* m = &At<float>(shadow, kReceiverMatrix);
    const float length = std::sqrt(m[2] * m[2] + m[6] * m[6] + m[10] * m[10]);
    if (!(length > 0)) return;
    gSun[0] = m[2] / length;
    gSun[1] = m[6] / length;
    gSun[2] = m[10] / length;
    gSun[3] = At<float>(shadow, kSplitFar);
    gSunTime = Now();
}

void AddShadows(void* renderer, Array<void*>* all, Array<void*>* culled, void* visibleLight, void* light) {
    const int first = culled->num;
    gAdd(renderer, all, culled, visibleLight, light);
    const int count = culled->num - first;
    if (count > 0) StoreSun(culled->data[culled->num - 1]);
    Forget();
    if (!gOn.load(std::memory_order_relaxed)) {
        for (Cascade& c : gCascades) c.valid = false;
        return;
    }
    if (count < 2 || count > kMaxCascades || At<int>(renderer, kViewCount) != 1) return;
    void* view = At<void*>(renderer, kViews);
    void* state = At<void*>(view, kViewState);
    if (!state) return;
    gRenderer = renderer;
    const double now = Now();
    int kept = 0;
    for (int i = 0; i < count; ++i) {
        void* shadow = culled->data[first + i];
        culled->data[first + i - kept] = shadow;
        Cascade& c = gCascades[i];
        if (i == 0 || At<int>(shadow, kCascade) != i) continue;
        gPlanned[i] = shadow;
        Vec corners[8];
        Corners(view, At<float>(shadow, kSplitNear), At<float>(shadow, kSplitFar), corners);
        gKept[i] = c.valid && c.light == light && c.state == state && c.count == count && c.rect[2] == At<int>(shadow, kSizeX) &&
                   c.rect[3] == At<int>(shadow, kSizeY) && now - c.time < (c.moving ? kMovingTime : kStillTime) && Covers(c, corners);
        if (gKept[i]) {
            std::memcpy(&At<char>(shadow, kProjectionStart), c.projection, sizeof c.projection);
            ++kept;  // nothing is drawn into it, so no casters are looked for
            continue;
        }
        c.valid = false;
        c.light = light;
        c.state = state;
        c.count = count;
        c.time = now;
        if (!Widen(shadow, c)) gPlanned[i] = nullptr;
    }
    culled->num -= kept;
}

// The atlas is held between the frames, or something else could be drawn into it.
void AllocateTargets(void* renderer, void* list, const Array<void*>* shadows) {
    void* held = gHeld;
    gHeld = nullptr;
    if (held) gRelease(held);
    gAllocate(renderer, list, shadows);
    if (held && gOn.load(std::memory_order_relaxed)) {
        gAddRef(held);
        gHeld = held;
    }
}

int Planned(void* shadow) {
    for (int i = 1; i < kMaxCascades; ++i)
        if (gPlanned[i] == shadow) return i;
    return 0;
}

bool Moves(void* shadow, std::vector<Mesh>& before) {
    const auto& meshes = At<Array<char>>(shadow, kMeshes);
    std::vector<Mesh> now;
    bool moves = false;
    for (int i = 0; i < meshes.num; ++i) {
        void* proxy = At<void*>(meshes.data, i * 24 + 8);
        if (!proxy) return true;
        void* type = At<void*>(proxy, 0);
        if (type == gStill[0] || type == gStill[1] || type == gStill[2] || type == gStill[3]) continue;
        if (type == gSkeletal) {
            moves = true;
            continue;
        }
        const Vec place = At<Vec>(proxy, kLocalToWorld + 48);
        bool same = false;
        for (const Mesh& m : before) same |= m.proxy == proxy && std::memcmp(&m.place, &place, sizeof place) == 0;
        moves |= !same;
        now.push_back({proxy, place});
    }
    before.swap(now);
    return moves;
}

void Transition(void* list, void* texture, int access) {
    void* context = At<void*>(list, 32);
    reinterpret_cast<void (*)(void*, int, void**, int)>(At<void**>(context, 0)[24])(context, access, &texture, 1);
}

void NoPass(void*, void*, bool) {}

void DrawAtlas(void* renderer, void* list, void* target, const Array<void*>& shadows, bool keep) {
    void* depth = At<void*>(target, 8);
    void* color = nullptr;
    if (!*gDepthOnly) {
        const int* size = reinterpret_cast<int* (*)(void*)>(At<void**>(target, 0)[3])(target);
        color = *gColorSurface(gTargets(list), list, size[5], size[6]);
        Transition(list, color, 1);
    }
    Transition(list, depth, 1);
    gSetTarget(list, color, depth, keep ? 0 : 5, 0x22, false);
    for (int i = 0; i < shadows.num; ++i) {
        void* shadow = shadows.data[i];
        const int cascade = Planned(shadow);
        if (cascade && gKept[cascade]) continue;
        if (keep) {
            alignas(16) uint8_t drawState[64] = {};
            gSetState(shadow, list, 0, drawState);
            gClear(list, false, 0, nullptr, true, 1, false, 0);
        }
        gRenderDepth(shadow, list, renderer, At<void*>(shadow, kDepthView), NoPass, nullptr, 0);
    }
    Transition(list, depth, 0);
}

void RenderAtlases(void* renderer, void* list) {
    const auto& atlases = At<Array<char>>(renderer, kAtlases);
    const bool planned = renderer == gRenderer;
    bool kept = false;
    for (bool k : gKept) kept |= k;
    if (!planned || !kept) {
        gRender(renderer, list);
    } else {
        for (int a = 0; a < atlases.num; ++a) {
            void* target = At<void*>(atlases.data, a * kAtlasSize + 16);
            const auto& shadows = At<Array<void*>>(atlases.data, a * kAtlasSize + 24);
            bool keep = false;
            for (int i = 0; i < shadows.num; ++i) {
                const int cascade = Planned(shadows.data[i]);
                if (!cascade || !gKept[cascade]) continue;
                const Cascade& c = gCascades[cascade];
                if (c.target == target && c.rect[0] == At<int>(shadows.data[i], kX) && c.rect[1] == At<int>(shadows.data[i], kY)) keep = true;
                else gCascades[cascade].valid = false;
            }
            DrawAtlas(renderer, list, target, shadows, keep);
        }
    }
    if (planned) {
        for (int a = 0; a < atlases.num; ++a) {
            void* target = At<void*>(atlases.data, a * kAtlasSize + 16);
            const auto& shadows = At<Array<void*>>(atlases.data, a * kAtlasSize + 24);
            for (int i = 0; i < shadows.num; ++i) {
                void* shadow = shadows.data[i];
                const int cascade = Planned(shadow);
                if (!cascade || gKept[cascade]) continue;
                Cascade& c = gCascades[cascade];
                std::memcpy(c.projection, &At<char>(shadow, kProjectionStart), sizeof c.projection);
                std::memcpy(c.rect, &At<int>(shadow, kX), sizeof c.rect);
                c.moving = Moves(shadow, c.meshes);
                c.target = target;
                c.valid = true;
                if (gHeld != target) {
                    if (gHeld) gRelease(gHeld);
                    gAddRef(target);
                    gHeld = target;
                }
            }
        }
    }
    gRenderer = nullptr;
    Forget();
}

bool Install() {
    gSetTarget = Symbol<decltype(gSetTarget)>("_Z15SetRenderTargetR15FRHICommandListP11FRHITextureS2_23ESimpleRenderTargetMode22FExclusiveDepthStencilb");
    gSetState = Symbol<decltype(gSetState)>("_ZN20FProjectedShadowInfo16SetStateForDepthER15FRHICommandList22EShadowDepthRenderModeR25FDrawingPolicyRenderState");
    gClear = Symbol<decltype(gClear)>("_Z16DrawClearQuadMRTR15FRHICommandListbiPK12FLinearColorbfbj");
    gRenderDepth = Symbol<decltype(gRenderDepth)>("_ZN20FProjectedShadowInfo16RenderDepthInnerER15FRHICommandListP14FSceneRendererPK9FViewInfo12TFunctionRefIFvS1_bEE22EShadowDepthRenderMode");
    gTargets = Symbol<decltype(gTargets)>("_ZN19FSceneRenderTargets3GetER24FRHICommandListImmediate");
    gColorSurface = Symbol<decltype(gColorSurface)>("_ZNK19FSceneRenderTargets34GetOptionalShadowDepthColorSurfaceER15FRHICommandListii");
    gAddRef = Symbol<decltype(gAddRef)>("_ZNK19FPooledRenderTarget6AddRefEv");
    gRelease = Symbol<decltype(gRelease)>("_ZN19FPooledRenderTarget7ReleaseEv");
    gDepthOnly = Symbol<bool*>("GSupportsDepthRenderTargetWithoutColorRenderTarget");
    const char* const types[] = {"_ZTV23FSkeletalMeshSceneProxy", "_ZTV33FHierarchicalStaticMeshSceneProxy", "_ZTV30FInstancedStaticMeshSceneProxy", "_ZTV29FLandscapeComponentSceneProxy", "_ZTV35FLandscapeComponentSceneProxyMobile"};
    for (int i = 0; i < 5; ++i) {
        char* table = Symbol<char*>(types[i]);
        if (!table) return false;
        (i ? gStill[i - 1] : gSkeletal) = table + 16;
    }
    void* add = Symbol<void*>("_ZN14FSceneRenderer40AddViewDependentWholeSceneShadowsForViewER6TArrayIP20FProjectedShadowInfo23SceneRenderingAllocatorES5_R17FVisibleLightInfoR15FLightSceneInfo");
    void* allocate = Symbol<void*>("_ZN14FSceneRenderer23AllocateCSMDepthTargetsER24FRHICommandListImmediateRK6TArrayIP20FProjectedShadowInfo23SceneRenderingAllocatorE");
    void* render = Symbol<void*>("_ZN14FSceneRenderer27RenderShadowDepthMapAtlasesER24FRHICommandListImmediate");
    if (!gSetTarget || !gSetState || !gClear || !gRenderDepth || !gTargets || !gColorSurface || !gAddRef || !gRelease || !gDepthOnly || !add || !allocate || !render) return false;
    gRender = reinterpret_cast<RenderFn>(api->inline_hook(render, reinterpret_cast<void*>(RenderAtlases)));
    gAllocate = reinterpret_cast<AllocateFn>(api->inline_hook(allocate, reinterpret_cast<void*>(AllocateTargets)));
    if (!gRender || !gAllocate) return false;
    gAdd = reinterpret_cast<AddFn>(api->inline_hook(add, reinterpret_cast<void*>(AddShadows)));
    return gAdd != nullptr;
}

void Changed(bool on) { gOn = on; }

}  // namespace

bool SunShadows(float (&direction)[3], float& distance) {
    if (Now() - gSunTime > 1) return false;
    for (int i = 0; i < 3; ++i) direction[i] = gSun[i];
    distance = gSun[3];
    return true;
}

Tweak gShadowCache{"shadow_cache", Install, false, Changed};
