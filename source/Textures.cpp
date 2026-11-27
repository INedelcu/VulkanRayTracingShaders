#include "Textures.h"
#include "Exr.h"
#include "MathUtils.h"
#include "VulkanBuffers.h"

#include <wincodec.h>

#include <cmath>
#include <cstring>
#include <immintrin.h>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace
{
// Releases its interface when it goes out of scope, so the decoding below can return early without leaking. Each one
// is filled once, by the call that takes its address.
template<typename T>
class ComPtr
{
public:
    ComPtr() = default;
    ~ComPtr() { if (m_Pointer != nullptr) m_Pointer->Release(); }

    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;

    T** operator&() { return &m_Pointer; }
    T*  operator->() const { return m_Pointer; }
    T*  Get() const { return m_Pointer; }

private:
    T* m_Pointer = nullptr;
};

void ReportError(const char* name, const char* what)
{
    char message[512];
    _snprintf_s(message, _TRUNCATE, "%s: %s\n", name, what);
    OutputDebugString(message);
}

bool InitializeCom()
{
    static const HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    return SUCCEEDED(result) || result == RPC_E_CHANGED_MODE;
}

std::wstring TexturePath(const char* name)
{
    char exePath[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exePath, MAX_PATH);

    const std::string directory = exePath;
    const std::string path      = directory.substr(0, directory.find_last_of('\\') + 1) + "textures\\" + name;
    const int         length    = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);

    if (length <= 0)
        return {};

    std::wstring wide((size_t)length - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wide.data(), length);

    return wide;
}

bool DecodeImageFile(const char* name, std::vector<uint8_t>& rgba, VkExtent2D& extent)
{
    if (!InitializeCom())
    {
        ReportError(name, "couldn't initialize COM, which the image decoding needs.");
        return false;
    }

    ComPtr<IWICImagingFactory> factory;

    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory, (void**)&factory)))
    {
        ReportError(name, "couldn't create the Windows Imaging Component factory.");
        return false;
    }

    const std::wstring path = TexturePath(name);

    ComPtr<IWICBitmapDecoder> decoder;

    if (FAILED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)))
    {
        ReportError(name, "couldn't open the file in the textures folder, or no codec reads it.");
        return false;
    }

    ComPtr<IWICBitmapFrameDecode> frame;

    if (FAILED(decoder->GetFrame(0, &frame)))
    {
        ReportError(name, "the file has no first frame to read.");
        return false;
    }

    ComPtr<IWICBitmapSource> converted;

    if (FAILED(WICConvertBitmapSource(GUID_WICPixelFormat32bppRGBA, frame.Get(), &converted)))
    {
        ReportError(name, "the pixels couldn't be converted to 8 bit RGBA.");
        return false;
    }

    UINT width = 0;
    UINT height = 0;

    if (FAILED(converted->GetSize(&width, &height)) || width == 0 || height == 0)
    {
        ReportError(name, "the image has no size.");
        return false;
    }

    const UINT stride = width * 4;

    rgba.resize((size_t)stride * height);

    if (FAILED(converted->CopyPixels(nullptr, stride, (UINT)rgba.size(), rgba.data())))
    {
        ReportError(name, "the pixels couldn't be read.");
        return false;
    }

    extent = { width, height };

    return true;
}
}

Image CreateTexture(const void* rgba, VkExtent2D extent, const char* name)
{
    const VkDeviceSize size = (VkDeviceSize)extent.width * extent.height * 4;

    Image image = CreateImage(extent, VK_FORMAT_R8G8B8A8_SRGB, 1, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, name);

    if (image.image == VK_NULL_HANDLE)
        return {};

    Buffer staging = CreateBuffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, "Texture staging");

    if (staging.mapped == nullptr)
    {
        DestroyBuffer(staging);
        DestroyImage(image);
        return {};
    }

    memcpy(staging.mapped, rgba, (size_t)size);

    VkCommandBuffer commandBuffer = BeginOneTimeCommands();

    TransitionImage(commandBuffer, image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                    VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, 1);

    VkBufferImageCopy region = {};
    region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.imageExtent = { extent.width, extent.height, 1 };

    vkCmdCopyBufferToImage(commandBuffer, staging.buffer, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    // From here the hit shaders only sample it, and nothing writes it again.
    TransitionImage(commandBuffer, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, 1);

    EndOneTimeCommands(commandBuffer);

    DestroyBuffer(staging);

    return image;
}

Image LoadTexture(const char* name)
{
    std::vector<uint8_t> rgba;
    VkExtent2D           extent = {};

    if (!DecodeImageFile(name, rgba, extent))
        return {};

    return CreateTexture(rgba.data(), extent, name);
}

