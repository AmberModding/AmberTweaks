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

template <class T>
T Symbol(const char* name) { return reinterpret_cast<T>(api->find_symbol(name)); }
