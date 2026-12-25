// The game draws everything inside the view angle, also what stands behind a hill or a cliff. Here
// another thread draws the ground and the large solid rocks into a small depth picture, and what is
// completely behind them is left out of the next frame. Only drawing is skipped: shadows stay, and
// the game still counts these objects as seen.
#include <arm_neon.h>
#include <pthread.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "tweak.h"

namespace {

struct Vec { float x, y, z; };
struct Matrix { float m[4][4]; };

template <class T>
T& At(const void* p, size_t offset) { return *reinterpret_cast<T*>(const_cast<char*>(static_cast<const char*>(p)) + offset); }

// FSceneRenderer, FScene, FPrimitiveSceneInfo
constexpr size_t kScene = 8, kViews = 200, kViewCount = 208, kPrimitives = 2768, kPrimitiveCount = 2776, kBounds = 2800;
constexpr size_t kProxy = 8, kSeenTimes = 24, kLastSeen = 208;
// FViewInfo, FSceneViewFamily
constexpr size_t kState = 8, kViewProjection = 448, kEye = 1056, kHiddenCount = 2256, kHiddenFree = 2300, kShowOnly = 2408;
constexpr size_t kVisible = 4832, kVisibleHeap = 4848, kFamilyTime = 112;
// FPrimitiveSceneProxy, FStaticMeshSceneProxy, FHierarchicalStaticMeshSceneProxy
constexpr size_t kLocalToWorld = 112, kStaticMesh = 408, kMaterials = 488, kGroups = 768, kFadeStart = 600, kFadeEnd = 604;
constexpr size_t kCanBeOccluded = 176, kAcceptResults = 80;
constexpr uint32_t kMaterialKinds = 0x1F0000, kOpaque = 0x10000;
// UBodySetup, PxTriangleMesh, ULandscapeHeightfieldCollisionComponent
constexpr size_t kTriangleMeshes = 848, kTriangleFlags = 92, kQuads = 2176, kQuadSize = 2180, kHeightfield = 2320, kRotation = 640, kTranslation = 656, kScale = 668;
// UHierarchicalInstancedStaticMeshComponent
constexpr size_t kSceneProxy = 1968, kPresent = 3064;

struct PrimitiveBounds { Vec origin, extent; float radius, nearSquared, far; };
struct Bounds { Vec origin, extent; float radius; };
struct Mesh { uint64_t name; void* source; std::vector<Vec> points; std::vector<uint32_t> corners; };
struct Instance { Matrix place; Vec origin; float radius; };
struct Group { void* mesh; std::vector<Instance> instances; };
struct Ground { std::vector<Vec> points; std::vector<uint32_t> corners; Vec low, high; int side; float step; Matrix toLocal; std::vector<float> heights; };

void (*gVisibility)(void*, void*);
void (*gParallelFor)(int, void*, void*, bool);
void (*gCreatePhysics)(void*);
void (*gDestroyPhysics)(void*);
void* (*gCreateGroup)(void*);
void (*gDestroyGroup)(void*);
const float* (*gScalability)();
bool (*gIsShown)(const void*, const void*);
uint32_t (*gPointCount)(const void*);
const Vec* (*gPoints)(const void*);
uint32_t (*gTriangleCount)(const void*);
const void* (*gTriangles)(const void*);
uint32_t (*gRows)(const void*);
uint32_t (*gSaveCells)(const void*, void*, uint32_t);
const void* gStaticProxy;
const void* gGroupProxy;
const void* gCreatureProxy;
UObject *gLandscape, *gGroupClass;
int gBodySetup, gComponentMesh, gInstances, gOrder, gMeshBounds;

bool gOn;
void* gRenderer;  // its objects are being tested against the view angle right now, on this thread
pthread_t gThread;
std::unordered_map<const void*, std::shared_ptr<Mesh>> gMeshes;
std::mutex gGroundLock;
std::unordered_map<const void*, std::shared_ptr<Ground>> gGround;
std::mutex gGroupLock;
std::unordered_map<const void*, std::shared_ptr<Group>> gGroups;  // large rocks placed in groups

constexpr int kWidth = 256, kHeight = 144, kTile = 8;
constexpr float kNear = 20;
// A picture costs about as much as drawing this many objects. Where it hides less, it is only tried
// now and then.
constexpr int kWorth = 40, kCreatureWorth = 5, kTryEvery = 20;
constexpr float kSmallest = 300;  // smaller stones hide nothing
constexpr float kWider = 1.15f;  // a picture shows this much more than the screen, for the next frame
constexpr float kJump = 60, kTurn = 0.04f, kNearRock = 300;
int gHidden = kWorth, gWait;
uint32_t gFrame;

// What a camera sees: 1 / distance, 0 = nothing there.
struct Picture {
    alignas(16) float depth[kHeight][kWidth];
    float farthest[kHeight / kTile][kWidth / kTile];
    Matrix view;
    Vec eye;
    uint32_t frame;
};
struct Rock { float size; std::shared_ptr<Mesh> mesh; Matrix place; Vec origin, extent; };
struct Order { Matrix view; Vec eye; uint32_t frame; std::vector<Rock> rocks; };

std::mutex gLock;
std::condition_variable gWake;
Order gOrderNow;           // for the thread
bool gOrdered, gFinished;  // an order waits; gFront is new
std::unique_ptr<Picture> gFront, gBack;

struct Corner { float x, y, d; };  // d <= 0: behind the camera

Corner Project(const Matrix& t, const Vec& p) {
    const float w = p.x * t.m[0][3] + p.y * t.m[1][3] + p.z * t.m[2][3] + t.m[3][3];
    if (w < kNear) return {0, 0, -1};
    const float d = 1 / w;
    const float x = p.x * t.m[0][0] + p.y * t.m[1][0] + p.z * t.m[2][0] + t.m[3][0];
    const float y = p.x * t.m[0][1] + p.y * t.m[1][1] + p.z * t.m[2][1] + t.m[3][1];
    return {(x * d * 0.5f + 0.5f) * kWidth, (0.5f - y * d * 0.5f) * kHeight, d};
}

Matrix Multiply(const Matrix& a, const Matrix& b) {
    Matrix r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j] + a.m[i][3] * b.m[3][j];
    return r;
}

