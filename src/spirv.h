#pragma once

#include <cstdint>
#include <vector>

using Words = std::vector<uint32_t>;

// Rewrites of a compiled fragment shader. False = nothing to change, `code` stays as it was.

// The shadow filter reads 3x3 texels one by one: read them with four gathers.
bool GatherShadows(Words& code);

// Marks the colour math that is fine with half precision. The driver may use it, or not.
bool RelaxColors(Words& code);
