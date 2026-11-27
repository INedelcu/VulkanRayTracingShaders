#include "Exr.h"

#include "tinyexr.h"

#include <windows.h>

#include <cstdio>
#include <string>

namespace
{
std::string TextureFilePath(const char* name)
{
    char exePath[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exePath, MAX_PATH);

    const std::string directory = exePath;

    return directory.substr(0, directory.find_last_of('\\') + 1) + "textures\\" + name;
}

void ReportExrError(const char* name, const char* error)
{
    char message[512];
    _snprintf_s(message, _TRUNCATE, "%s: %s\n", name, error != nullptr ? error : "unknown error");
    OutputDebugString(message);

    FreeEXRErrorMessage(error);
}
}

bool LoadExr(const char* name, HdrImage& image)
{
    const std::string path = TextureFilePath(name);

    float*      rgba   = nullptr;
    int         width  = 0;
    int         height = 0;
    const char* error  = nullptr;

    if (LoadEXR(&rgba, &width, &height, path.c_str(), &error) != TINYEXR_SUCCESS)
    {
        ReportExrError(name, error);
        return false;
    }

    image.width  = (uint32_t)width;
    image.height = (uint32_t)height;
    image.rgba.assign(rgba, rgba + (size_t)width * height * 4);

    free(rgba);

    return image.IsValid();
}
