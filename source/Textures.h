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

// The one bright light a captured sky holds, measured off the map and taken out of it so the renderer can sample it
// with shadow rays instead.
struct EnvironmentSun
{
    // What the renderer lit the scene with before any map was read. A map that holds a sun replaces both, and one
    // that does not keeps them, so a dim or sunless sky is still lit rather than nearly black.
    Vec3 direction = Normalize(Vec3{ -0.45f, 0.75f, 0.42f }); // toward the sun
    Vec3 color     = { 2.2f, 2.1f, 1.9f };                    // irradiance over pi: what a white surface facing it reflects
};

// Luminance above which a panorama texel counts as part of the sun. The brightest clouds in the maps in the textures
// folder reach about 8 and the sun's core 75000, so anything in between separates the two.
static const float kSunLuminanceThreshold = 20.0f;

// Loads an environment map from an .exr in the textures folder as a six layer cube image in half precision, ready
// for a sampled image descriptor, and reports the sun it took out of it. Both of the shapes an environment map comes
// in are read: six square faces in a strip, across or down, in the order +X, -X, +Y, -Y, +Z, -Z, and a 2:1
// equirectangular panorama, which is projected onto the faces here. faceSize is what a panorama is projected to, and
// 0 picks a quarter of its width, about its own resolution; a strip keeps the size it already has. The returned
// image is empty when the file can't be read, with the reason on the debug output.
Image LoadEnvironmentCubemap(const char* name, EnvironmentSun& sun, uint32_t faceSize = 0);

// Measures the sun of a panorama, the texels above threshold within ten degrees of the brightest one, and paints it
// out with the sky around it. False when the map holds no sun, which leaves the panorama untouched.
bool ExtractSun(HdrImage& panorama, float threshold, EnvironmentSun& sun);

// The sky gradient the miss shader used to compute per ray, baked into a small cubemap: what the renderer binds
// when there is no environment file to read, so the shader always has a cube to sample.
Image CreateProceduralSkyCubemap();
