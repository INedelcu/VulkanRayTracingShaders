#pragma once

#include <cstdint>
#include <vector>

// A decoded high dynamic range image: linear RGBA, interleaved, top row first.
struct HdrImage
{
    uint32_t           width  = 0;
    uint32_t           height = 0;
    std::vector<float> rgba;              // width * height * 4

    bool IsValid() const { return width != 0 && height != 0 && rgba.size() == (size_t)width * height * 4; }
};

// Reads an .exr from the textures folder next to the executable, through tinyexr: every compression and channel
// layout it supports is read. The image comes back empty when the file can't be read, with the reason on the debug
// output.
bool LoadExr(const char* name, HdrImage& image);
