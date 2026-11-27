#include "ObjLoader.h"

#include "MathUtils.h"

#include <Windows.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <unordered_map>

namespace
{
void ReportError(const char* name, const char* what)
{
    char message[512];
    _snprintf_s(message, _TRUNCATE, "%s: %s\n", name, what);
    OutputDebugString(message);
}

std::string MeshPath(const char* name)
{
    char exePath[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exePath, MAX_PATH);

    const std::string directory = exePath;

    return directory.substr(0, directory.find_last_of('\\') + 1) + "meshes\\" + name;
}

// One corner of a face, as the file writes it: indices into the three attribute arrays, with 0 meaning the file
// left that attribute out. Corners that agree on all three are the same vertex.
struct FaceVertex
{
    int32_t position = 0;
    int32_t uv       = 0;
    int32_t normal   = 0;

    bool operator==(const FaceVertex& other) const = default;
};

struct FaceVertexHash
{
    size_t operator()(const FaceVertex& v) const
    {
        size_t hash = (size_t)v.position * 73856093u;
        hash ^= (size_t)v.uv * 19349663u;
        hash ^= (size_t)v.normal * 83492791u;

        return hash;
    }
};

// An index in the file is 1 based from the start of its array, or negative to count back from the end of what has
// been read so far. Returns a 0 based index, or -1 when there is none.
int32_t ResolveIndex(int32_t index, size_t count)
{
    if (index > 0)
        return index - 1;

    if (index < 0)
        return (int32_t)count + index;

    return -1;
}

// Advances past spaces and tabs, stopping at the end of the line.
const char* SkipBlanks(const char* text)
{
    while (*text == ' ' || *text == '\t')
        text++;

    return text;
}
}

