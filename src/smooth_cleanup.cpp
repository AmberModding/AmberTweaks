// When a part of the map goes away, the game looks for unused objects and deletes all of them in
// that very frame. The engine can also delete them bit by bit, 2 ms a frame, as it does when the
// cleanup comes by time. Here every cleanup during play works that way. The search itself must not
// come later than the game asks: until then the game may take a removed part back and crash.
#include "tweak.h"

namespace {

bool (*gCollect)(uint32_t, bool);
bool gOn;

bool Collect(uint32_t keep, bool full) { return gCollect(keep, full && !gOn); }

bool Install() {
    void* collect = Symbol<void*>("_Z17TryCollectGarbage12EObjectFlagsb");
    if (!collect) return false;
    gCollect = reinterpret_cast<decltype(gCollect)>(api->inline_hook(collect, reinterpret_cast<void*>(Collect)));
    return gCollect != nullptr;
}

void Changed(bool on) { gOn = on; }

}  // namespace

Tweak gSmoothCleanup{"smooth_cleanup", Install, false, Changed};
