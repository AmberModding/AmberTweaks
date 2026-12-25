#pragma once

#include <arkmod.h>

extern const ArkModAPI* api;

// One switch of the mod: a key in config.ini, applied while the game runs.
struct Tweak {
    const char* key;
    bool (*install)();  // once at start; false = not possible in this game
    bool on = false;
    void (*changed)(bool on) = nullptr;
    bool inGame = false;  // turned on once a map is open
};

extern Tweak gFastMemory;
extern Tweak gSubmitThread;
extern Tweak gDrawThread;
extern Tweak gFastWake;
extern Tweak gHiddenAnimation;
extern Tweak gFarMovement;
extern Tweak gCreatureRate;
extern Tweak gCreatureBounds;
extern Tweak gEffectZones;
extern Tweak gFastUi;
extern Tweak gShadowCache;
extern Tweak gAudioMixer;
extern Tweak gKeepEffects;
extern Tweak gFoliageDraws;
extern Tweak gPipelineCache;
extern Tweak gSmoothCleanup;
extern Tweak gHiddenObjects;
extern Tweak gStaticBatches;
extern Tweak gShadowGather;
extern Tweak gHalfPrecision;
extern Tweak gSolidCreatures;
extern Tweak gMapSelect;

// How many frames of the game the creature that is being computed makes in one go.
extern int gMergedFrames;

// The sun casts shadows now: which way, and how far from the player they are drawn.
bool SunShadows(float (&direction)[3], float& distance);

template <class T>
T Symbol(const char* name) { return reinterpret_cast<T>(api->find_symbol(name)); }
