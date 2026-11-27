#pragma once

#include "Exr.h"
#include "MathUtils.h"
#include "VulkanImages.h"

// Uploads 8 bit RGBA pixels as an sRGB texture in VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, ready for a sampled image
// descriptor in the resource heap. One mip level: a ray has no neighbors to take derivatives from, so the shaders
// sample level 0 and nothing below it would be chosen.
Image CreateTexture(const void* rgba, VkExtent2D extent, const char* name);

// The same, from a file in the textures folder next to the executable. Any format Windows Imaging Component reads
// (.png, .jpg, .bmp, .tif, ...) works, whatever its bit depth or channels: it is converted to 8 bit RGBA on the way
// in. The returned image is empty when the file can't be read.
Image LoadTexture(const char* name);

// A 1x1 opaque white texture, what a material samples where it has no texture of its own: a shader can then multiply
// by it unconditionally instead of branching on whether one is bound.
Image CreateWhiteTexture();

// The sun of an environment map, sampled with shadow rays rather than found by chance in the map.
struct EnvironmentSun
{
    // The defaults stand in for a map that holds no sun, so a dim or sunless sky is still lit.
    Vec3 direction = Normalize(Vec3{ -0.45f, 0.75f, 0.42f }); // toward the sun
    Vec3 color     = { 2.2f, 2.1f, 1.9f };                    // irradiance over pi: what a white surface facing it reflects
};

// Luminance that separates sun from sky: the brightest clouds in these maps reach about 8, the sun's core 75000.
static const float kSunLuminanceThreshold = 20.0f;

// An .exr environment map as a six layer RGBA16F cube image, and the sun taken out of it. Reads six square faces in
// a strip, across or down, in the order +X, -X, +Y, -Y, +Z, -Z, and 2:1 equirectangular panoramas, which are
// projected onto the faces. faceSize applies to a panorama; 0 picks a quarter of its width. Empty on failure.
Image LoadEnvironmentCubemap(const char* name, EnvironmentSun& sun, uint32_t faceSize = 0);

// The sun of a panorama: the texels above threshold within ten degrees of the brightest one, integrated into an
// irradiance and a direction, then painted over with the sky around them. False when the map holds no sun.
bool ExtractSun(HdrImage& panorama, float threshold, EnvironmentSun& sun);

// A sky gradient baked into a small cubemap, so the shader has a cube to sample when no map loads.
Image CreateProceduralSkyCubemap();