// Triangles that turn their front to the camera have a positive area here.
void Draw(Picture& picture, const Corner& a, const Corner& b, const Corner& c) {
    if (a.d <= 0 || b.d <= 0 || c.d <= 0) return;
    const float abx = b.x - a.x, aby = b.y - a.y, acx = c.x - a.x, acy = c.y - a.y;
    const float area = abx * acy - acx * aby;
    if (!(area > 0.05f)) return;
    const int y0 = std::max(0, static_cast<int>(std::ceil(std::min({a.y, b.y, c.y}) - 0.5f)));
    const int y1 = std::min(kHeight - 1, static_cast<int>(std::floor(std::max({a.y, b.y, c.y}) - 0.5f)));
    const float left = std::min({a.x, b.x, c.x}), right = std::max({a.x, b.x, c.x});
    if (y0 > y1 || right < 0 || left > kWidth) return;
    const float dx = ((b.d - a.d) * acy - (c.d - a.d) * aby) / area;
    const float dy = ((c.d - a.d) * abx - (b.d - a.d) * acx) / area;
    // Edges going up bound a row on the left, edges going down on the right.
    struct Edge { float x, slope; } lefts[2], rights[2];
    int leftCount = 0, rightCount = 0;
    const Corner* p[4] = {&a, &b, &c, &a};
    for (int i = 0; i < 3; ++i) {
        const Corner &s = *p[i], &e = *p[i + 1];
        if (s.y == e.y) continue;
        const float slope = (e.x - s.x) / (e.y - s.y);
        const Edge edge{s.x + (y0 + 0.5f - s.y) * slope, slope};
        if (s.y > e.y) lefts[leftCount++] = edge;
        else rights[rightCount++] = edge;
    }
    if (!leftCount || !rightCount) return;
    if (leftCount == 1) lefts[1] = lefts[0];
    if (rightCount == 1) rights[1] = rights[0];
    for (int y = y0; y <= y1; ++y) {
        const float n = y - y0, cy = y + 0.5f;
        const float from = std::max({left, lefts[0].x + n * lefts[0].slope, lefts[1].x + n * lefts[1].slope});
        const float to = std::min({right, rights[0].x + n * rights[0].slope, rights[1].x + n * rights[1].slope});
        int x0 = std::max(0, static_cast<int>(std::ceil(from - 0.5f)));
        const int x1 = std::min(kWidth - 1, static_cast<int>(std::ceil(to - 0.5f)) - 1);
        if (x0 > x1) continue;
        float d = a.d + (x0 + 0.5f - a.x) * dx + (cy - a.y) * dy;
        float* row = picture.depth[y];
        if (x1 - x0 >= 7) {
            const float start[4] = {d, d + dx, d + 2 * dx, d + 3 * dx};
            float32x4_t v = vld1q_f32(start);
            const float32x4_t step = vdupq_n_f32(4 * dx);
            for (; x0 + 3 <= x1; x0 += 4, v = vaddq_f32(v, step)) vst1q_f32(row + x0, vmaxq_f32(vld1q_f32(row + x0), v));
            d = vgetq_lane_f32(v, 0);
        }
        for (; x0 <= x1; ++x0, d += dx) row[x0] = std::max(row[x0], d);
    }
}

void DrawMesh(Picture& picture, const Matrix& t, const std::vector<Vec>& points, const std::vector<uint32_t>& corners, bool turned) {
    static std::vector<Corner> screen;
    screen.resize(points.size());
    for (size_t i = 0; i < points.size(); ++i) screen[i] = Project(t, points[i]);
    for (size_t i = 0; i + 2 < corners.size(); i += 3) {
        const uint32_t k[3] = {corners[i], corners[i + (turned ? 2 : 1)], corners[i + (turned ? 1 : 2)]};
        const int front = (screen[k[0]].d > 0) + (screen[k[1]].d > 0) + (screen[k[2]].d > 0);
        if (front == 3) Draw(picture, screen[k[0]], screen[k[1]], screen[k[2]]);
        if (front == 3 || front == 0) continue;
        // Partly behind the camera: only the part in front.
        Corner cut[4];
        int n = 0;
        for (int e = 0; e < 3; ++e) {
            const Vec &a = points[k[e]], &b = points[k[(e + 1) % 3]];
            const Corner &from = screen[k[e]], &to = screen[k[(e + 1) % 3]];
            if (from.d > 0) cut[n++] = from;
            if ((from.d > 0) == (to.d > 0)) continue;
            const auto distance = [&](const Vec& v) { return v.x * t.m[0][3] + v.y * t.m[1][3] + v.z * t.m[2][3] + t.m[3][3]; };
            const float da = distance(a), f = (kNear * 1.01f - da) / (distance(b) - da);
            cut[n++] = Project(t, {a.x + f * (b.x - a.x), a.y + f * (b.y - a.y), a.z + f * (b.z - a.z)});
        }
        Draw(picture, cut[0], cut[1], cut[2]);
        if (n == 4) Draw(picture, cut[0], cut[2], cut[3]);
    }
}