Image CreateWhiteTexture()
{
    const uint8_t white[4] = { 255, 255, 255, 255 };

    return CreateTexture(white, { 1, 1 }, "White");
}

// ---------------------------------------------------------------------------------------------------------------
// Environment cubemaps. An .exr in the textures folder is read in one of two layouts and ends up as a cube either
// way, so the shader only ever samples a cube: six square faces in a strip, which is how the maps exported from
// Unity are stored, or an equirectangular panorama, which is projected onto the faces here.
// ---------------------------------------------------------------------------------------------------------------

namespace
{
// How the faces sit in a file that holds six of them.
enum class CubeStrip
{
    None,
    Horizontal, // six faces side by side, width = 6 * height: what the maps exported from Unity use
    Vertical,   // six faces stacked, height = 6 * width: an OpenEXR envmap of type cube
};

CubeStrip CubeStripLayout(const HdrImage& image)
{
    if (image.width == image.height * 6)
        return CubeStrip::Horizontal;

    if (image.height == image.width * 6)
        return CubeStrip::Vertical;

    return CubeStrip::None;
}

// The direction a point of a cube face looks along, in the order a cube image view expects its layers: +X, -X, +Y,
// -Y, +Z, -Z. s and t run over the face from -1 to 1, t downward.
Vec3 CubeFaceDirection(uint32_t face, float s, float t)
{
    switch (face)
    {
    case 0:  return {  1.0f,    -t,    -s };
    case 1:  return { -1.0f,    -t,     s };
    case 2:  return {     s,  1.0f,     t };
    case 3:  return {     s, -1.0f,    -t };
    case 4:  return {     s,    -t,  1.0f };
    default: return {    -s,    -t, -1.0f };
    }
}

// u grows to the right and v downward, with the middle of the image looking along -Z. Any turn of the panorama
// would do; this is the one most tools write.
Vec3 PanoramaDirection(float u, float v)
{
    const float longitude = (u - 0.5f) * 2.0f * kPi;
    const float latitude  = v * kPi;

    return { sinf(latitude) * sinf(longitude), cosf(latitude), -sinf(latitude) * cosf(longitude) };
}

void DirectionToPanorama(const Vec3& direction, float& u, float& v)
{
    const float y = direction.y < -1.0f ? -1.0f : (direction.y > 1.0f ? 1.0f : direction.y);

    u = atan2f(direction.x, -direction.z) * (0.5f / kPi) + 0.5f;
    v = acosf(y) * (1.0f / kPi);
}

// Bilinear, wrapping around the seam in longitude and clamping at the poles.
void SamplePanorama(const HdrImage& panorama, float u, float v, float color[4])
{
    const int    width  = (int)panorama.width;
    const int    height = (int)panorama.height;
    const float* pixels = panorama.rgba.data();

    const float x = u * width - 0.5f;
    const float y = v * height - 0.5f;

    const int   x0 = (int)floorf(x);
    const int   y0 = (int)floorf(y);
    const float fx = x - x0;
    const float fy = y - y0;

    const int left  = (x0 % width + width) % width;
    const int right = (left + 1) % width;
    const int above = y0 < 0 ? 0 : (y0 > height - 1 ? height - 1 : y0);
    const int below = y0 + 1 < 0 ? 0 : (y0 + 1 > height - 1 ? height - 1 : y0 + 1);

    const float* topLeft     = pixels + ((size_t)above * width + left) * 4;
    const float* topRight    = pixels + ((size_t)above * width + right) * 4;
    const float* bottomLeft  = pixels + ((size_t)below * width + left) * 4;
    const float* bottomRight = pixels + ((size_t)below * width + right) * 4;

    for (int c = 0; c < 4; c++)
    {
        const float top    = topLeft[c] + (topRight[c] - topLeft[c]) * fx;
        const float bottom = bottomLeft[c] + (bottomRight[c] - bottomLeft[c]) * fx;

        color[c] = top + (bottom - top) * fy;
    }
}

// Where face f's texel (x, y) sits in a strip.
size_t StripTexelIndex(CubeStrip strip, const HdrImage& image, uint32_t face, uint32_t x, uint32_t y, uint32_t faceSize)
{
    if (strip == CubeStrip::Horizontal)
        return (size_t)y * image.width + (size_t)face * faceSize + x;

    return ((size_t)face * faceSize + y) * image.width + x;
}

// Uploads six faces of half precision RGBA, laid out one face after another in the order above.
Image CreateCubemapImage(const uint16_t* faces, uint32_t faceSize, const char* name)
{
    const VkDeviceSize size = (VkDeviceSize)faceSize * faceSize * 4 * sizeof(uint16_t) * 6;

    Image image = CreateCubeImage({ faceSize, faceSize }, VK_FORMAT_R16G16B16A16_SFLOAT, 1,
                                  VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, name);

    if (image.image == VK_NULL_HANDLE)
        return {};

    Buffer staging = CreateBuffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, "Cubemap staging");