MeshData LoadObjMesh(const char* name)
{
    MeshData mesh;

    std::ifstream file(MeshPath(name), std::ios::binary | std::ios::ate);

    if (!file)
    {
        ReportError(name, "couldn't open the file in the meshes folder.");
        return mesh;
    }

    const size_t size = (size_t)file.tellg();
    std::string  text(size, '\0');

    file.seekg(0);
    file.read(text.data(), (std::streamsize)size);

    // The file's own arrays, which the faces index into. A position used with two different normals is stored once
    // here and split only when the vertices are built.
    std::vector<Vec3> positions;
    std::vector<Vec2> uvs;
    std::vector<Vec3> normals;

    std::unordered_map<FaceVertex, uint32_t, FaceVertexHash> vertexIndices;
    std::vector<uint32_t>                                    corners; // of the face being read

    const char* cursor = text.c_str();
    const char* end    = cursor + text.size();

    while (cursor < end)
    {
        const char* line = SkipBlanks(cursor);

        // The rest of this line, so an unknown keyword can be stepped over in one go.
        const char* lineEnd = (const char*)memchr(line, '\n', (size_t)(end - line));
        lineEnd = lineEnd != nullptr ? lineEnd : end;
        cursor  = lineEnd + 1;

        if (line[0] == 'v' && (line[1] == ' ' || line[1] == '\t'))
        {
            char*       parse = nullptr;
            const float x     = strtof(line + 2, &parse);
            const float y     = strtof(parse, &parse);
            const float z     = strtof(parse, &parse);
            positions.push_back({ x, y, z });
        }
        else if (line[0] == 'v' && line[1] == 't')
        {
            char*       parse = nullptr;
            const float u     = strtof(line + 3, &parse);
            const float v     = strtof(parse, &parse);
            uvs.push_back({ u, v });
        }
        else if (line[0] == 'v' && line[1] == 'n')
        {
            char*       parse = nullptr;
            const float x     = strtof(line + 3, &parse);
            const float y     = strtof(parse, &parse);
            const float z     = strtof(parse, &parse);
            normals.push_back({ x, y, z });
        }
        else if (line[0] == 'f' && (line[1] == ' ' || line[1] == '\t'))
        {
            corners.clear();

            const char* corner = line + 1;

            while (true)
            {
                corner = SkipBlanks(corner);

                if (corner >= lineEnd || *corner == '\r' || *corner == '\n')
                    break;

                // position[/uv][/normal], with either of the last two allowed to be empty. The uv and normal are
                // kept 1 based here so that 0 can mean the corner doesn't have one.
                char*      parse = nullptr;
                FaceVertex faceVertex;
                faceVertex.position = ResolveIndex((int32_t)strtol(corner, &parse, 10), positions.size());

                if (*parse == '/')
                {
                    parse++;

                    if (*parse != '/')
                        faceVertex.uv = ResolveIndex((int32_t)strtol(parse, &parse, 10), uvs.size()) + 1;

                    if (*parse == '/')
                        faceVertex.normal = ResolveIndex((int32_t)strtol(parse + 1, &parse, 10), normals.size()) + 1;
                }

                corner = parse;

                if (faceVertex.position < 0 || (size_t)faceVertex.position >= positions.size())
                    continue;

                auto existing = vertexIndices.find(faceVertex);

                if (existing != vertexIndices.end())
                {
                    corners.push_back(existing->second);
                    continue;
                }

                shared::Vertex vertex = {};
                const Vec3&    p      = positions[(size_t)faceVertex.position];
                vertex.position = { p.x, p.y, p.z };

                if (faceVertex.uv > 0 && (size_t)(faceVertex.uv - 1) < uvs.size())
                {
                    const Vec2& t = uvs[(size_t)faceVertex.uv - 1];
                    vertex.uv = { t.x, t.y };
                }

                if (faceVertex.normal > 0 && (size_t)(faceVertex.normal - 1) < normals.size())
                {
                    const Vec3& n = normals[(size_t)faceVertex.normal - 1];
                    vertex.normal = { n.x, n.y, n.z };
                }

                const uint32_t index = (uint32_t)mesh.vertices.size();
                vertexIndices.emplace(faceVertex, index);
                mesh.vertices.push_back(vertex);
                corners.push_back(index);
            }

            // A fan from the first corner: right for a triangle or a convex polygon, which is what exporters write.
            for (size_t i = 1; i + 1 < corners.size(); i++)
            {
                mesh.indices.push_back(corners[0]);
                mesh.indices.push_back(corners[i]);
                mesh.indices.push_back(corners[i + 1]);
            }
        }
    }

    if (mesh.vertices.empty() || mesh.indices.empty())
    {
        ReportError(name, "the file has no faces to draw.");
        return {};
    }

    // Without normals in the file the surface would have nothing to shade with, so build them from the faces: each
    // one adds its cross product, whose length is twice the triangle's area, to the vertices it joins.
    if (normals.empty())
    {
        for (size_t i = 0; i + 2 < mesh.indices.size(); i += 3)
        {
            shared::Vertex& v0 = mesh.vertices[mesh.indices[i + 0]];
            shared::Vertex& v1 = mesh.vertices[mesh.indices[i + 1]];
            shared::Vertex& v2 = mesh.vertices[mesh.indices[i + 2]];

            const Vec3 edge0    = { v1.position.x - v0.position.x, v1.position.y - v0.position.y, v1.position.z - v0.position.z };
            const Vec3 edge1    = { v2.position.x - v0.position.x, v2.position.y - v0.position.y, v2.position.z - v0.position.z };
            const Vec3 weighted = Cross(edge0, edge1);

            for (shared::Vertex* v : { &v0, &v1, &v2 })
            {
                v->normal.x += weighted.x;
                v->normal.y += weighted.y;
                v->normal.z += weighted.z;
            }
        }

        for (shared::Vertex& v : mesh.vertices)
        {
            const float length = std::sqrt(v.normal.x * v.normal.x + v.normal.y * v.normal.y + v.normal.z * v.normal.z);

            if (length > 0.0f)
                v.normal = { v.normal.x / length, v.normal.y / length, v.normal.z / length };
        }
    }

    char message[256];
    _snprintf_s(message, _TRUNCATE, "%s: %zu vertices, %zu triangles\n", name, mesh.vertices.size(), mesh.indices.size() / 3);
    OutputDebugString(message);

    return mesh;
}
