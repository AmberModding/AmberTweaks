// Every frame each window of the game goes through all of its elements and notes where they are,
// although only a tooltip, a gamepad or the respawn map ever asks. Here it is done when they ask.
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <utility>

#include "tweak.h"

namespace {

// TSharedPtr<SWidget>, not thread safe; the counters belong to the game thread.
struct Counter {
    void** vtable;
    int strong, weak;
};

struct WidgetPtr {
    void* widget = nullptr;
    Counter* counter = nullptr;
    WidgetPtr() = default;
    WidgetPtr(const WidgetPtr&) = delete;
    ~WidgetPtr() {
        if (!counter || --counter->strong != 0) return;
        reinterpret_cast<void (*)(Counter*)>(counter->vtable[0])(counter);
        if (--counter->weak == 0) reinterpret_cast<void (*)(Counter*)>(counter->vtable[2])(counter);
    }
};

struct Geometry { uint8_t bytes[56]; };

struct Arranged {  // FArrangedWidget
    Geometry geometry;
    WidgetPtr widget;
};
static_assert(sizeof(Arranged) == 72);

struct Pending { Geometry geometry; void* widget; };
std::unordered_map<void*, Pending> gPending;  // by window
bool gOn, gFilling;

void (*gPopulate)(void*, Arranged*);
bool (*gGetGeometry)(void*, void*, void*);
void (*gRemove)(void*);
void (*gInitSpawnPoints)(void*, void*, bool);
void (*gDrawMarkers)(void*, void*);
void (*gDrawPlayer)(void*, void*);
void* (*gRootWidget)(void*);
WidgetPtr (*gCachedWidget)(void*);

void Fill(void* window) {
    const auto it = gPending.find(window);
    if (it == gPending.end() || gFilling) return;
    const Pending p = it->second;
    gPending.erase(it);
    void* root = gRootWidget(window);
    if (!root) return;
    WidgetPtr widget = gCachedWidget(root);
    if (!widget.widget || widget.widget != p.widget) return;
    Arranged a;
    a.geometry = p.geometry;
    std::swap(a.widget.widget, widget.widget);
    std::swap(a.widget.counter, widget.counter);
    gFilling = true;
    gPopulate(window, &a);
    gFilling = false;
}

// Calls itself for the elements inside.
void Populate(void* window, Arranged* a) {
    if (gFilling) return gPopulate(window, a);
    if (gOn) {
        gPending[window] = {a->geometry, a->widget.widget};
        return;
    }
    gPending.erase(window);
    gFilling = true;
    gPopulate(window, a);
    gFilling = false;
}

bool GetGeometry(void* window, void* widget, void* out) {
    Fill(window);
    return gGetGeometry(window, widget, out);
}

void Remove(void* window) {
    gRemove(window);
    gPending.erase(window);
}

void InitSpawnPoints(void* map, void* window, bool x) { Fill(window); gInitSpawnPoints(map, window, x); }
void DrawMarkers(void* map, void* window) { Fill(window); gDrawMarkers(map, window); }
void DrawPlayer(void* map, void* window) { Fill(window); gDrawPlayer(map, window); }

template <class T>
bool Hook(T& original, const char* name, T replacement) {
    void* target = Symbol<void*>(name);
    original = target ? reinterpret_cast<T>(api->inline_hook(target, reinterpret_cast<void*>(replacement))) : nullptr;
    return original;
}

bool Install() {
    gRootWidget = Symbol<void* (*)(void*)>("_ZNK11UUserWidget13GetRootWidgetEv");
    gCachedWidget = Symbol<WidgetPtr (*)(void*)>("_ZNK7UWidget15GetCachedWidgetEv");
    // The readers first: with all of them hooked nothing is left out if the last one fails.
    return gRootWidget && gCachedWidget &&
           Hook(gGetGeometry, "_ZN9UPrimalUI17GetWidgetGeometryEP7UWidgetR9FGeometry", GetGeometry) &&
           Hook(gInitSpawnPoints, "_ZN15USpawnMapWidget15InitSpawnPointsEP9UPrimalUIb", InitSpawnPoints) &&
           Hook(gDrawMarkers, "_ZN15USpawnMapWidget11DrawMarkersEP9UPrimalUI", DrawMarkers) &&
           Hook(gDrawPlayer, "_ZN15USpawnMapWidget18DrawPlayerLocationEP9UPrimalUI", DrawPlayer) &&
           Hook(gRemove, "_ZN9UPrimalUI16RemoveFromParentEv", Remove) &&
           Hook(gPopulate, "_ZN9UPrimalUI27PopulateWidgetGeometryCacheER15FArrangedWidget", Populate);
}

void Changed(bool on) { gOn = on; }

}  // namespace

Tweak gFastUi{"fast_ui", Install, false, Changed};