void Finish(Picture& picture) {
    for (int ty = 0; ty < kHeight / kTile; ++ty)
        for (int tx = 0; tx < kWidth / kTile; ++tx) {
            float32x4_t v = vdupq_n_f32(1);
            for (int y = 0; y < kTile; ++y) {
                const float* row = picture.depth[ty * kTile + y] + tx * kTile;
                v = vminq_f32(v, vminq_f32(vld1q_f32(row), vld1q_f32(row + 4)));
            }
            picture.farthest[ty][tx] = vminvq_f32(v);
        }
}

// Whether everything inside the box is behind the picture. The margin, in pixels, makes up for the
// coarse picture and for the way of the camera since then.
bool Covered(const Picture& picture, const Vec& o, const Vec& e, float margin, bool inside) {
    float left = kWidth, right = 0, top = kHeight, bottom = 0, near = 0;
    for (int i = 0; i < 8; ++i) {
        const Corner c = Project(picture.view, {o.x + (i & 1 ? e.x : -e.x), o.y + (i & 2 ? e.y : -e.y), o.z + (i & 4 ? e.z : -e.z)});
        if (c.d <= 0) return false;
        left = std::min(left, c.x), right = std::max(right, c.x);
        top = std::min(top, c.y), bottom = std::max(bottom, c.y);
        near = std::max(near, c.d);
    }
    left -= margin, top -= margin, right += margin, bottom += margin;
    if (inside && (left < 0 || top < 0 || right > kWidth || bottom > kHeight)) return false;
    if (right < 0 || bottom < 0 || left > kWidth || top > kHeight) return false;
    const int x0 = std::max(0, static_cast<int>(left)), x1 = std::min(kWidth - 1, static_cast<int>(right));
    const int y0 = std::max(0, static_cast<int>(top)), y1 = std::min(kHeight - 1, static_cast<int>(bottom));
    near *= 1.002f;
    for (int ty = y0 / kTile; ty <= y1 / kTile; ++ty)
        for (int tx = x0 / kTile; tx <= x1 / kTile; ++tx) {
            if (picture.farthest[ty][tx] > near) continue;
            const int right1 = std::min(x1, tx * kTile + kTile - 1), bottom1 = std::min(y1, ty * kTile + kTile - 1);
            for (int y = std::max(y0, ty * kTile); y <= bottom1; ++y)
                for (int x = std::max(x0, tx * kTile); x <= right1; ++x)
                    if (picture.depth[y][x] <= near) return false;
        }
    return true;
}

bool OutOfView(const Matrix& t, const Vec& o, const Vec& e) {
    const auto side = [&](int column, float sign) {
        float farthest = t.m[3][3] + sign * t.m[3][column];
        const float at[3] = {o.x, o.y, o.z}, size[3] = {e.x, e.y, e.z};
        for (int i = 0; i < 3; ++i) {
            const float k = t.m[i][3] + sign * t.m[i][column];
            farthest += k * at[i] + std::fabs(k) * size[i];
        }
        return farthest < 0;
    };
    return side(0, 1) || side(0, -1) || side(1, 1) || side(1, -1);
}

// The triangles of a mesh, as the game keeps them for collisions.
std::shared_ptr<Mesh> Triangles(void* mesh) {
    void* body = At<void*>(mesh, gBodySetup);
    if (!body || At<int>(body, kTriangleMeshes + 8) != 1) return nullptr;
    void* source = At<void**>(body, kTriangleMeshes)[0];
    if (!source) return nullptr;
    const uint64_t name = At<uint64_t>(mesh, 24);
    const uint32_t points = gPointCount(source), triangles = gTriangleCount(source);
    std::shared_ptr<Mesh>& known = gMeshes[mesh];
    if (known && known->source == source && known->name == name) return known;
    known = std::make_shared<Mesh>(Mesh{name, source, {}, {}});
    Mesh& m = *known;
    if (points < 4 || triangles < 4 || triangles > 6000) return known;
    m.points.assign(gPoints(source), gPoints(source) + points);
    m.corners.resize(triangles * 3);
    if (At<uint8_t>(source, kTriangleFlags) & 2) std::copy_n(static_cast<const uint16_t*>(gTriangles(source)), triangles * 3, m.corners.begin());
    else std::copy_n(static_cast<const uint32_t*>(gTriangles(source)), triangles * 3, m.corners.begin());
    // Which side is the outer one.
    double volume = 0;
    const Vec o = m.points[0];
    for (size_t i = 0; i < m.corners.size(); i += 3) {
        Vec p[3];
        for (int k = 0; k < 3; ++k) { const Vec& q = m.points[m.corners[i + k]]; p[k] = {q.x - o.x, q.y - o.y, q.z - o.z}; }
        volume += p[0].x * (p[1].y * p[2].z - p[1].z * p[2].y) - p[0].y * (p[1].x * p[2].z - p[1].z * p[2].x) + p[0].z * (p[1].x * p[2].y - p[1].y * p[2].x);
    }
    if (volume < 0)
        for (size_t i = 0; i < m.corners.size(); i += 3) std::swap(m.corners[i + 1], m.corners[i + 2]);
    return known;
}

