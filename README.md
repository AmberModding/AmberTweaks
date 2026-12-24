# AmberTweaks

Performance mod for ARK: Survival Evolved Mobile 2.0.29. Gameplay stays the same.

Requires [AmberCore](https://github.com/AmberModding/AmberCore) 1.2 or newer.

## Settings

Tweaks are on by default and can be switched in MODS → Amber Tweaks or in `ArkMods/ambertweaks/config.ini`, without a restart.

| Key | Description |
|---|---|
| `fast_memory` | Memory allocations without a lock shared by all threads; arrays grow in place |
| `submit_thread` | Hands finished frames to the graphics driver on a separate thread |
| `draw_thread` | Makes the driver calls of every drawn object on that thread too (needs `submit_thread`) |

## Building

Requires CMake 3.18+, Ninja and Android NDK r27.

```sh
git clone --recursive https://github.com/AmberModding/AmberTweaks.git
cd AmberTweaks
cmake -B build -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-24 -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

## License

[GPL-3.0](LICENSE)
