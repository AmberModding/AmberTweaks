# AmberTweaks

Performance mod for ARK: Survival Evolved Mobile 2.0.29. Gameplay stays the same.

Requires [AmberCore](https://github.com/AmberModding/AmberCore) 1.2 or newer.

## Settings

Tweaks are on by default and can be switched in MODS → Amber Tweaks or in `ArkMods/ambertweaks/config.ini`, without a restart unless noted.

| Key | Description |
|---|---|
| `fast_memory` | Memory allocations without a lock shared by all threads; arrays grow in place |
| `submit_thread` | Hands finished frames to the graphics driver on a separate thread |
| `draw_thread` | Makes the driver calls of every drawn object on that thread too (needs `submit_thread`) |
| `fast_wake` | Work is handed to the other cores (animation, particles) without needless thread wake-ups |
| `hidden_animation` | Creatures fully covered by the ground or a rock are not animated until they or their shadow can be seen |
| `far_movement` | Movement of creatures farther than 50 m is computed at fixed times, not more often the faster the game runs |
| `creature_rate` | Creatures farther than 10 m are computed about 30 times a second at any frame rate, with smooth movement in between; no effect at 30 FPS |
| `creature_bounds` | The size of an animated creature is measured on the other cores, together with its pose |
| `effect_zones` | Zones with their own colours and light that are too far away to matter are skipped without an exact check |
| `fast_ui` | Positions of interface elements are collected only when something needs them |
| `shadow_cache` | Far shadows are drawn again only when they have changed noticeably, not every frame |
| `audio_mixer` | Sound goes through the mixer of the engine: 32 sounds at once instead of 12, with direction and pitch. Switches in the main menu |
| `keep_effects` | Screen effects stay in memory instead of being loaded again and again during play |
| `foliage_draws` | Plants of one kind are set up for drawing once, not again for every group of them |
| `pipeline_cache` | Compiled shaders are kept between starts, so new things on screen cause fewer hitches |
| `smooth_cleanup` | Unused objects are deleted bit by bit, not all in one frame when a part of the map goes away |
| `hidden_objects` | Objects completely behind the ground or large rocks are not drawn |
| `static_batches` | Equal walls, floors and rocks near each other are drawn together |
| `shadow_gather` | The shadow filter reads four texture samples instead of nine, with the same result (after a restart) |
| `half_precision` | Lets the graphics chip use half precision for colours and lighting of materials (after a restart) |
| `solid_creatures` | Creatures without transparent places are drawn without the cut-out of transparent pixels (after a restart) |
| `map_select` | With map mods installed, single player asks for the map, and "Manage save data" shows the slots of each map |

## Map pictures

A map mod shows its own picture in the map menu by shipping it as `maps/<Name>.png` or `maps/<Name>.jpg` next to `mod.json`, where `<Name>` comes from the map file `M_<Name>.umap`.

Use 16:9, ideally 1024×576; other shapes are cropped around the middle. The limit is 2048×2048.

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