Matrix Place(const float* q, const Vec& move, const Vec& scale) {
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    return {{{(1 - 2 * (y * y + z * z)) * scale.x, 2 * (x * y + z * w) * scale.x, 2 * (x * z - y * w) * scale.x, 0},
             {2 * (x * y - z * w) * scale.y, (1 - 2 * (x * x + z * z)) * scale.y, 2 * (y * z + x * w) * scale.y, 0},
             {2 * (x * z + y * w) * scale.z, 2 * (y * z - x * w) * scale.z, (1 - 2 * (x * x + y * y)) * scale.z, 0},
             {move.x, move.y, move.z, 1}}};
}

// The shape for collisions may stand out of the one on the screen a little.
Matrix Smaller(const Matrix& place, const Vec& o) {
    constexpr float k = 0.95f;
    return Multiply({{{k, 0, 0, 0}, {0, k, 0, 0}, {0, 0, k, 0}, {o.x * (1 - k), o.y * (1 - k), o.z * (1 - k), 1}}}, place);
}

float Determinant(const Matrix& a) {
    return a.m[0][0] * (a.m[1][1] * a.m[2][2] - a.m[1][2] * a.m[2][1]) - a.m[0][1] * (a.m[1][0] * a.m[2][2] - a.m[1][2] * a.m[2][0]) +
           a.m[0][2] * (a.m[1][0] * a.m[2][1] - a.m[1][1] * a.m[2][0]);
}

// The large ones among the stones of a component.
std::shared_ptr<Group> MakeGroup(const void* c) {
    struct Placed { float rotation[4]; Vec move, scale; float room[2]; };
    void* mesh = At<void*>(c, gComponentMesh);
    const int count = At<int>(c, gInstances + 8);
    if (!mesh || count <= 0 || At<int>(c, gOrder + 8) < count || At<int>(c, kPresent + 8) * 32 < count) return nullptr;
    const Bounds& b = At<Bounds>(mesh, gMeshBounds);
    const Matrix base = Place(&At<float>(c, kRotation), At<Vec>(c, kTranslation), At<Vec>(c, kScale));
    const Placed* placed = At<Placed*>(c, gInstances);
    const int16_t* order = At<int16_t*>(c, gOrder);
    const uint32_t* present = At<uint32_t*>(c, kPresent);
    auto g = std::make_shared<Group>();
    g->mesh = mesh;
    for (int i = 0; i < count; ++i) {
        if (order[i] < 0 || !(present[i / 32] >> i % 32 & 1)) continue;
        const Matrix m = Multiply(Place(placed[i].rotation, placed[i].move, placed[i].scale), base);
        float size = 0;
        for (int k = 0; k < 3; ++k) size = std::max(size, m.m[k][0] * m.m[k][0] + m.m[k][1] * m.m[k][1] + m.m[k][2] * m.m[k][2]);
        const float radius = b.radius * std::sqrt(size);
        if (radius < kSmallest) continue;
        const Vec o = b.origin;
        g->instances.push_back({Smaller(m, o), {o.x * m.m[0][0] + o.y * m.m[1][0] + o.z * m.m[2][0] + m.m[3][0], o.x * m.m[0][1] + o.y * m.m[1][1] + o.z * m.m[2][1] + m.m[3][1],
                                    o.x * m.m[0][2] + o.y * m.m[1][2] + o.z * m.m[2][2] + m.m[3][2]}, radius});
    }
    return g->instances.empty() ? nullptr : g;
}

