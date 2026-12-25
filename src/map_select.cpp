// The menu knows one map for single player. With map mods installed, "single player" asks for the
// map first, and "manage save data" gets a tab for each map. A map of a mod is a file
// Content/Mods/<mod>/M_<Name>.umap; its saves go to the folder <Name>Local and its picture is
// maps/<Name>.png or .jpg in the folder of a mod.
#include <arkml_services.h>
#include <dirent.h>
#include <dlfcn.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "picture.h"
#include "tweak.h"

namespace {

using Wide = std::wstring;

const Wide kIsland = L"/Game/Maps/TheIslandSubMapsMobile/M_TheIsland";
const Wide kIslandSave = L"SavedArksLocal/M_TheIsland", kIslandProfile = L"SavedArksLocal/LocalPlayer";
const char kSinglePlayer[] = "BndEvt__SP_K2Node_ComponentBoundEvent_75_OnButtonClickedEvent__DelegateSignature";
const char kBack[] = "BndEvt__BACK_K2Node_ComponentBoundEvent_35_OnButtonClickedEvent__DelegateSignature";
const char kManageSaves[] = "BndEvt__ManageData_K2Node_ComponentBoundEvent_53_OnButtonClickedEvent__DelegateSignature";
const char kClick[] = "ForceLayoutPrepass";  // a function every widget has: the buttons made here call it

constexpr int kUrl = 1216;       // UShooterGameInstance: the address to travel to
constexpr int kSlot = 1608;      // UUI_SaveBackup: the slot asked about

// The parts of the menu the cards and the tabs are in are always this big.
constexpr float kSelectWidth = 1600, kSavesWidth = 1200;
constexpr float kCardWidth = 620, kCardHeight = 530, kCardGap = 30, kFrame = 16;
constexpr float kPictureWidth = kCardWidth - 2 * kFrame, kPictureHeight = kPictureWidth * 9 / 16;
constexpr float kTabWidth = 240, kTabHeight = 75;

struct Map {
    Wide path, name;  // "/Game/Mods/Center/M_TheCenter", "TheCenter"
    std::string title;
};

// FString. The destructor makes the compiler return it the way the engine does.
struct String {
    wchar_t* data;
    int num, max;
    ~String() {}
    Wide Text() const { return num > 1 ? Wide(data, num - 1) : Wide(); }
};
struct Strings { String* data; int num, max; };
struct Delegate { int object[2]; uint64_t function; };
struct Delegates { Delegate* data; int num, max; };

void* (*gMalloc)(size_t, uint32_t);
void (*gFree)(void*);
UObject* (*gConstruct)(UObject*, UObject*, uint64_t, int, int, UObject*, bool, void*, bool);
UObject* (*gTransientPackage)();
void* (*gSetWeak)(void*, const UObject*);
void* (*gFiles)();
void (*gFindFiles)(void*, Strings*, const wchar_t*, const wchar_t*, bool, bool, bool);
int64_t (*gFileSize)(void*, const wchar_t*);
bool (*gDelete)(void*, const wchar_t*, bool, bool, bool);
bool (*gMove)(void*, const wchar_t*, const wchar_t*, bool, bool, bool, bool);
String (*gContentDir)();
String (*gSavedDir)();
void (*gRefreshSlots)(UObject*);
void (*gReady)(UObject*);

void (*gTravel)(char*);
String (*gSavePath)(const String&);
String (*gProfilePath)(const String&);
bool (*gHasSave)();
void (*gDeleteSlot)(UObject*);

std::vector<Map> gMaps;
size_t gPlay, gSlots;  // the map to start, the map whose slots are shown; 0 = The Island
UObject *gSelect, *gCardPanel, *gSaves, *gTabBar;
std::vector<UObject*> gCards, gTabs;

// ---------------------------------------------------------------- strings and files
void Assign(String& s, const Wide& text) {
    if (s.data) gFree(s.data);
    s.num = s.max = static_cast<int>(text.size()) + 1;
    s.data = static_cast<wchar_t*>(gMalloc(s.num * sizeof(wchar_t), 0));
    std::memcpy(s.data, text.c_str(), s.num * sizeof(wchar_t));
}

Wide Take(const String& s) {
    Wide text = s.Text();
    if (s.data) gFree(s.data);
    return text;
}

void Replace(String& s, const Wide& from, const Wide& to) {
    Wide text = s.Text();
    const size_t at = text.rfind(from);
    if (at != Wide::npos) Assign(s, text.replace(at, from.size(), to));
}

Wide SavedDir() {
    Wide dir = Take(gSavedDir());
    return dir.empty() || dir.back() == L'/' ? dir : dir + L'/';
}

Wide SaveOf(const Map& m) { return m.name + L"Local/M_" + m.name; }
Wide ProfileOf(const Map& m) { return m.name + L"Local/LocalPlayer"; }
Wide ExploredOf(const Map& m) { return m.name + L"_Local.arkprofile"; }

bool SaveExists(size_t map) {
    if (map == 0) return gHasSave();
    const Wide save = SavedDir() + SaveOf(gMaps[map]);
    return gFileSize(gFiles(), (save + L".ark").c_str()) > 1024 ||
           gFileSize(gFiles(), (save + L"_PreviousSave.bak").c_str()) > 1024;
}

void FindMaps() {
    const Wide play = gPlay < gMaps.size() ? gMaps[gPlay].name : L"", slots = gSlots < gMaps.size() ? gMaps[gSlots].name : L"";
    gMaps = {{kIsland, L"TheIsland", "The Island"}};
    Strings found{};
    gFindFiles(gFiles(), &found, (Take(gContentDir()) + L"Mods").c_str(), L"M_*.umap", true, false, true);
    for (int i = 0; i < found.num; ++i) {
        const Wide file = Take(found.data[i]);
        const size_t at = file.find(L"Content/"), slash = file.rfind(L'/');
        if (at == Wide::npos || slash == Wide::npos || file.size() < slash + 9) continue;
        Map m;
        m.path = L"/Game/" + file.substr(at + 8, file.size() - 5 - (at + 8));
        m.name = file.substr(slash + 3, file.size() - 5 - (slash + 3));
        if (std::any_of(gMaps.begin(), gMaps.end(), [&](const Map& x) { return x.name == m.name; })) continue;
        for (size_t c = 0; c < m.name.size(); ++c) {
            if (c && m.name[c] >= 'A' && m.name[c] <= 'Z' && m.name[c - 1] >= 'a') m.title += ' ';
            m.title += m.name[c] == '_' ? ' ' : static_cast<char>(m.name[c]);
        }
        gMaps.push_back(m);
    }
    if (found.data) gFree(found.data);
    std::sort(gMaps.begin() + 1, gMaps.end(), [](const Map& a, const Map& b) { return a.name < b.name; });
    const auto index = [](const Wide& name) -> size_t {
        for (size_t i = 0; i < gMaps.size(); ++i) if (gMaps[i].name == name) return i;
        return 0;
    };
    gPlay = index(play);
    gSlots = index(slots);
}

// ---------------------------------------------------------------- widgets
template <class T>
T& Field(UObject* o, const char* name) {
    static T none;
    const int at = o ? api->property_offset(o, name) : -1;
    if (at >= 0) return *reinterpret_cast<T*>(reinterpret_cast<char*>(o) + at);
    none = T{};
    return none;
}

// Calls a function with at most one argument; what it returns follows the argument.
UObject* Call(UObject* o, const char* name, const void* arg = nullptr, size_t size = 0) {
    UObject* f = o ? api->find_function(o, name) : nullptr;
    alignas(16) char params[256] = {};
    if (!f || api->params_size(f) > static_cast<int>(sizeof params)) return nullptr;
    if (size) std::memcpy(params, arg, size);
    api->process_event(o, f, params);
    const int ret = api->property_offset(f, "ReturnValue");
    UObject* result = nullptr;
    if (ret >= 0) std::memcpy(&result, params + ret, std::min<size_t>(sizeof result, api->params_size(f) - ret));
    return result;
}

template <class T>
UObject* Call(UObject* o, const char* name, const T& arg) { return Call(o, name, &arg, sizeof arg); }

UObject* Parent(UObject* w) { return Call(w, "GetParent"); }
UObject* Content(UObject* w) { return Call(w, "GetContent"); }
int Children(UObject* w) { return static_cast<int>(reinterpret_cast<intptr_t>(Call(w, "GetChildrenCount"))); }
UObject* Child(UObject* w, int i) { return Call(w, "GetChildAt", i); }
void Show(UObject* w, bool on) { Call(w, "SetVisibility", static_cast<uint8_t>(on ? 0 : 2)); }

bool Is(UObject* w, const char* type) {
    char name[64] = "";
    return w && api->object_name(api->object_class(w), name, sizeof name) && !std::strcmp(name, type);
}

// A widget that looks like `like`, outside of its tree and without its handlers.
UObject* Copy(UObject* like) {
    UObject* w = gConstruct(api->object_class(like), gTransientPackage(), 0, 0x40, 0, like, false, nullptr, false);
    Field<UObject*>(w, "Slot") = nullptr;
    for (const char* list : {"Slots", "OnClicked", "OnPressed", "OnReleased", "OnHovered", "OnUnhovered", "OnClickedObject"})
        if (api->property_offset(w, list) >= 0) Field<Delegates>(w, list) = {};
    return w;
}

UObject* Panel(UObject* like) {
    return gConstruct(api->object_class(like), gTransientPackage(), 0, 0x40, 0, nullptr, false, nullptr, false);
}

UObject* New(const char* path) {
    UObject* type = api->find_object(path);
    return type ? gConstruct(type, gTransientPackage(), 0, 0x40, 0, nullptr, false, nullptr, false) : nullptr;
}

// Puts a widget into a canvas; the numbers are parts of its size.
void Place(UObject* canvas, UObject* w, float left, float top, float right, float bottom) {
    const float layout[10] = {0, 0, 0, 0, left, top, right, bottom, 0, 0};
    Call(Call(canvas, "AddChild", w), "SetLayout", layout);
}

// The same with a place and a size in units.
void PlaceAt(UObject* canvas, UObject* w, float x, float y, float width, float height) {
    const float layout[10] = {x, y, width, height, 0, 0, 0, 0, 0, 0};
    Call(Call(canvas, "AddChild", w), "SetLayout", layout);
}

// A row that can be dragged sideways. Not ScrollBoxAutoSize: that one moves its content up and down
// whatever its orientation is.
UObject* Row(UObject* canvas, float width, float height) {
    UObject *row = New("/Script/UMG.ScrollBox"), *size = New("/Script/UMG.SizeBox");
    if (!row || !size) return nullptr;
    Field<uint8_t>(row, "Orientation") = 0;
    Field<uint8_t>(row, "ScrollBarVisibility") = 1;
    Field<int>(row, "NumWidgetsBeforeWrapping") = 0;  // 1 gives every child the size WidgetSize, which is zero
    for (int i = 0; i < 4; ++i) (&Field<uint8_t>(row, "WidgetStyle"))[8 + i * 0x78 + 0x48] = 0;  // no shadows at the ends
    Call(size, "SetWidthOverride", width);
    Call(size, "SetHeightOverride", height);
    Call(size, "AddChild", canvas);
    Call(row, "AddChild", size);
    return row;
}

void Paint(UObject* text, float r, float g, float b) {
    static const int at = api->property_offset(api->find_object("/Script/SlateCore.SlateColor"), "SpecifiedColor");
    if (at < 0) return;
    char color[40] = {};
    const float rgba[4] = {r, g, b, 1};
    std::memcpy(color + at, rgba, sizeof rgba);
    Call(text, "SetColorAndOpacity", color);
}

std::string Translate(const char* text) {
    static Dl_info self{};
    if (!self.dli_fbase) dladdr(reinterpret_cast<void*>(&Translate), &self);
    auto* s = static_cast<const ArkI18nService*>(api->get_service("arkml.i18n"));
    return s && s->version >= 1 ? s->tr(text, self.dli_fbase) : text;
}

UObject* Text(UObject* like, const std::string& text) {
    UObject* w = Copy(like);
    ArkText t{};
    api->make_text(text.c_str(), &t);
    Call(w, "SetText", t);
    return w;
}

// `like` is a button of the game with a text in a scale box.
UObject* ScaledText(UObject* like, const std::string& text) {
    UObject* box = Copy(Content(like));
    Call(box, "AddChild", Text(Content(Content(like)), text));
    return box;
}

void Fill(UObject* slot) {
    Call(slot, "SetHorizontalAlignment", uint8_t(0));
    Call(slot, "SetVerticalAlignment", uint8_t(0));
}

UObject* Button(UObject* like) {
    UObject* b = Copy(like);
    auto* d = static_cast<Delegate*>(gMalloc(sizeof(Delegate), 0));
    gSetWeak(d->object, b);
    std::memcpy(&d->function, reinterpret_cast<char*>(api->find_function(b, kClick)) + 24, 8);  // its name
    Field<Delegates>(b, "OnClicked") = {d, 1, 1};
    Field<uint8_t>(b, "TouchMethod") = 1;  // a tap; a drag moves the row
    return b;
}

// ---------------------------------------------------------------- "select play mode"
UObject* FindPicture(const Map& m) {
    const std::string own = api->mod_dir(), mods = api->mods_dir;
    std::vector<std::string> folders;
    if (DIR* dir = opendir(mods.c_str())) {
        while (dirent* e = readdir(dir)) if (e->d_name[0] != '.') folders.push_back(mods + "/" + e->d_name);
        closedir(dir);
    }
    std::sort(folders.begin(), folders.end());
    folders.push_back(own);  // last, so that any mod can replace a picture
    const std::string file = "/maps/" + std::string(m.name.begin(), m.name.end());
    for (const std::string& folder : folders) {
        if (folder == own && &folder != &folders.back()) continue;
        for (const char* type : {".png", ".jpg"})
            if (UObject* t = LoadPicture(folder + file + type, 16.f / 9)) return t;
    }
    return nullptr;
}

UObject* Card(UObject* frame, UObject* label, UObject* canvas, const Map& m, bool saved) {
    UObject *card = Button(frame), *face = Panel(canvas), *picture = New("/Script/UMG.Image");
    Fill(Call(card, "AddChild", face));
    if (UObject* texture = FindPicture(m)) {
        Call(picture, "SetBrushFromTexture", texture);
    } else {
        const float dark[4] = {0.01f, 0.05f, 0.07f, 1};
        Call(picture, "SetColorAndOpacity", dark);
    }
    Call(picture, "SetVisibility", uint8_t(3));
    // The button has a border of its own, so everything is placed in parts of what is left.
    const float bottom = kPictureHeight / (kCardHeight - 2 * kFrame);
    Place(face, picture, 0, 0, 1, bottom);
    Place(face, ScaledText(label, m.title), 0.04f, bottom + 0.03f, 0.96f, bottom + 0.18f);
    UObject* status = ScaledText(label, Translate(saved ? "CONTINUE" : "NEW GAME"));
    if (saved) Paint(Content(status), 0.19f, 0.78f, 1);
    else Paint(Content(status), 0.55f, 0.65f, 0.7f);
    Place(face, status, 0.2f, bottom + 0.2f, 0.8f, bottom + 0.29f);
    return card;
}

void CloseCards() {
    if (gCardPanel) Call(gCardPanel, "RemoveFromParent");
    gCardPanel = nullptr;
    gCards.clear();
    Show(Field<UObject*>(gSelect, "TypeSelect"), true);
}

bool OpenCards() {
    UObject* modes = Field<UObject*>(gSelect, "TypeSelect");
    UObject* card = Field<UObject*>(gSelect, "SP");
    UObject* label = Field<UObject*>(gSelect, "ManageData");
    UObject* screen = Parent(modes);
    if (!card || !screen || !Is(Content(Content(label)), "TextBlock")) return false;

    gCards.clear();
    gCardPanel = Panel(modes);
    for (int i = 0; i < Children(modes); ++i) {
        if (!Is(Child(modes, i), "TextBlock")) continue;
        Place(gCardPanel, Text(Child(modes, i), Translate("SELECT MAP")), 0, 0.075f, 1, 0.2f);
        break;
    }
    const float all = gMaps.size() * (kCardWidth + kCardGap) + kCardGap, width = std::min(all, kSelectWidth);
    UObject *cards = Panel(modes), *row = Row(cards, all, kCardHeight);
    if (!row) return false;
    for (size_t i = 0; i < gMaps.size(); ++i) {
        UObject* b = Card(card, label, modes, gMaps[i], SaveExists(i));
        PlaceAt(cards, b, kCardGap + i * (kCardWidth + kCardGap), 0, kCardWidth, kCardHeight);
        gCards.push_back(b);
    }
    PlaceAt(gCardPanel, row, (kSelectWidth - width) / 2, 190, width, kCardHeight);
    Place(screen, gCardPanel, 0, 0, 1, 1);
    Show(modes, false);
    return true;
}

int SinglePlayer(ArkHookCtx* c) {
    gPlay = 0;
    if (!gMapSelect.on) return 1;
    FindMaps();
    gPlay = 0;
    gSelect = c->self;
    return gMaps.size() > 1 && OpenCards() ? 0 : 1;
}

int Back(ArkHookCtx* c) {
    gPlay = 0;
    UObject* screen = Parent(Field<UObject*>(c->self, "TypeSelect"));
    if (!gCardPanel || !screen || Child(screen, Children(screen) - 1) != gCardPanel) return 1;
    CloseCards();
    return 0;
}

// ---------------------------------------------------------------- "manage save data"
void ShowSlots() {
    // The cloud holds one save without a map: it belongs to The Island.
    if (gSlots) Call(Field<UObject*>(gSaves, "ManageSaveEntry4"), "SetVisibility", uint8_t(1));
    for (size_t i = 0; i < gTabs.size(); ++i) {
        const float light = i == gSlots ? 1 : 0.35f, color[4] = {light, light, light, 1};
        Call(gTabs[i], "SetBackgroundColor", color);
    }
}

void SavesOpened(ArkHookCtx* c) {
    if (!gMapSelect.on || gMaps.size() < 2) return;
    UObject* exit = Field<UObject*>(c->self, "ExitButton");
    UObject* screen = Parent(exit);
    if (!screen || !Is(Content(Content(exit)), "TextBlock")) return;
    gSaves = c->self;
    if (!gTabBar || Child(screen, Children(screen) - 1) != gTabBar) {
        // To the right of the exit button; the row moves when the tabs do not fit.
        const float all = gMaps.size() * kTabWidth, space = kSavesWidth * 0.62f, width = std::min(all, space);
        UObject* tabs = Panel(screen);
        gTabBar = Row(tabs, all, kTabHeight);
        gTabs.clear();
        if (!gTabBar) return;
        for (size_t i = 0; i < gMaps.size(); ++i) {
            UObject* b = Button(exit);
            Call(b, "AddChild", ScaledText(exit, gMaps[i].title));
            PlaceAt(tabs, b, i * kTabWidth + 5, 0, kTabWidth - 10, kTabHeight);
            gTabs.push_back(b);
        }
        PlaceAt(screen, gTabBar, kSavesWidth * 0.36f + (space - width) / 2, 812, width, kTabHeight);
    }
    ShowSlots();
}

int ManageSaves(ArkHookCtx*) {
    if (gMapSelect.on) FindMaps();
    gTabBar = nullptr;
    gTabs.clear();
    return 1;
}

void SlotsReady(ArkHookCtx* c) {
    if (c->self == gSaves && !gTabs.empty()) ShowSlots();
}

int Clicked(ArkHookCtx* c) {
    const auto card = std::find(gCards.begin(), gCards.end(), c->self);
    if (card != gCards.end()) {
        gPlay = card - gCards.begin();
        CloseCards();
        // Goes on as the game does: loads the save, or asks for the mode and the difficulty.
        if (UObject* f = api->find_function(gSelect, kSinglePlayer)) api->process_event(gSelect, f, nullptr);
        return 0;
    }
    const auto tab = std::find(gTabs.begin(), gTabs.end(), c->self);
    if (tab == gTabs.end()) return 1;
    gSlots = tab - gTabs.begin();
    gRefreshSlots(gSaves);
    gReady(gSaves);
    return 0;
}

// ---------------------------------------------------------------- the game's side
void Travel(char* game) {
    String& url = *reinterpret_cast<String*>(game + kUrl);
    const Wide text = url.Text();
    if (gPlay && gPlay < gMaps.size() && text.compare(0, kIsland.size(), kIsland) == 0 &&
        (text.size() == kIsland.size() || text[kIsland.size()] == L'?')) {
        const Map& m = gMaps[gPlay];
        Assign(url, m.path + text.substr(kIsland.size()) + L"?AltSaveDirectoryName=" + m.name);
        api->log("ambertweaks: single player on %s", m.title.c_str());
    }
    gPlay = 0;
    gCardPanel = nullptr;
    gTabBar = nullptr;
    gCards.clear();
    gTabs.clear();
    gTravel(game);
}

bool HasSave() { return gPlay && gPlay < gMaps.size() ? SaveExists(gPlay) : gHasSave(); }

String SavePath(const String& extension) {
    String path = gSavePath(extension);
    if (gSlots) Replace(path, kIslandSave, SaveOf(gMaps[gSlots]));
    return path;
}

String ProfilePath(const String& extension) {
    String path = gProfilePath(extension);
    if (gSlots) Replace(path, kIslandProfile, ProfileOf(gMaps[gSlots]));
    return path;
}

// Deleting the main save of The Island also deletes the explored parts of all maps and restarts the
// tutorial. Here every map loses only its own files.
void DeleteSlot(UObject* saves) {
    const int slot = *reinterpret_cast<int*>(reinterpret_cast<char*>(saves) + kSlot);
    if (slot != 0 || gMaps.size() < 2) return gDeleteSlot(saves);
    void* files = gFiles();
    const Wide saved = SavedDir(), explored = saved + L"LocalProfiles/";
    if (gSlots) {
        const Map& m = gMaps[gSlots];
        for (const Wide& file : {saved + SaveOf(m) + L".ark", saved + SaveOf(m) + L"_PreviousSave.bak",
                                 saved + ProfileOf(m) + L".arkprofile", saved + ProfileOf(m) + L".profilebak",
                                 explored + ExploredOf(m)})
            if (gFileSize(files, file.c_str()) >= 0) gDelete(files, file.c_str(), false, true, false);
        gRefreshSlots(saves);
        return gReady(saves);
    }
    const auto move = [&](const Wide& from, const Wide& to) {
        for (size_t i = 1; i < gMaps.size(); ++i) {
            const Wide file = from + ExploredOf(gMaps[i]);
            if (gFileSize(files, file.c_str()) >= 0) gMove(files, (to + ExploredOf(gMaps[i])).c_str(), file.c_str(), true, true, false, false);
        }
    };
    move(explored, saved);
    gDeleteSlot(saves);
    move(saved, explored);
}

template <class T>
bool Find(T& f, const char* name) { return (f = Symbol<T>(name)) != nullptr; }

template <class T>
bool Hook(T& original, const char* name, T replacement) {
    void* target = Symbol<void*>(name);
    return target && (original = reinterpret_cast<T>(api->inline_hook(target, reinterpret_cast<void*>(replacement))));
}

bool Watch(const std::string& function, ArkPreHook before, ArkPostHook after) {
    return api->hook_function(function.c_str(), before, after, nullptr) == 0;
}

bool Install() {
    return Find(gMalloc, "_ZN7FMemory6MallocEyj") && Find(gFree, "_ZN7FMemory4FreeEPv") &&
           Find(gConstruct, "_Z30StaticConstructObject_InternalP6UClassP7UObject5FName12EObjectFlags20EInternalObjectFlagsS2_bP22FObjectInstancingGraphb") &&
           Find(gTransientPackage, "_Z19GetTransientPackagev") && Find(gSetWeak, "_ZN14FWeakObjectPtraSEPK7UObject") &&
           Find(gFiles, "_ZN12IFileManager3GetEv") &&
           Find(gFindFiles, "_ZN19FFileManagerGeneric18FindFilesRecursiveER6TArrayI7FString17FDefaultAllocatorEPKwS6_bbb") &&
           Find(gFileSize, "_ZN19FFileManagerGeneric8FileSizeEPKw") && Find(gDelete, "_ZN19FFileManagerGeneric6DeleteEPKwbbb") &&
           Find(gMove, "_ZN19FFileManagerGeneric4MoveEPKwS1_bbbb") && Find(gContentDir, "_ZN6FPaths14GameContentDirEv") &&
           Find(gSavedDir, "_ZN6FPaths12GameSavedDirEv") && Find(gRefreshSlots, "_ZN14UUI_SaveBackup17RefreshLocalInfosEv") &&
           Find(gReady, "_ZN14UUI_SaveBackup5ReadyEv") &&
           Hook(gTravel, "_ZN20UShooterGameInstance30FinishJoiningLastSuccessfulURLEv", Travel) &&
           Hook(gHasSave, "_ZN14UPrimalGlobals19HasSinglePlayerSaveEv", HasSave) &&
           Hook(gSavePath, "_ZN14UUI_SaveBackup11GetSavePathERK7FString", SavePath) &&
           Hook(gProfilePath, "_ZN14UUI_SaveBackup14GetProfilePathERK7FString", ProfilePath) &&
           Hook(gDeleteSlot, "_ZN14UUI_SaveBackup20PerformCurrentDeleteEv", DeleteSlot) &&
           Watch(std::string("GameSelect_C.") + kSinglePlayer, SinglePlayer, nullptr) &&
           Watch(std::string("GameSelect_C.") + kBack, Back, nullptr) &&
           Watch(std::string("GameSelect_C.") + kManageSaves, ManageSaves, nullptr) &&
           Watch("SaveBackupUI_C.Construct", nullptr, SavesOpened) && Watch("SaveBackupUI_C.Ready", nullptr, SlotsReady) &&
           Watch(std::string("Widget.") + kClick, Clicked, nullptr);
}

void Changed(bool on) {
    if (!on) gPlay = gSlots = 0;
}

}  // namespace

Tweak gMapSelect{"map_select", Install, false, Changed};
