#pragma once

#include <string>

#include <arkmod.h>

// A PNG or JPEG file as a texture, cut to `aspect` around its middle; null if there is none.
// The texture lives as long as something shows it.
UObject* LoadPicture(const std::string& path, float aspect);