// A coarse copy of a piece of the ground that is nowhere above it.
std::shared_ptr<Ground> MakeGround(const void* c) {
    void* shared = At<void*>(c, kHeightfield);
    void* field = shared ? At<void*>(shared, 48) : nullptr;
    const int quads = At<int>(c, kQuads), step = 7, side = quads + 1;
    if (!field || quads < step || static_cast<int>(gRows(field)) != side) return nullptr;
    struct Cell { int16_t height; uint8_t materials[2]; };
    std::vector<Cell> cells(side * side);
    if (gSaveCells(field, cells.data(), cells.size() * sizeof(Cell)) != cells.size() * sizeof(Cell)) return nullptr;
    const auto cell = [&](int x, int y) -> const Cell& { return cells[(quads - x) * side + y]; };

    const float size = At<float>(c, kQuadSize);
    const float* q = &At<float>(c, kRotation);
    const Vec move = At<Vec>(c, kTranslation), scale = At<Vec>(c, kScale);
    if (std::fabs(q[0]) > 1e-3f || std::fabs(q[1]) > 1e-3f || scale.x <= 0 || scale.y <= 0 || scale.z <= 0) return nullptr;
    const float cosine = 1 - 2 * q[2] * q[2], sine = 2 * q[2] * q[3];
    const auto world = [&](float x, float y, float height) -> Vec {
        x *= size * scale.x, y *= size * scale.y;
        return {move.x + x * cosine - y * sine, move.y + x * sine + y * cosine, move.z + height / 128 * scale.z};
    };

    // Two triangles per cell, lowered as far as they would stand out of the real ground.
    auto g = std::make_shared<Ground>();
    const int n = (quads + step - 1) / step, line = n + 1;
    const auto at = [&](int i) { return std::min(i * step, quads); };
    std::vector<float> lower(line * line);
    std::vector<bool> hole(n * n);
    for (int j = 0; j < n; ++j)
        for (int i = 0; i < n; ++i) {
            const int x0 = at(i), y0 = at(j), w = at(i + 1) - x0, h = at(j + 1) - y0;
            const float a = cell(x0, y0).height, b = cell(x0 + w, y0).height, d = cell(x0, y0 + h).height, e = cell(x0 + w, y0 + h).height;
            const auto over = [&](float x, float y, float real) {
                const float u = x / w, v = y / h;
                return (u > v ? a + u * (b - a) + v * (e - b) : a + v * (d - a) + u * (e - d)) - real;
            };
            float most = 0;
            bool open = false;
            for (int y = 0; y <= h; ++y)
                for (int x = 0; x <= w; ++x) {
                    const Cell& s = cell(x0 + x, y0 + y);
                    most = std::max(most, over(x, y, s.height));
                    open |= (s.materials[0] & 127) == 127 || (s.materials[1] & 127) == 127;
                    if (x == w || y == h) continue;
                    const float one = s.height + cell(x0 + x + 1, y0 + y + 1).height, two = cell(x0 + x + 1, y0 + y).height + cell(x0 + x, y0 + y + 1).height;
                    most = std::max(most, over(x + 0.5f, y + 0.5f, std::min(one, two) / 2));
                }
            hole[j * n + i] = open;
            for (int k : {j * line + i, j * line + i + 1, (j + 1) * line + i, (j + 1) * line + i + 1}) lower[k] = std::max(lower[k], most);
        }
    g->low = {1e9f, 1e9f, 1e9f}, g->high = {-1e9f, -1e9f, -1e9f};
    for (int j = 0; j <= n; ++j)
        for (int i = 0; i <= n; ++i) {
            const Vec p = world(at(i), at(j), cell(at(i), at(j)).height - lower[j * line + i]);
            g->points.push_back(p);
            g->low = {std::min(g->low.x, p.x), std::min(g->low.y, p.y), std::min(g->low.z, p.z)};
            g->high = {std::max(g->high.x, p.x), std::max(g->high.y, p.y), std::max(g->high.z, p.z)};
        }
    // A piece of the ground may be lowered less than the next one: walls down along the border.
    const auto wall = [&](uint32_t a, uint32_t b) {
        const uint32_t c = g->points.size();
        for (uint32_t k : {a, b}) g->points.push_back({g->points[k].x, g->points[k].y, g->points[k].z - 500});
        for (uint32_t k : {a, c, b, b, c, c + 1}) g->corners.push_back(k);
    };
    for (int j = 0; j < n; ++j)
        for (int i = 0; i < n; ++i) {
            const uint32_t a = j * line + i, b = a + 1, d = a + line, e = d + 1;
            if (hole[j * n + i]) continue;
            for (uint32_t k : {a, e, d, a, b, e}) g->corners.push_back(k);
            if (j == 0) wall(b, a);
            if (i == 0) wall(a, d);
            if (j == n - 1) wall(d, e);
            if (i == n - 1) wall(e, b);
        }
    // True heights, to tell whether the camera is under the ground.
    g->side = side, g->step = size * scale.x;
    g->heights.resize(side * side);
    for (int y = 0; y < side; ++y)
        for (int x = 0; x < side; ++x) g->heights[y * side + x] = move.z + cell(x, y).height / 128.0f * scale.z;
    g->toLocal = {{{cosine, -sine, 0, 0}, {sine, cosine, 0, 0}, {0, 0, 1, 0}, {-(move.x * cosine + move.y * sine), move.x * sine - move.y * cosine, 0, 1}}};
    return g;
}

bool Under(const Ground& g, const Vec& eye) {
    const float x = (eye.x * g.toLocal.m[0][0] + eye.y * g.toLocal.m[1][0] + g.toLocal.m[3][0]) / g.step;
    const float y = (eye.x * g.toLocal.m[0][1] + eye.y * g.toLocal.m[1][1] + g.toLocal.m[3][1]) / g.step;
    if (x < 0 || y < 0 || x >= g.side - 1 || y >= g.side - 1) return false;
    const float* h = &g.heights[static_cast<int>(y) * g.side + static_cast<int>(x)];
    return eye.z < std::max({h[0], h[1], h[g.side], h[g.side + 1]});
}

