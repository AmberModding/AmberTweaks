// The game plays every sound through a system player of its own: at most 12 at once, without
// direction, pitch, filters or reverb. The engine also has a software mixer that does all of it.
// The sound is started before mods are, so it is started again with the mixer in the main menu.
#include <atomic>
#include <cstring>
#include <vector>

#include "tweak.h"

namespace {

struct Name { int index, number; };

template <class T>
T& At(void* p, size_t offset) { return *reinterpret_cast<T*>(static_cast<char*>(p) + offset); }

constexpr size_t kMainDevice = 2400;   // UEngine
constexpr size_t kDeviceModule = 112;  // FAudioDeviceManager

// USoundWave
constexpr size_t kDuration = 84;
constexpr size_t kPcmSize = 204;

// Audio::FMixerSource
constexpr size_t kBuffer = 24;
constexpr size_t kMixerBuffer = 128;
constexpr size_t kVoice = 136;
constexpr size_t kDecoding = 144;
constexpr size_t kVoiceBuffers = 272;
constexpr size_t kState = 400;
constexpr unsigned char kFreesBuffer = 1;

constexpr size_t kResourceId = 8;  // FSoundBuffer

constexpr int kDelete = 1;  // virtual functions
constexpr int kEnsureCompletion = 4;

struct SharedCount {
    void** vtable;  // destroys the object, .., deletes this
    std::atomic<int> shared, weak;
    void* object;
};

struct SharedPtr {
    void* object;
    SharedCount* count;
};

constexpr size_t kVoiceBuffer = 32;  // sizeof(Audio::FMixerSourceVoiceBuffer)

void** gEngine;
void (*gShutdown)(void*);
bool (*gInitialize)(void*);
void* (*gMainDevice)(void*);
void* (*gModules)();
void* (*gLoadModule)(void*, Name, bool);
void (*gName)(Name*, const char*, int);
void* (*gCreateDevice)(void*, bool, void*);
void (*gSetMixerEnabled)(void*, bool);
void (*gFreeSound)(void*);
void (*gSetWorldDevice)(void*, unsigned);
void* (*gUserSettings)(void*);
void (*gApplyVolume)(void*);
void* (*gNew)(size_t);
void* (*gCreateStreamingBuffer)(void*, void*);
void (*gFreeSource)(void*);
UObject *gWave, *gWorld;

bool gWanted, gActive, gUseMixer;

// Takes the place of the module the engine has just chosen from its settings.
void* CreateDevice(void* manager, bool create, void* results) {
    if (gUseMixer) {
        Name name{};
        gName(&name, "AudioMixerAndroid", 1);
        if (void* mixer = gLoadModule(gModules(), name, false)) At<void*>(manager, kDeviceModule) = mixer;
        else gUseMixer = false;
    }
    if (UObject* settings = api->find_object("/Script/Engine.Default__AudioSettings")) gSetMixerEnabled(settings, gUseMixer);
    return gCreateDevice(manager, create, results);
}

void Call(void* object, int slot) { (*static_cast<void (***)(void*)>(object))[slot](object); }

// The length of a streamed sound cannot be read from its first part. The mixer takes that for zero,
// and the sound ends before it is heard.
void* CreateStreamingBuffer(void* device, void* wave) {
    const float duration = At<float>(wave, kDuration);
    const int size = At<int>(wave, kPcmSize);
    void* buffer = gCreateStreamingBuffer(device, wave);
    if (At<float>(wave, kDuration) <= 0) {
        At<float>(wave, kDuration) = duration;
        At<int>(wave, kPcmSize) = size;
    }
    return buffer;
}

// Each source plays from copies of the sound that keep the size of the largest one it ever had.
void Renew(SharedPtr& p) {
    void* object = std::memset(gNew(kVoiceBuffer), 0, kVoiceBuffer);
    SharedCount* old = p.count;
    SharedCount* count = static_cast<SharedCount*>(gNew(sizeof(SharedCount)));
    count->vtable = old->vtable;
    count->shared = 1;
    count->weak = 1;
    count->object = object;
    p = {object, count};
    // The mixer thread may still be playing the old one.
    if (old->shared.fetch_sub(1) == 1) {
        Call(old, 0);
        if (old->weak.fetch_sub(1) == 1) Call(old, 2);
    }
}

void FreeSource(void* source) {
    void* decoding = At<void*>(source, kDecoding);
    if (decoding) Call(decoding, kEnsureCompletion);  // it writes into the copies

    // The engine forgets what belongs to a sound that was stopped before it could start.
    void* buffer = nullptr;
    if (At<void*>(source, kMixerBuffer) && !At<void*>(source, kVoice) && !(At<unsigned char>(source, kState) & kFreesBuffer)) {
        buffer = At<void*>(source, kBuffer);
        if (buffer && At<int>(buffer, kResourceId)) buffer = nullptr;  // shared by all plays of the sound
    } else {
        decoding = nullptr;
    }
    gFreeSource(source);
    if (decoding) Call(decoding, kDelete);
    if (buffer) Call(buffer, kDelete);

    SharedPtr* copies = At<SharedPtr*>(source, kVoiceBuffers);
    for (int i = 0; i < At<int>(source, kVoiceBuffers + 8); ++i) Renew(copies[i]);
}

std::vector<UObject*> Objects(UObject* cls) {
    std::vector<UObject*> list;
    api->for_each_object(cls, [](UObject* o, void* user) {
        static_cast<std::vector<UObject*>*>(user)->push_back(o);
        return 1;
    }, &list);
    return list;
}

bool Start(bool mixer) {
    gUseMixer = mixer;
    gInitialize(*gEngine);
    gActive = gUseMixer;
    return gMainDevice(*gEngine) != nullptr;
}

// The menu notices that its music has stopped and starts it again by itself.
void Switch() {
    // Decoded sounds belong to the old device.
    for (UObject* wave : Objects(gWave)) gFreeSound(wave);
    gShutdown(*gEngine);
    if (!Start(gWanted)) {
        gShutdown(*gEngine);
        Start(false);
    }
    if (gWanted && !gActive) {
        api->log("ambertweaks: the audio mixer did not start");
        gWanted = false;
    }
    for (UObject* world : Objects(gWorld)) gSetWorldDevice(world, At<unsigned>(*gEngine, kMainDevice));
    if (void* settings = gUserSettings(*gEngine)) gApplyVolume(settings);
}

void EveryFrame(void*) {
    if (gWanted == gActive) return;
    char name[32] = "";
    UObject* world = api->get_world();
    if (world && api->object_name(world, name, sizeof name) && std::strcmp(name, "MainMenu") == 0) Switch();
}

bool Install() {
    gEngine = Symbol<void**>("GEngine");
    gShutdown = Symbol<decltype(gShutdown)>("_ZN7UEngine26ShutdownAudioDeviceManagerEv");
    gInitialize = Symbol<decltype(gInitialize)>("_ZN7UEngine28InitializeAudioDeviceManagerEv");
    gMainDevice = Symbol<decltype(gMainDevice)>("_ZN7UEngine18GetMainAudioDeviceEv");
    gModules = Symbol<decltype(gModules)>("_ZN14FModuleManager3GetEv");
    gLoadModule = Symbol<decltype(gLoadModule)>("_ZN14FModuleManager10LoadModuleE5FNameb");
    gName = Symbol<decltype(gName)>("_ZN5FNameC1EPKc9EFindName");
    gSetMixerEnabled = Symbol<decltype(gSetMixerEnabled)>("_ZN14UAudioSettings20SetAudioMixerEnabledEb");
    gFreeSound = Symbol<decltype(gFreeSound)>("_ZN10USoundWave13FreeResourcesEv");
    gSetWorldDevice = Symbol<decltype(gSetWorldDevice)>("_ZN6UWorld20SetAudioDeviceHandleEj");
    gUserSettings = Symbol<decltype(gUserSettings)>("_ZN7UEngine19GetGameUserSettingsEv");
    gApplyVolume = Symbol<decltype(gApplyVolume)>("_ZN24UShooterGameUserSettings19ApplyVolumeSettingsEv");
    gNew = Symbol<decltype(gNew)>("_Znwm");
    void* createDevice = Symbol<void*>("_ZN19FAudioDeviceManager17CreateAudioDeviceEbRNS_25FCreateAudioDeviceResultsE");
    void* createStreamingBuffer = Symbol<void*>("_ZN5Audio12FMixerBuffer21CreateStreamingBufferEPNS_12FMixerDeviceEP10USoundWave");
    void* freeSource = Symbol<void*>("_ZN5Audio12FMixerSource13FreeResourcesEv");
    gWave = api->find_object("/Script/Engine.SoundWave");
    gWorld = api->find_object("/Script/Engine.World");
    if (!gEngine || !*gEngine || !gShutdown || !gInitialize || !gMainDevice || !gModules || !gLoadModule || !gName || !gSetMixerEnabled || !gFreeSound || !gSetWorldDevice ||
        !gUserSettings || !gApplyVolume || !gNew || !createDevice || !createStreamingBuffer || !freeSource || !gWave || !gWorld)
        return false;
    gCreateStreamingBuffer = reinterpret_cast<decltype(gCreateStreamingBuffer)>(api->inline_hook(createStreamingBuffer, reinterpret_cast<void*>(CreateStreamingBuffer)));
    gFreeSource = reinterpret_cast<decltype(gFreeSource)>(api->inline_hook(freeSource, reinterpret_cast<void*>(FreeSource)));
    if (!gCreateStreamingBuffer || !gFreeSource) return false;
    gCreateDevice = reinterpret_cast<decltype(gCreateDevice)>(api->inline_hook(createDevice, reinterpret_cast<void*>(CreateDevice)));
    if (!gCreateDevice) return false;
    api->on_tick(EveryFrame, nullptr);
    return true;
}

void Changed(bool on) { gWanted = on; }

}  // namespace

Tweak gAudioMixer{"audio_mixer", Install, false, Changed};