    if (staging.mapped == nullptr)
    {
        DestroyBuffer(staging);
        DestroyImage(image);
        return {};
    }

    memcpy(staging.mapped, faces, (size_t)size);

    VkCommandBuffer commandBuffer = BeginOneTimeCommands();

    TransitionImage(commandBuffer, image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                    VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, 1);

    // The faces are contiguous and in layer order, so all six go in one copy.
    VkBufferImageCopy region = {};
    region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 6 };
    region.imageExtent = { faceSize, faceSize, 1 };

    vkCmdCopyBufferToImage(commandBuffer, staging.buffer, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    TransitionImage(commandBuffer, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, 1);

    EndOneTimeCommands(commandBuffer);

    DestroyBuffer(staging);

    return image;
}

// Builds the six faces and turns them into the cube image.
Image BuildCubemap(const HdrImage& image, CubeStrip strip, uint32_t faceSize, const char* name)
{
    const size_t faceTexels = (size_t)faceSize * faceSize;

    std::vector<uint16_t> texels(6 * faceTexels * 4);

    auto convertFace = [&](uint32_t face)
    {
        for (uint32_t y = 0; y < faceSize; y++)
        {
            for (uint32_t x = 0; x < faceSize; x++)
            {
                float color[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

                if (strip != CubeStrip::None)
                {
                    memcpy(color, image.rgba.data() + StripTexelIndex(strip, image, face, x, y, faceSize) * 4, sizeof(color));
                }
                else
                {
                    // Four samples per texel. Near the poles, and at the corners of a face, many panorama texels
                    // fall into one face texel, and a single sample there picks one of them and shimmers.
                    for (uint32_t sample = 0; sample < 4; sample++)
                    {
                        const float s = (x + 0.25f + 0.5f * (sample & 1)) / faceSize * 2.0f - 1.0f;
                        const float t = (y + 0.25f + 0.5f * (sample >> 1)) / faceSize * 2.0f - 1.0f;

                        float u, v, sampled[4];
                        DirectionToPanorama(Normalize(CubeFaceDirection(face, s, t)), u, v);
                        SamplePanorama(image, u, v, sampled);

                        for (int c = 0; c < 4; c++)
                            color[c] += 0.25f * sampled[c];
                    }
                }

                // All four channels to half floats at once, held to 65504, the largest finite half float: an
                // infinity here would spread over everything the map lights.
                const __m128 clamped = _mm_min_ps(_mm_loadu_ps(color), _mm_set1_ps(65504.0f));

                _mm_storel_epi64((__m128i*)(texels.data() + (face * faceTexels + (size_t)y * faceSize + x) * 4),
                                 _mm_cvtps_ph(clamped, _MM_FROUND_TO_NEAREST_INT));
            }
        }
    };

    // The faces are independent, so each gets its own thread.
    std::vector<std::thread> threads;

    for (uint32_t face = 0; face < 6; face++)
        threads.emplace_back(convertFace, face);

    for (std::thread& thread : threads)
        thread.join();

    return CreateCubemapImage(texels.data(), faceSize, name);
}
}