void MakePicture(Picture& picture, const Order& order) {
    std::memset(picture.depth, 0, sizeof picture.depth);
    picture.view = order.view, picture.eye = order.eye, picture.frame = order.frame;
    for (auto& row : picture.view.m) row[0] /= kWider, row[1] /= kWider;
    const Matrix& t = picture.view;
    static std::vector<std::shared_ptr<Ground>> ground;
    {
        std::lock_guard<std::mutex> lock(gGroundLock);
        ground.clear();
        for (const auto& g : gGround) ground.push_back(g.second);
    }
    bool under = false;
    for (const auto& g : ground) under = under || Under(*g, order.eye);
    if (!under)
        for (const auto& g : ground) {
            const Vec extent = {(g->high.x - g->low.x) / 2, (g->high.y - g->low.y) / 2, (g->high.z - g->low.z) / 2};
            if (!OutOfView(t, {g->low.x + extent.x, g->low.y + extent.y, g->low.z + extent.z}, extent)) DrawMesh(picture, t, g->points, g->corners, false);
        }
    Finish(picture);

    int budget = 8000;
    for (const Rock& r : order.rocks) {
        if (budget <= 0) break;
        if (Covered(picture, r.origin, r.extent, 0, false)) continue;
        budget -= r.mesh->corners.size() / 3;
        DrawMesh(picture, Multiply(r.place, t), r.mesh->points, r.mesh->corners, Determinant(r.place) < 0);
    }
    Finish(picture);
}

void Work() {
    pthread_setname_np(pthread_self(), "AmberHidden");
    Order order;
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(gLock);
            gWake.wait(lock, [] { return gOrdered; });
            std::swap(order, gOrderNow);
            gOrdered = false;
        }
        MakePicture(*gBack, order);
        std::lock_guard<std::mutex> lock(gLock);
        std::swap(gFront, gBack);
        gFinished = true;
    }
}

float Column(const Matrix& a, const Matrix& b, int column) {
    return a.m[0][column] * b.m[0][column] + a.m[1][column] * b.m[1][column] + a.m[2][column] * b.m[2][column];
}

// Whether the whole screen of this camera is still inside the picture.
bool Holds(const Picture& picture, const Matrix& view) {
    const float width = std::sqrt(Column(view, view, 0)), before = std::sqrt(Column(picture.view, picture.view, 0)) * kWider;
    const float cosine = Column(view, picture.view, 3);
    return cosine > 0 && std::sqrt(std::max(0.0f, 1 - cosine * cosine)) * width < kTurn && std::fabs(width / before - 1) < 0.02f;
}

// The rocks that are large on the screen.
void FindRocks(const void* view, const void* scene, const uint32_t* visible, std::vector<Rock>& rocks) {
    const Matrix& t = At<Matrix>(view, kViewProjection);
    const Vec eye = At<Vec>(view, kEye);
    const int count = At<int>(scene, kPrimitiveCount);
    void** const infos = At<void**>(scene, kPrimitives);
    const PrimitiveBounds* const bounds = At<PrimitiveBounds*>(scene, kBounds);
    const auto add = [&](void* mesh, const Matrix& place, const Vec& o, const Vec& e, float radius, float limit) {
        const float x = o.x - eye.x, y = o.y - eye.y, z = o.z - eye.z;
        const float distance = x * x + y * y + z * z, size = radius * radius / std::max(1.0f, distance);
        if (size < 0.02f || distance > limit * limit || OutOfView(t, o, e)) return;
        auto m = Triangles(mesh);
        if (m && !m->corners.empty()) rocks.push_back({size, std::move(m), place, o, e});
    };
    for (int w = 0; w * 32 < count; ++w)
        for (uint32_t bits = visible[w]; bits; bits &= bits - 1) {
            const int i = w * 32 + __builtin_ctz(bits);
            void* proxy = At<void*>(infos[i], kProxy);
            const void* methods = At<const void*>(proxy, 0);
            if ((methods != gStaticProxy && methods != gGroupProxy) || (At<uint32_t>(proxy, kMaterials) & kMaterialKinds) != kOpaque || !gIsShown(proxy, view)) continue;
            const PrimitiveBounds& b = bounds[i];
            if (methods == gStaticProxy) {
                void* mesh = At<void*>(proxy, kStaticMesh);
                if (mesh && b.radius > kSmallest) add(mesh, Smaller(At<Matrix>(proxy, kLocalToWorld), At<Bounds>(mesh, gMeshBounds).origin), b.origin, b.extent, b.radius, 1e9f);
                continue;
            }
            std::lock_guard<std::mutex> lock(gGroupLock);
            const auto it = gGroups.find(proxy);
            if (it == gGroups.end()) continue;
            const int start = At<int>(proxy, kFadeStart), end = At<int>(proxy, kFadeEnd);
            const float limit = end > 0 ? (start > 0 ? std::min(start, end) : end) * std::min(1.0f, gScalability()[5]) : 1e9f;
            for (const Instance& k : it->second->instances)
                if (limit > k.radius) add(it->second->mesh, k.place, k.origin, {k.radius, k.radius, k.radius}, k.radius, limit - k.radius);
        }
    std::sort(rocks.begin(), rocks.end(), [](const Rock& a, const Rock& b) { return a.size > b.size; });
}

