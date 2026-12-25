#include <cstring>

#include "tweak.h"

#define EXPORT extern "C" __attribute__((visibility("default")))

const ArkModAPI* api;

namespace {

Tweak* const kTweaks[] = {&gFastMemory, &gSubmitThread, &gDrawThread, &gFastWake, &gHiddenAnimation, &gFarMovement, &gCreatureRate, &gCreatureBounds, &gEffectZones, &gFastUi, &gShadowCache, &gAudioMixer, &gKeepEffects, &gFoliageDraws, &gPipelineCache, &gSmoothCleanup, &gHiddenObjects, &gStaticBatches, &gShadowGather, &gHalfPrecision, &gSolidCreatures, &gMapSelect};

constexpr size_t kCount = sizeof kTweaks / sizeof *kTweaks;
bool gInstalled[kCount];

bool InGame() {
    char name[32] = "";
    UObject* world = api->get_world();
    return world && api->object_name(world, name, sizeof name) && std::strcmp(name, "MainMenu") != 0 && std::strcmp(name, "Untitled") != 0;
}

void ReadConfig(size_t i) {
    Tweak& t = *kTweaks[i];
    const bool on = std::strcmp(api->config_string(t.key, "true"), "true") == 0;
    if (!gInstalled[i] || on == t.on || (on && t.inGame && !InGame())) return;
    t.on = on;
    if (t.changed) t.changed(on);
    api->log("ambertweaks: %s = %s", t.key, on ? "true" : "false");
}

// The settings can be edited while the game runs.
void Tick(void*) {
    static size_t frame = 0;
    if (++frame % 15 == 0) ReadConfig(frame / 15 % kCount);
}

}  // namespace

EXPORT int ArkMod_Init(const ArkModAPI* a) {
    if (a->version < 4) return 1;
    api = a;
    for (size_t i = 0; i < kCount; ++i) {
        gInstalled[i] = kTweaks[i]->install();
        if (!gInstalled[i]) api->log("ambertweaks: %s is not available", kTweaks[i]->key);
        ReadConfig(i);
    }
    api->on_tick(Tick, nullptr);
    return 0;
}

EXPORT void ArkMod_Shutdown() {
    for (Tweak* t : kTweaks) {
        t->on = false;
        if (t->changed) t->changed(false);
    }
}