bool ExtractSun(HdrImage& panorama, float threshold, EnvironmentSun& sun)
{
    if (!panorama.IsValid() || CubeStripLayout(panorama) != CubeStrip::None)
        return false;

    const uint32_t width  = panorama.width;
    const uint32_t height = panorama.height;
    const size_t   texels = (size_t)width * height;

    auto luminance = [&](size_t texel) { const float* p = &panorama.rgba[texel * 4]; return 0.2126f * p[0] + 0.7152f * p[1] + 0.0722f * p[2]; };
    auto direction = [&](size_t texel) { return PanoramaDirection((texel % width + 0.5f) / width, (texel / width + 0.5f) / height); };

    // A texel's solid angle: its width in longitude times its height in latitude, shrinking toward the poles.
    auto solidAngle = [&](size_t texel) { return (2.0f * kPi / width) * (kPi / height) * sinf((texel / width + 0.5f) / height * kPi); };

    size_t brightest = 0;

    for (size_t texel = 1; texel < texels; texel++)
        if (luminance(texel) > luminance(brightest))
            brightest = texel;

    if (luminance(brightest) < threshold)
        return false;

    const Vec3  peak    = direction(brightest);
    const float sunCone = cosf(Radians(10.0f)); // bright texels this close to the brightest one are the sun
    const float skyCone = cosf(Radians(15.0f)); // the sky that paints the sun out is taken from this close around it

    std::vector<size_t> sunTexels;

    double irradiance[3] = {};
    double sky[3]        = {};
    double skyWeight     = 0.0;
    Vec3   weightedDirection;

    for (size_t texel = 0; texel < texels; texel++)
    {
        const Vec3  d        = direction(texel);
        const float cosAngle = Dot(d, peak);

        if (cosAngle < skyCone)
            continue;

        const float* p     = &panorama.rgba[texel * 4];
        const float  omega = solidAngle(texel);

        if (luminance(texel) >= threshold && cosAngle >= sunCone)
        {
            sunTexels.push_back(texel);
            weightedDirection += d * (luminance(texel) * omega);

            for (int c = 0; c < 3; c++)
                irradiance[c] += p[c] * omega;
        }
        else
        {
            for (int c = 0; c < 3; c++)
                sky[c] += p[c] * omega;

            skyWeight += omega;
        }
    }

    if (sunTexels.empty() || skyWeight <= 0.0 || Length(weightedDirection) <= 0.0f)
        return false;

    sun.direction = Normalize(weightedDirection);
    sun.color     = { (float)(irradiance[0] / kPi), (float)(irradiance[1] / kPi), (float)(irradiance[2] / kPi) };

    // With the sun gone from the map, what is left is the sky, which a bounce can average in a few samples.
    for (size_t texel : sunTexels)
        for (int c = 0; c < 3; c++)
            panorama.rgba[texel * 4 + c] = (float)(sky[c] / skyWeight);

    return true;
}
Image LoadEnvironmentCubemap(const char* name, EnvironmentSun& sun, uint32_t faceSize)
{
    HdrImage image;

    if (!LoadExr(name, image))
        return {};

    const CubeStrip strip = CubeStripLayout(image);

    if (strip == CubeStrip::None && image.width != image.height * 2)
    {
        ReportError(name, "is neither six square faces in a strip nor a 2:1 panorama, so it is not an environment map.");
        return {};
    }

    // The sun of a captured sky holds most of the map's light in a few hundred texels, which a bounce finds far too
    // rarely to average out: it arrives thousands of times brighter than its neighbors and stays as a white speck
    // for minutes. Measuring it and painting it out leaves a map a bounce can average, and hands the renderer a sun
    // to sample with shadow rays instead, pointing the way the map's own sun does.
    sun = {};
    ExtractSun(image, kSunLuminanceThreshold, sun);

    if (strip != CubeStrip::None)
        faceSize = strip == CubeStrip::Horizontal ? image.height : image.width;
    else if (faceSize == 0)
        faceSize = image.width / 4; // about the panorama's own resolution: a quarter of it spans one face

    return BuildCubemap(image, strip, faceSize, name);
}

// The sky the miss shader used to compute per ray, baked into a small cubemap. It is what the renderer binds when
// there is no environment file to read, so the shader has a cube to sample either way.
Image CreateProceduralSkyCubemap()
{
    const uint32_t faceSize = 64;

    const Vec3 horizon = { 0.60f, 0.75f, 0.90f };
    const Vec3 zenith  = { 0.07f, 0.21f, 0.69f };

    std::vector<uint16_t> texels(6 * (size_t)faceSize * faceSize * 4);

    for (uint32_t face = 0; face < 6; face++)
    {
        for (uint32_t y = 0; y < faceSize; y++)
        {
            for (uint32_t x = 0; x < faceSize; x++)
            {
                const float s = (x + 0.5f) / faceSize * 2.0f - 1.0f;
                const float t = (y + 0.5f) / faceSize * 2.0f - 1.0f;

                // smoothstep over the lower half of the sky, the way the miss shader had it.
                const float up     = Normalize(CubeFaceDirection(face, s, t)).y;
                const float edge   = up < 0.0f ? 0.0f : (up > 0.5f ? 1.0f : up * 2.0f);
                const float smooth = edge * edge * (3.0f - 2.0f * edge);

                const Vec3  color  = horizon + (zenith - horizon) * smooth;
                const float rgba[4] = { color.x, color.y, color.z, 1.0f };

                _mm_storel_epi64((__m128i*)(texels.data() + ((size_t)face * faceSize * faceSize + (size_t)y * faceSize + x) * 4),
                                 _mm_cvtps_ph(_mm_loadu_ps(rgba), _MM_FROUND_TO_NEAREST_INT));
            }
        }
    }

    return CreateCubemapImage(texels.data(), faceSize, "Procedural sky");
}