void Hide(void* renderer) {
    char* view = At<char*>(renderer, kViews);
    void* scene = At<void*>(renderer, kScene);
    // Pictures of single objects (inventory, map) are left alone.
    if (At<int>(renderer, kViewCount) != 1 || !At<void*>(view, kState) || At<uint8_t>(view, kShowOnly) || At<int>(view, kHiddenCount) != At<int>(view, kHiddenFree)) return;
    ++gFrame;
    // The first of these frames orders a picture, the second one uses it.
    if (gHidden < kWorth && ++gWait < kTryEvery) return;
    uint32_t* visible = At<uint32_t*>(view, kVisibleHeap);
    if (!visible) visible = &At<uint32_t>(view, kVisible);

    static Order order;
    static std::unique_ptr<Picture> picture = std::make_unique<Picture>();
    order.view = At<Matrix>(view, kViewProjection), order.eye = At<Vec>(view, kEye);
    order.frame = gFrame;
    order.rocks.clear();
    FindRocks(view, scene, visible, order.rocks);
    const Vec eye = order.eye;
    bool finished;
    {
        std::lock_guard<std::mutex> lock(gLock);
        finished = gFinished;
        if (finished) std::swap(picture, gFront);
        gFinished = false;
        std::swap(order, gOrderNow);
        gOrdered = true;
    }
    gWake.notify_one();
    if (!finished || gFrame - picture->frame > 2) return;
    gHidden = gWait = 0;
    const float x = eye.x - picture->eye.x, y = eye.y - picture->eye.y, z = eye.z - picture->eye.z;
    const float way = std::sqrt(x * x + y * y + z * z);
    if (way > kJump) {
        gHidden = kWorth;
        return;
    }
    const Matrix& t = At<Matrix>(view, kViewProjection);
    const float margin = 1 + std::min(6.0f, way / kNearRock * std::sqrt(Column(t, t, 0)) * kWidth / 2);
    const bool inside = !Holds(*picture, t);

    const int count = At<int>(scene, kPrimitiveCount);
    void** const infos = At<void**>(scene, kPrimitives);
    const PrimitiveBounds* const bounds = At<PrimitiveBounds*>(scene, kBounds);
    const double now = static_cast<float>(At<double>(At<void*>(view, 0), kFamilyTime));
    static std::vector<uint8_t> results;
    for (int w = 0; w * 32 < count; ++w)
        for (uint32_t bits = visible[w]; bits; bits &= bits - 1) {
            const int i = w * 32 + __builtin_ctz(bits);
            void* proxy = At<void*>(infos[i], kProxy);
            void** const methods = At<void**>(proxy, 0);
            if (!reinterpret_cast<bool (*)(void*)>(methods[kCanBeOccluded / 8])(proxy)) continue;
            if (Covered(*picture, bounds[i].origin, bounds[i].extent, margin, inside)) {
                visible[w] &= ~(bits & -bits);
                gHidden += methods == gCreatureProxy ? kCreatureWorth : 1;
                At<double>(infos[i], kLastSeen) = now;
                *At<double*>(infos[i], kSeenTimes) = *At<double*>(infos[i], kSeenTimes + 8) = now;
            } else if (methods == gGroupProxy) {
                // Trees and stones of one kind: the game can leave out some groups of them.
                const Bounds* groups = At<Bounds*>(proxy, kGroups);
                const int n = At<int>(proxy, kGroups + 8);
                if (n <= 0) continue;
                results.resize(n);
                for (int k = 0; k < n; ++k) results[k] = Covered(*picture, groups[k].origin, groups[k].extent, margin, inside);
                struct { uint8_t* data; int count, room; } array = {results.data(), n, n};
                reinterpret_cast<void (*)(void*, void*, void*, int, int)>(methods[kAcceptResults / 8])(proxy, view, &array, 0, n);
            }
        }
}

// The first work shared out is the test against the view angle; the lists are made from its result.
void ParallelFor(int count, void* body, void* context, bool single) {
    gParallelFor(count, body, context, single);
    if (!gRenderer || !pthread_equal(gThread, pthread_self())) return;
    void* renderer = gRenderer;
    gRenderer = nullptr;
    Hide(renderer);
}

void Visibility(void* renderer, void* commands) {
    gThread = pthread_self();
    gRenderer = gOn ? renderer : nullptr;
    gVisibility(renderer, commands);
    gRenderer = nullptr;
}

void AddGround(void* c) {
    auto g = MakeGround(c);
    std::lock_guard<std::mutex> lock(gGroundLock);
    if (g) gGround[c] = std::move(g);
}

void CreatePhysics(void* c) {
    gCreatePhysics(c);
    if (gOn) AddGround(c);
}

void DestroyPhysics(void* c) {
    gDestroyPhysics(c);
    if (!gOn || api->object_class(static_cast<UObject*>(c)) != gLandscape) return;
    std::lock_guard<std::mutex> lock(gGroundLock);
    gGround.erase(c);
}

void AddGroup(const void* c, const void* proxy) {
    auto g = MakeGroup(c);
    std::lock_guard<std::mutex> lock(gGroupLock);
    if (g) gGroups[proxy] = std::move(g);
}

void* CreateGroup(void* c) {
    void* proxy = gCreateGroup(c);
    if (proxy && gOn) AddGroup(c, proxy);
    return proxy;
}

void DestroyGroup(void* proxy) {
    {
        std::lock_guard<std::mutex> lock(gGroupLock);
        gGroups.erase(proxy);
    }
    gDestroyGroup(proxy);
}

