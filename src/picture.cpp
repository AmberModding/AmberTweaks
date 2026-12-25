#include "picture.h"

#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "tweak.h"

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#include "../third_party/stb_image.h"
#pragma clang diagnostic pop

namespace {

constexpr int kPlatformData = 0xF0;  // UTexture2D
constexpr int kMips = 0x10;          // FTexturePlatformData
constexpr int kBulkData = 0x8;       // FTexture2DMipMap
constexpr int kBgra = 2;             // PF_B8G8R8A8
constexpr int kMaxSize = 2048;

template <class T>
T& At(void* base, int offset) { return *reinterpret_cast<T*>(static_cast<char*>(base) + offset); }

}  // namespace

UObject* LoadPicture(const std::string& path, float aspect) {
    static auto create = Symbol<UObject* (*)(int, int, int)>("_ZN10UTexture2D15CreateTransientEii12EPixelFormat");
    static auto lock = Symbol<void* (*)(void*, uint32_t)>("_ZN16FUntypedBulkData4LockEj");
    static auto unlock = Symbol<void (*)(void*)>("_ZNK16FUntypedBulkData6UnlockEv");
    static auto update = Symbol<void (*)(UObject*)>("_ZN10UTexture2D14UpdateResourceEv");
    if (!create || !lock || !unlock || !update) return nullptr;

    std::unique_ptr<FILE, int (*)(FILE*)> file(std::fopen(path.c_str(), "rb"), std::fclose);
    if (!file) return nullptr;
    std::vector<uint8_t> data;
    uint8_t part[16384];
    for (size_t n; (n = std::fread(part, 1, sizeof part, file.get())) > 0;) data.insert(data.end(), part, part + n);

    int width = 0, height = 0, channels = 0;
    const int size = static_cast<int>(data.size());
    if (!stbi_info_from_memory(data.data(), size, &width, &height, &channels) || width > kMaxSize || height > kMaxSize) {
        api->log("ambertweaks: %s: not a PNG or JPEG of up to %d x %d", path.c_str(), kMaxSize, kMaxSize);
        return nullptr;
    }
    std::unique_ptr<stbi_uc, void (*)(void*)> pixels(stbi_load_from_memory(data.data(), size, &width, &height, &channels, 4), stbi_image_free);
    if (!pixels) return nullptr;

    int w = width, h = height;
    if (w > h * aspect) w = static_cast<int>(h * aspect);
    else h = static_cast<int>(w / aspect);
    if (w < 1 || h < 1) return nullptr;
    UObject* texture = create(w, h, kBgra);
    void* platform = texture ? At<void*>(texture, kPlatformData) : nullptr;
    if (!platform || At<int>(platform, kMips + 8) < 1) return nullptr;
    void* bulk = At<char**>(platform, kMips)[0] + kBulkData;
    auto* to = static_cast<uint8_t*>(lock(bulk, 2));
    for (int y = 0; to && y < h; ++y) {
        const uint8_t* from = pixels.get() + (((height - h) / 2 + y) * width + (width - w) / 2) * 4;
        for (int x = 0; x < w; ++x, from += 4, to += 4) {
            to[0] = from[2];
            to[1] = from[1];
            to[2] = from[0];
            to[3] = from[3];
        }
    }
    unlock(bulk);
    update(texture);
    return texture;
}
