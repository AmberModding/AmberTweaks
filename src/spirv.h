#pragma once

#include <cstdint>
#include <vector>

using Words = std::vector<uint32_t>;

// Rewrites of a compiled fragment shader. False = nothing to change, `code` stays as it was.

// The shadow filter reads 3x3 texels one by one: read them with four gathers.
bool GatherShadows(Words& code);

// Marks the colour math that is fine with half precision. The driver may use it, or not.
bool RelaxColors(Words& code);

// Where a shader finds a texture.
struct Slot {
    uint32_t set, binding;
};

// Removes the cut-out of transparent pixels when it depends on nothing but the alpha of one texture.
// The result is the same as long as that texture is opaque.
bool KeepPixels(Words& code, Slot& alpha);

// A vertex shader that reads the matrices of bones.
bool ReadsBones(const Words& code);