bool Install() {
    void* visibility = Symbol<void*>("_ZN14FSceneRenderer21ComputeViewVisibilityER24FRHICommandListImmediate");
    void* parallelFor = Symbol<void*>("_Z11ParallelFori12TFunctionRefIFviEEb");
    void* create = Symbol<void*>("_ZN39ULandscapeHeightfieldCollisionComponent20OnCreatePhysicsStateEv");
    void* destroy = Symbol<void*>("_ZN19UPrimitiveComponent21OnDestroyPhysicsStateEv");
    gIsShown = Symbol<decltype(gIsShown)>("_ZNK20FPrimitiveSceneProxy7IsShownEPK10FSceneView");
    gPointCount = Symbol<decltype(gPointCount)>("_ZNK5physx2Gu12TriangleMesh13getNbVerticesEv");
    gPoints = Symbol<decltype(gPoints)>("_ZNK5physx2Gu12TriangleMesh11getVerticesEv");
    gTriangleCount = Symbol<decltype(gTriangleCount)>("_ZNK5physx2Gu12TriangleMesh14getNbTrianglesEv");
    gTriangles = Symbol<decltype(gTriangles)>("_ZNK5physx2Gu12TriangleMesh12getTrianglesEv");
    gRows = Symbol<decltype(gRows)>("_ZNK5physx2Gu11HeightField9getNbRowsEv");
    gSaveCells = Symbol<decltype(gSaveCells)>("_ZNK5physx2Gu11HeightField9saveCellsEPvj");
    gStaticProxy = Symbol<char*>("_ZTV21FStaticMeshSceneProxy");
    gGroupProxy = Symbol<char*>("_ZTV33FHierarchicalStaticMeshSceneProxy");
    void* createGroup = Symbol<void*>("_ZN41UHierarchicalInstancedStaticMeshComponent16CreateSceneProxyEv");
    void* destroyGroup = Symbol<void*>("_ZN33FHierarchicalStaticMeshSceneProxyD2Ev");
    gCreatureProxy = Symbol<char*>("_ZTV23FSkeletalMeshSceneProxy");
    gScalability = Symbol<decltype(gScalability)>("_Z25GetCachedScalabilityCVarsv");
    gLandscape = api->find_object("/Script/Landscape.LandscapeHeightfieldCollisionComponent");
    UObject* mesh = api->find_object("/Script/Engine.StaticMesh");
    UObject* component = api->find_object("/Script/Engine.StaticMeshComponent");
    UObject* instanced = api->find_object("/Script/Engine.InstancedStaticMeshComponent");
    gGroupClass = api->find_object("/Script/Engine.HierarchicalInstancedStaticMeshComponent");
    if (!mesh || !component || !instanced || !gGroupClass) return false;
    gBodySetup = api->property_offset(mesh, "BodySetup");
    gMeshBounds = api->property_offset(mesh, "ExtendedBounds");
    gComponentMesh = api->property_offset(component, "StaticMesh");
    gInstances = api->property_offset(instanced, "PerInstanceSMData");
    gOrder = api->property_offset(gGroupClass, "InstanceReorderTable");
    if (!visibility || !parallelFor || !create || !destroy || !gIsShown || !gPointCount || !gPoints || !gTriangleCount || !gTriangles ||
        !gRows || !gSaveCells || !gStaticProxy || !gGroupProxy || !gCreatureProxy || !gLandscape || gBodySetup < 0 || gMeshBounds < 0 || gComponentMesh < 0 ||
        gInstances < 0 || gOrder < 0 || !createGroup || !destroyGroup || !gScalability)
        return false;
    // An object points behind the first two entries of the table.
    gStaticProxy = static_cast<const char*>(gStaticProxy) + 16;
    gGroupProxy = static_cast<const char*>(gGroupProxy) + 16;
    gCreatureProxy = static_cast<const char*>(gCreatureProxy) + 16;
    gCreatePhysics = reinterpret_cast<decltype(gCreatePhysics)>(api->inline_hook(create, reinterpret_cast<void*>(CreatePhysics)));
    gDestroyPhysics = reinterpret_cast<decltype(gDestroyPhysics)>(api->inline_hook(destroy, reinterpret_cast<void*>(DestroyPhysics)));
    gParallelFor = reinterpret_cast<decltype(gParallelFor)>(api->inline_hook(parallelFor, reinterpret_cast<void*>(ParallelFor)));
    gCreateGroup = reinterpret_cast<decltype(gCreateGroup)>(api->inline_hook(createGroup, reinterpret_cast<void*>(CreateGroup)));
    gDestroyGroup = reinterpret_cast<decltype(gDestroyGroup)>(api->inline_hook(destroyGroup, reinterpret_cast<void*>(DestroyGroup)));
    if (!gCreatePhysics || !gDestroyPhysics || !gParallelFor || !gCreateGroup || !gDestroyGroup) return false;
    gFront = std::make_unique<Picture>(), gBack = std::make_unique<Picture>();
    std::thread(Work).detach();
    gVisibility = reinterpret_cast<decltype(gVisibility)>(api->inline_hook(visibility, reinterpret_cast<void*>(Visibility)));
    return gVisibility != nullptr;
}

void Changed(bool on) {
    gOn = on;
    if (on) {
        api->for_each_object(gLandscape, [](UObject* c, void*) { AddGround(c); return 1; }, nullptr);
        api->for_each_object(gGroupClass, [](UObject* c, void*) {
            if (const void* proxy = At<void*>(c, kSceneProxy)) AddGroup(c, proxy);
            return 1;
        }, nullptr);
    } else {
        std::lock_guard<std::mutex> lock(gGroundLock);
        gGround.clear();
        std::lock_guard<std::mutex> groups(gGroupLock);
        gGroups.clear();
    }
}

}  // namespace

Tweak gHiddenObjects{"hidden_objects", Install, false, Changed};
