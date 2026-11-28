#include "RayTracingScene.h"
#include "Geometry.h"
#include "ObjLoader.h"
#include "Textures.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <iterator>
#include <vector>

#ifdef VK_KHR_acceleration_structure
enum MeshId : uint8_t
{
    MeshQuad = 0,
    MeshCube,
    MeshSphere,
    MeshTorus,
    MeshCylinder,
    MeshTeapot   // the one mesh that comes from a file rather than from Geometry.cpp
};

// A mesh and the acceleration structure built over it, which the instances of the mesh refer to.
struct Mesh
{
    Buffer                vertexBuffer;
    Buffer                indexBuffer;
    uint32_t              vertexCount = 0;
    uint32_t              indexCount  = 0;
    AccelerationStructure blas;
};

// An instance of a mesh, with the material whose surface shader its hits run. Several instances can share one
// material; without a material, or with one that has no shader, an instance stops the rays that hit it and nothing
// else. This is what the TLAS is built from and what the hit records are made of.
struct InstanceDescription
{
    uint32_t                  mesh = 0;           // index into g_Meshes
    Transform                 transform;
    const RayTracingMaterial* material = nullptr; // one of g_Materials
};

static std::vector<Mesh>                g_Meshes;
static std::deque<RayTracingMaterial>   g_Materials; // a deque so that adding one leaves the instances' pointers into it valid
static std::vector<InstanceDescription> g_Instances;
static std::vector<Buffer>              g_InstanceBuffers; // one per frame in flight, host visible so the CPU can rewrite it while older frames are still building
static Buffer                           g_TlasScratch;
static VkDeviceAddress                  g_TlasScratchAddress = 0;
AccelerationStructure                   g_Tlas;

static RayTracingSurfaceShader g_DiffuseShader;
static RayTracingSurfaceShader g_MetalShader;
static RayTracingSurfaceShader g_GlassShader;

static std::vector<Image> g_Textures;
static uint32_t           g_WhiteTextureSlot = UINT32_MAX;   // the texture of a material that has none of its own
static uint32_t           g_CheckerTextureSlot = UINT32_MAX;
static uint32_t           g_MarbleTextureSlot = UINT32_MAX;
static uint32_t           g_TerrainTextureSlot = UINT32_MAX;

// Keeps the texture with the scene and returns the slot of its descriptor in the resource heap, which is what a
// material's texture property holds. UINT32_MAX when the texture is empty or the heap is full.
static uint32_t AddTexture(DescriptorHeap& resourceHeap, const Image& texture)
{
    Image owned = texture;

    if (owned.image == VK_NULL_HANDLE)
        return UINT32_MAX;

    const uint32_t slot = resourceHeap.Allocate();

    if (slot == UINT32_MAX || !resourceHeap.WriteSampledImage(slot, owned))
    {
        DestroyImage(owned);
        return UINT32_MAX;
    }

    g_Textures.push_back(owned);

    return slot;
}

// The textures the materials sample. A file that won't load leaves its materials white rather than stopping the
// scene, so a missing or broken .png shows up as a message and an untextured surface.
static bool CreateTextures(DescriptorHeap& resourceHeap)
{
    g_WhiteTextureSlot = AddTexture(resourceHeap, CreateWhiteTexture());
    g_CheckerTextureSlot = AddTexture(resourceHeap, LoadTexture("Checker.png"));
    g_MarbleTextureSlot = AddTexture(resourceHeap, LoadTexture("Marble.png"));
    g_TerrainTextureSlot = AddTexture(resourceHeap, LoadTexture("Tiles.png"));

    if (g_CheckerTextureSlot == UINT32_MAX)
        g_CheckerTextureSlot = g_WhiteTextureSlot;

    if (g_MarbleTextureSlot == UINT32_MAX)
        g_MarbleTextureSlot = g_WhiteTextureSlot;

    if (g_TerrainTextureSlot == UINT32_MAX)
        g_TerrainTextureSlot = g_WhiteTextureSlot;

    return g_WhiteTextureSlot != UINT32_MAX;
}

static AccelerationStructure CreateAccelerationStructure(VkAccelerationStructureTypeKHR type, VkDeviceSize size, const char* name)
{
    AccelerationStructure accelerationStructure;
    accelerationStructure.buffer = CreateBuffer(size, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, name);

    VkAccelerationStructureCreateInfoKHR createInfo = {};
    createInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
    createInfo.buffer = accelerationStructure.buffer.buffer;
    createInfo.size = size;
    createInfo.type = type;

    vkCreateAccelerationStructureKHR(g_VkDevice, &createInfo, nullptr, &accelerationStructure.handle);

    VkAccelerationStructureDeviceAddressInfoKHR addressInfo = {};
    addressInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
    addressInfo.accelerationStructure = accelerationStructure.handle;

    accelerationStructure.address = vkGetAccelerationStructureDeviceAddressKHR(g_VkDevice, &addressInfo);

    return accelerationStructure;
}

static void DestroyAccelerationStructure(AccelerationStructure& accelerationStructure)
{
    if (accelerationStructure.handle != VK_NULL_HANDLE)
        vkDestroyAccelerationStructureKHR(g_VkDevice, accelerationStructure.handle, nullptr);

    DestroyBuffer(accelerationStructure.buffer);
    accelerationStructure = {};
}

static void CreateMeshes()
{
    const VkBufferUsageFlags geometryUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;

    const MeshData meshData[] = { CreateQuad(), CreateCube(), CreateUvSphere(128, 64), CreateTorus(1.0f, 0.32f, 256, 64), CreateCylinder(128), LoadObjMesh("utah_teapot.obj") };
    const char* meshNames[] = { "Quad", "Cube", "Sphere", "Torus", "Cylinder", "Teapot" };

    for (size_t i = 0; i < std::size(meshData); i++)
    {
        char vertexBufferName[64];
        char indexBufferName[64];
        _snprintf_s(vertexBufferName, _TRUNCATE, "%s vertices", meshNames[i]);
        _snprintf_s(indexBufferName, _TRUNCATE, "%s indices", meshNames[i]);

        Mesh mesh;
        mesh.vertexCount = (uint32_t)meshData[i].vertices.size();
        mesh.indexCount = (uint32_t)meshData[i].indices.size();
        mesh.vertexBuffer = CreateBufferWithData(meshData[i].vertices.data(), mesh.vertexCount * sizeof(shared::Vertex), geometryUsage, vertexBufferName);
        mesh.indexBuffer = CreateBufferWithData(meshData[i].indices.data(), mesh.indexCount * sizeof(uint32_t), geometryUsage, indexBufferName);

        g_Meshes.push_back(mesh);
    }
}

// Radiance rays run a surface's closest-hit shader. Shadow rays only need to know whether a surface stops them, which
// takes no shader; glass filters them in an any-hit shader instead.
static bool CreateSurfaceShaders(const RayTracingGlobalResources& globals)
{
    RayTracingHitGroup diffuse[shared::RAY_TYPE_COUNT];
    diffuse[shared::RAY_TYPE_RADIANCE].closestHit = "ClosestHitDiffuse";

    RayTracingHitGroup metal[shared::RAY_TYPE_COUNT];
    metal[shared::RAY_TYPE_RADIANCE].closestHit = "ClosestHitMetal";

    RayTracingHitGroup glass[shared::RAY_TYPE_COUNT];
    glass[shared::RAY_TYPE_RADIANCE].closestHit = "ClosestHitGlass";
    glass[shared::RAY_TYPE_SHADOW].anyHit = "AnyHitGlassShadow";

    if (!g_DiffuseShader.Create("MaterialDiffuse", diffuse, globals) || !g_MetalShader.Create("MaterialMetal", metal, globals) || !g_GlassShader.Create("MaterialGlass", glass, globals))
        return false;

    // What a material of each shader is before it sets anything: a white surface, matte where it is opaque and
    // clear where it is glass, with a dielectric coat or body of the index of glass. A property a material doesn't
    // set and a shader has no default for is left zero, which ior can't be: a coat of index 0 reflects everything.
    g_DiffuseShader.DefaultProperties().SetVector("color", { 1.0f, 1.0f, 1.0f });
    g_DiffuseShader.DefaultProperties().SetFloat("ior", 1.5f);
    g_DiffuseShader.DefaultProperties().SetFloat("roughness", 1.0f);

    // White by default, so a material with no texture of its own still has one to sample and the shader needs no
    // branch. An unset texture property would hold slot 0, which is a render target, not a texture at all.
    g_DiffuseShader.DefaultProperties().SetTexture("BaseColorMap", g_WhiteTextureSlot);
    g_DiffuseShader.DefaultProperties().SetVector("uvScale", { 1.0f, 1.0f });

    g_MetalShader.DefaultProperties().SetVector("color", { 1.0f, 1.0f, 1.0f });
    g_MetalShader.DefaultProperties().SetFloat("roughness", 1.0f);

    // Glass starts clear rather than matte: a material that says nothing about its roughness wants a window, not a
    // frosted one, and a rough default turns everything behind it into dark murk.
    g_GlassShader.DefaultProperties().SetVector("color", { 1.0f, 1.0f, 1.0f });
    g_GlassShader.DefaultProperties().SetFloat("ior", 1.5f);
    g_GlassShader.DefaultProperties().SetFloat("extinction", 1.0f);
    g_GlassShader.DefaultProperties().SetFloat("roughness", 0.0f);

    return true;
}

// Adds a material of the shader, holding the values that shader gives a material of its own. Returns it to be filled
// in, e.g. AddMaterial(g_GlassShader).SetFloat("ior", 1.7f), and to be pointed at by the instances that use it.
static RayTracingMaterial& AddMaterial(const RayTracingSurfaceShader& shader)
{
    return g_Materials.emplace_back(&shader);
}

static void AddInstance(const InstanceDescription& description)
{
    g_Instances.push_back(description);
}

// Every instance but the ground is this one teapot, so they share a bottom level acceleration structure and differ
// only in material and placement. The mesh arrives y up with its base at y = 0, so a spot and a turn place one. The
// scale holds the model's 6.4 by 4.0 footprint inside the spacing the layouts below assume.
static const float kTeapotScale = 0.36f;

static void AddTeapot(float x, float z, float yaw, const RayTracingMaterial& material)
{
    InstanceDescription teapot;
    teapot.mesh = MeshTeapot;
    teapot.transform = Transform::Translation({ x, 0.0f, z }) * Transform::RotationY(Radians(yaw)) * Transform::Scale({ kTeapotScale, kTeapotScale, kTeapotScale });
    teapot.material = &material;
    AddInstance(teapot);
}

// An alternative to the grid: 65 teapots placed by hand, each with its own material. Unused unless CreateInstances
// calls it. Each material sets only what differs from its shader's defaults.
static void CreateScatteredTeapots()
{

    // Diffuse: a base under a dielectric coat, the coat sharpening as roughness falls.
    AddTeapot(  2.601f, -0.031f,  -121.4f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.40f, 0.45f, 0.15f })
        .SetFloat("roughness", 0.6f));
    AddTeapot( -1.535f,  3.768f,    24.7f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.65f, 0.60f, 0.85f })
        .SetFloat("roughness", 0.25f));
    AddTeapot( 10.116f,  6.340f,    49.8f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.80f, 0.55f, 0.15f }));
    AddTeapot( -5.506f, -7.018f,   104.9f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.25f, 0.4f, 0.9f })
        .SetFloat("roughness", 0.1f));
    AddTeapot( 12.542f,  0.600f,   171.4f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.30f, 0.35f, 0.45f })
        .SetFloat("roughness", 0.15f));
    AddTeapot(  8.494f, -4.885f,    17.6f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.20f, 0.50f, 0.22f }));
    AddTeapot( -4.606f,  4.196f,    32.3f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.6f, 0.3f, 0.85f })
        .SetFloat("roughness", 0.15f));
    AddTeapot( -6.162f, -1.880f,    27.2f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.9f, 0.9f, 0.87f })
        .SetFloat("roughness", 0.2f));
    AddTeapot( -2.629f,  1.573f,    56.2f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.85f, 0.87f, 0.92f })
        .SetFloat("roughness", 0.05f));
    AddTeapot( -7.550f,  5.256f,   106.5f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.85f, 0.35f, 0.08f }));
    AddTeapot(  3.678f, -4.417f,   135.1f, AddMaterial(g_DiffuseShader)
        .SetTexture("BaseColorMap", g_MarbleTextureSlot));
    AddTeapot( -2.651f, -5.880f,  -168.4f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.75f, 0.25f, 0.45f }));
    AddTeapot(  9.635f, -6.713f,    -3.1f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.45f, 0.3f, 0.6f })
        .SetFloat("roughness", 0.4f));
    AddTeapot(  1.351f,  6.678f,  -106.5f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.12f, 0.12f, 0.14f })
        .SetFloat("roughness", 0.2f));
    AddTeapot( -3.595f,  7.300f,   -51.2f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.75f, 0.35f, 0.22f })
        .SetFloat("roughness", 0.5f));
    AddTeapot(-10.707f,  0.411f,   -81.5f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.6f, 0.04f, 0.04f })
        .SetFloat("ior", 1.6f)
        .SetFloat("roughness", 0.05f));
    AddTeapot( 12.208f, -6.969f,    76.0f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.90f, 0.40f, 0.35f }));
    AddTeapot(  0.577f, -4.904f,   105.7f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.45f, 0.85f, 0.70f })
        .SetFloat("roughness", 0.3f));
    AddTeapot(  0.017f, -2.630f,    76.3f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.95f, 0.92f, 0.85f })
        .SetFloat("roughness", 0.15f));
    AddTeapot( 12.609f, -4.356f,    49.3f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.80f, 0.65f, 0.15f }));
    AddTeapot(  2.276f,  4.786f,   -20.1f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.95f, 0.7f, 0.25f })
        .SetFloat("roughness", 0.08f));
    AddTeapot( -4.848f, -5.014f,   177.6f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.55f, 0.36f, 0.17f }));
    AddTeapot(  8.153f,  7.269f,   161.1f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.92f, 0.88f, 0.75f })
        .SetFloat("roughness", 0.3f));
    AddTeapot( 10.140f, -3.571f,   -71.0f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.0f, 0.3f, 0.0f })
        .SetFloat("roughness", 0.0f));
    AddTeapot(  4.410f, -1.403f,     4.6f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.55f, 0.65f, 0.50f })
        .SetFloat("roughness", 0.4f));
    AddTeapot( -7.328f,  1.637f,   -69.4f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.08f, 0.12f, 0.40f })
        .SetFloat("roughness", 0.1f));
    AddTeapot( 12.184f,  6.675f,     5.8f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.03f, 0.03f, 0.035f })
        .SetFloat("roughness", 0.1f));
    AddTeapot( -9.056f,  2.792f,    69.8f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.05f, 0.45f, 0.45f }));
    AddTeapot(-12.417f,  1.832f,   -86.4f, AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.05f, 0.15f, 0.55f })
        .SetFloat("ior", 1.974f)
        .SetFloat("roughness", 0.15f));

    // Glass: the color is what a unit of it lets through, and extinction how fast it takes the rest.
    AddTeapot(  8.243f,  2.649f,  -178.8f, AddMaterial(g_GlassShader)
        .SetVector("color", { 0.85f, 0.15f, 0.2f })
        .SetFloat("ior", 1.55f)
        .SetFloat("extinction", 3.0f)
        .SetFloat("roughness", 0.0f));
    AddTeapot(  4.475f,  2.758f,  -130.4f, AddMaterial(g_GlassShader)
        .SetVector("color", { 0.45f, 0.85f, 0.90f })
        .SetFloat("ior", 1.45f)
        .SetFloat("extinction", 1.2f)
        .SetFloat("roughness", 0.05f));
    AddTeapot(-11.110f,  3.470f,    30.1f, AddMaterial(g_GlassShader)
        .SetVector("color", { 0.92f, 0.86f, 0.19f })
        .SetFloat("ior", 1.7f)
        .SetFloat("roughness", 0.25f));
    AddTeapot(  6.682f, -1.238f,    91.6f, AddMaterial(g_GlassShader)
        .SetVector("color", { 0.6f, 0.9f, 0.7f })
        .SetFloat("roughness", 0.15f));
    AddTeapot(  4.329f,  7.246f,   -11.6f, AddMaterial(g_GlassShader)
        .SetVector("color", { 0.95f, 0.88f, 0.55f })
        .SetFloat("ior", 1.52f)
        .SetFloat("extinction", 1.4f));
    AddTeapot( -8.121f, -1.290f,    84.1f, AddMaterial(g_GlassShader)
        .SetVector("color", { 0.3f, 0.7f, 0.35f })
        .SetFloat("ior", 1.52f)
        .SetFloat("extinction", 2.0f)
        .SetFloat("roughness", 0.05f));
    AddTeapot(-12.863f, -0.226f,    28.1f, AddMaterial(g_GlassShader)
        .SetVector("color", { 0.45f, 0.45f, 0.45f }));
    AddTeapot( -1.800f, -0.717f,    64.7f, AddMaterial(g_GlassShader)
        .SetVector("color", { 0.98f, 0.98f, 0.98f })
        .SetFloat("roughness", 0.0f));
    AddTeapot(-12.706f,  6.621f,  -114.2f, AddMaterial(g_GlassShader)
        .SetVector("color", { 0.20f, 0.80f, 0.45f })
        .SetFloat("ior", 1.55f)
        .SetFloat("extinction", 2.0f));
    AddTeapot(  9.978f,  1.180f,    35.4f, AddMaterial(g_GlassShader)
        .SetVector("color", { 0.95f, 0.6f, 0.15f })
        .SetFloat("extinction", 1.5f)
        .SetFloat("roughness", 0.0f));
    AddTeapot(  2.079f, -2.134f,   -40.1f, AddMaterial(g_GlassShader)
        .SetVector("color", { 0.70f, 0.40f, 0.90f })
        .SetFloat("extinction", 2.0f)
        .SetFloat("roughness", 0.1f));
    AddTeapot(-11.426f, -3.072f,    37.4f, AddMaterial(g_GlassShader)
        .SetVector("color", { 0.90f, 0.20f, 0.30f })
        .SetFloat("ior", 1.6f)
        .SetFloat("extinction", 2.8f));
    AddTeapot( -8.735f, -6.839f,   120.5f, AddMaterial(g_GlassShader)
        .SetVector("color", { 0.55f, 0.75f, 0.95f })
        .SetFloat("ior", 1.45f)
        .SetFloat("extinction", 1.2f)
        .SetFloat("roughness", 0.35f));

    // Clear, so they say nothing about roughness and take the glass shader's default.
    AddTeapot(  6.225f,  6.118f,  -169.6f, AddMaterial(g_GlassShader)
        .SetVector("color", { 0.15f, 0.75f, 0.80f })
        .SetFloat("ior", 1.50f)
        .SetFloat("extinction", 16.0f));
    AddTeapot( 10.625f,  3.993f,  -122.5f, AddMaterial(g_GlassShader)
        .SetVector("color", { 0.90f, 0.30f, 0.65f })
        .SetFloat("ior", 1.55f)
        .SetFloat("extinction", 18.0f));
    AddTeapot(  1.130f,  2.652f,  -106.3f, AddMaterial(g_GlassShader)
        .SetVector("color", { 0.60f, 0.95f, 0.30f })
        .SetFloat("ior", 1.48f)
        .SetFloat("extinction", 14.0f));
    AddTeapot(  6.478f,  4.117f,   129.5f, AddMaterial(g_GlassShader)
        .SetVector("color", { 0.15f, 0.30f, 0.95f })
        .SetFloat("ior", 1.60f)
        .SetFloat("extinction", 20.0f));
    AddTeapot(-10.784f, -5.273f,    68.1f, AddMaterial(g_GlassShader)
        .SetVector("color", { 0.95f, 0.50f, 0.10f })
        .SetFloat("ior", 1.52f)
        .SetFloat("extinction", 18.0f));

    // Metal: the color is its reflectance head on, fading to white at grazing angles.
    AddTeapot(  2.334f, -6.155f,    10.3f, AddMaterial(g_MetalShader)
        .SetVector("color", { 0.91f, 0.92f, 0.92f })
        .SetFloat("roughness", 0.3f));
    AddTeapot(  0.094f, -6.829f,  -164.2f, AddMaterial(g_MetalShader)
        .SetVector("color", { 0.35f, 0.36f, 0.38f })
        .SetFloat("roughness", 0.25f));
    AddTeapot(  0.484f, -0.503f,   -35.3f, AddMaterial(g_MetalShader)
        .SetVector("color", { 0.972f, 0.960f, 0.915f })
        .SetFloat("roughness", 0.2f));
    AddTeapot( -8.313f, -4.327f,   123.9f, AddMaterial(g_MetalShader)
        .SetVector("color", { 1.0f, 0.766f, 0.336f })
        .SetFloat("roughness", 0.1f));
    AddTeapot( -2.129f,  5.789f,   156.3f, AddMaterial(g_MetalShader)
        .SetFloat("roughness", 0.15f));
    AddTeapot(  4.773f, -6.697f,   124.8f, AddMaterial(g_MetalShader)
        .SetVector("color", { 0.62f, 0.62f, 0.65f })
        .SetFloat("roughness", 0.4f));
    AddTeapot(-12.912f, -5.200f,    17.2f, AddMaterial(g_MetalShader)
        .SetVector("color", { 0.549f, 0.556f, 0.554f })
        .SetFloat("roughness", 0.0f));
    AddTeapot( -4.220f, -3.045f,    -9.6f, AddMaterial(g_MetalShader)
        .SetVector("color", { 0.30f, 0.34f, 0.42f })
        .SetFloat("roughness", 0.1f));
    AddTeapot( -0.467f,  1.319f,   173.7f, AddMaterial(g_MetalShader)
        .SetVector("color", { 0.955f, 0.638f, 0.538f })
        .SetFloat("roughness", 0.3f));
    AddTeapot( -5.978f,  7.107f,   103.0f, AddMaterial(g_MetalShader)
        .SetVector("color", { 0.85f, 0.70f, 0.35f })
        .SetFloat("roughness", 0.2f));
    AddTeapot(  8.732f,  4.664f,    85.5f, AddMaterial(g_MetalShader)
        .SetVector("color", { 0.92f, 0.72f, 0.68f })
        .SetFloat("roughness", 0.15f));
    AddTeapot( -5.473f,  0.642f,  -167.4f, AddMaterial(g_MetalShader)
        .SetVector("color", { 0.98f, 0.98f, 0.98f })
        .SetFloat("roughness", 0.0f));
    AddTeapot( -9.701f,  5.335f,    61.4f, AddMaterial(g_MetalShader)
        .SetVector("color", { 0.72f, 0.45f, 0.25f })
        .SetFloat("roughness", 0.35f));
    AddTeapot( 12.826f, -1.487f,  -144.8f, AddMaterial(g_MetalShader)
        .SetVector("color", { 0.562f, 0.565f, 0.578f })
        .SetFloat("roughness", 0.0f));
    AddTeapot(  9.035f, -0.953f,    23.1f, AddMaterial(g_MetalShader)
        .SetVector("color", { 0.55f, 0.56f, 0.58f })
        .SetFloat("roughness", 0.02f));
    AddTeapot( -2.334f, -3.773f,   -46.1f, AddMaterial(g_MetalShader)
        .SetVector("color", { 0.95f, 0.78f, 0.35f })
        .SetFloat("roughness", 0.05f));
    AddTeapot( -3.927f, -0.927f,   -70.9f, AddMaterial(g_MetalShader)
        .SetVector("color", { 0.95f, 0.93f, 0.88f })
        .SetFloat("roughness", 0.08f));
    AddTeapot( 12.496f,  2.642f,  -117.7f, AddMaterial(g_MetalShader)
        .SetVector("color", { 0.66f, 0.61f, 0.53f })
        .SetFloat("roughness", 0.12f));
}

// A value in [0, 1) from a number, the same on every run: the grid's turns and colors vary from cell to cell
// without changing from frame to frame. This is the hash the shaders use for their own sampling.
static float Hashed(uint32_t value)
{
    value = value * 747796405u + 2891336453u;
    value = ((value >> ((value >> 28) + 4u)) ^ value) * 277803737u;
    value = (value >> 22) ^ value;

    return (float)(value & 0xFFFFFFu) / 16777216.0f;
}

static float Saturate(float value)
{
    return value < 0.0f ? 0.0f : (value > 1.0f ? 1.0f : value);
}

// A color from a hue, a saturation and a value. Hue alone gives a wall of neon, so the grid varies all three.
static Vec3 HsvColor(float hue, float saturation, float value)
{
    const float h    = (hue - std::floor(hue)) * 6.0f;
    const Vec3  ramp = { Saturate(std::fabs(h - 3.0f) - 1.0f), Saturate(2.0f - std::fabs(h - 2.0f)), Saturate(2.0f - std::fabs(h - 4.0f)) };
    const float base = 1.0f - saturation;

    return { value * (base + saturation * ramp.x), value * (base + saturation * ramp.y), value * (base + saturation * ramp.z) };
}

// One teapot per cell over the whole floor, each with its own turn and material. The spacing is what two need when
// both lie spout-and-handle along it, the worst case: the model is 6.4 wide against 4.0 deep.
static void CreateTeapotGrid()
{
    const int   cells   = 13;
    const float spacing = 2.5f;
    const float origin  = -0.5f * (cells - 1) * spacing;

    for (int row = 0; row < cells; row++)
    {
        for (int column = 0; column < cells; column++)
        {
            const uint32_t index = (uint32_t)(row * cells + column);
            const float    x     = origin + column * spacing;
            const float    z     = origin + row * spacing;

            // A different irrational step along each axis puts a teapot's four neighbors 0.24, 0.38, 0.62 and 0.85
            // of the way around the wheel from it. Random hues, or one sequence walked across both axes, leave
            // neighbors that match, which a grid makes easy to spot.
            const float hue = column * 0.6180339887f + row * 0.2360679775f;

            // Everything else is hashed, which is what stops the hue lattice from reading as a pattern.
            const float saturation = Hashed(index * 5u + 1u);
            const float value      = Hashed(index * 5u + 2u);
            const float pick       = Hashed(index * 5u + 3u);
            const float rough      = Hashed(index * 5u + 4u);

            // A fixed step per teapot, one full revolution over the grid: a couple of degrees along a row, a little
            // under thirty along a column. It reads as a sweep rather than as every teapot pointing its own way.
            const float yaw = index * (360.0f / (cells * cells));

            if (pick < 0.30f)
            {
                // A metal reflects most of what lands on it, so its hue only tints an already bright surface.
                AddTeapot(x, z, yaw, AddMaterial(g_MetalShader)
                    .SetVector("color", HsvColor(hue, 0.10f + 0.35f * saturation, 0.65f + 0.35f * value))
                    .SetFloat("roughness", 0.02f + 0.35f * rough));
            }
            else if (pick < 0.45f)
            {
                // Glass is the dearest to trace, so it takes the smallest share of the cells, and squaring the draw
                // leaves most of them clear and a few frosted. Roughness stops at 0.3: this is a surface scatterer
                // with single scattering, so a wider lobe loses energy at each of the four interfaces a view ray
                // crosses and reads as a dark lump rather than milk. Absorption comes down with it for the same reason.
                const float frost     = Hashed(index + 900000u);
                const float roughness = 0.30f * frost * frost;

                AddTeapot(x, z, yaw, AddMaterial(g_GlassShader)
                    .SetVector("color", HsvColor(hue, 0.55f + 0.45f * saturation, 0.75f + 0.25f * value))
                    .SetFloat("ior", 1.45f + 0.20f * rough)
                    .SetFloat("extinction", (12.0f + 8.0f * value) * (1.0f - 1.60f * roughness))
                    .SetFloat("roughness", roughness));
            }
            else if (pick < 0.90f)
            {
                AddTeapot(x, z, yaw, AddMaterial(g_DiffuseShader)
                    .SetVector("color", HsvColor(hue, 0.40f + 0.55f * saturation, 0.30f + 0.60f * value))
                    .SetFloat("roughness", 0.05f + 0.60f * rough));
            }
            else if (pick < 0.95f)
            {
                AddTeapot(x, z, yaw, AddMaterial(g_DiffuseShader)
                    .SetVector("color", HsvColor(0, 0, 0.30f + 0.60f * value))
                    .SetFloat("roughness", 0.05f));
            }
            else if (pick < 0.96f)
            {
                AddTeapot(x, z, yaw, AddMaterial(g_DiffuseShader)
                    .SetVector("color", Vec3(0.0f, 0.0f, 0.1f))
                    .SetFloat("roughness", 0.05f));
            }
            else
            {
                AddTeapot(x, z, yaw, AddMaterial(g_DiffuseShader)
                    .SetVector("color", HsvColor(0, 0, 1))
                    .SetFloat("roughness", 0.01f)
                    .SetTexture("BaseColorMap", g_MarbleTextureSlot)
                    .SetVector("uvScale", { 2.0f, 2.0f }));
            }
        }
    }
}

// The scene before the teapots: the primitive meshes spread over the ground, a material each. The ground
// itself comes from CreateInstances, which picks this or one of the teapot layouts.
static void CreatePrimitiveInstances()
{
    InstanceDescription cube1;
    cube1.mesh = MeshCube;
    cube1.transform = Transform::Translation({ -3.2f, 1.0f, -0.6f }) * Transform::RotationY(Radians(25.0f));
    cube1.material = &AddMaterial(g_DiffuseShader)
        .SetVector("color", { 1.0f, 1.0f, 1.0f })
        .SetTexture("BaseColorMap", g_CheckerTextureSlot);
    AddInstance(cube1);

    InstanceDescription cube2;
    cube2.mesh = MeshCube;
    cube2.transform = Transform::Translation({ -3.2f, 2.6f, -0.6f }) * Transform::RotationY(Radians(55.0f)) * Transform::Scale({ 0.6f, 0.6f, 0.6f });
    cube2.material = &AddMaterial(g_DiffuseShader).SetVector("color", { 0.55f, 0.36f, 0.17f });
    AddInstance(cube2);

    InstanceDescription sphere0;
    sphere0.mesh = MeshSphere;
    sphere0.transform = Transform::Translation({ 3.6f, 1.0f, -1.0f });
    sphere0.material = &AddMaterial(g_MetalShader).SetFloat("roughness", 0.15f);
    AddInstance(sphere0);

    InstanceDescription sphere1;
    sphere1.mesh = MeshSphere;
    sphere1.transform = Transform::Translation({ -1.2f, 0.75f, 2.6f }) * Transform::Scale({ 0.75f, 0.75f, 0.75f });
    sphere1.material = &AddMaterial(g_DiffuseShader)
        .SetTexture("BaseColorMap", g_MarbleTextureSlot)
        .SetFloat("roughness", 0.0f);
    AddInstance(sphere1);

    InstanceDescription sphere2;
    sphere2.mesh = MeshSphere;
    sphere2.transform = Transform::Translation({ 0.2f, 1.3f, -1.4f }) * Transform::Scale({ 1.3f, 1.3f, 1.3f });
    sphere2.material = &AddMaterial(g_GlassShader)
        .SetVector("color", { 0.92f, 0.86f, 0.19f })
        .SetFloat("ior", 1.7f)
        .SetFloat("roughness", 0.25f);
    AddInstance(sphere2);

    InstanceDescription torus;
    torus.mesh = MeshTorus;
    torus.transform = Transform::Translation({ 2.6f, 0.32f, 1.6f }) * Transform::RotationY(Radians(20.0f));
    torus.material = &AddMaterial(g_DiffuseShader).SetVector("color", { 0.80f, 0.55f, 0.15f });
    AddInstance(torus);

    InstanceDescription quad;
    quad.mesh = MeshQuad;
    quad.transform = Transform::Translation({ 1.8f, 1.6f, -4.2f }) * Transform::RotationY(Radians(-15.0f)) * Transform::RotationX(Radians(90.0f)) * Transform::Scale({ 1.6f, 1.0f, 1.6f });
    quad.material = &AddMaterial(g_DiffuseShader).SetVector("color", { 0.20f, 0.50f, 0.22f });
    AddInstance(quad);

    InstanceDescription sphere3;
    sphere3.mesh = MeshSphere;
    sphere3.transform = Transform::Translation({ 0.35f, 0.55f, 2.95f }) * Transform::Scale({ 0.55f, 0.55f, 0.55f });
    sphere3.material = &AddMaterial(g_GlassShader)
        .SetVector("color", { 0.98f, 0.98f, 0.98f })
        .SetFloat("roughness", 0.0f);
    AddInstance(sphere3);

    InstanceDescription cube4;
    cube4.mesh = MeshCube;
    cube4.transform = Transform::Translation({ -3.3f, 0.45f, 2.3f }) * Transform::RotationY(Radians(-20.0f)) * Transform::Scale({ 0.45f, 0.45f, 0.45f });
    cube4.material = &AddMaterial(g_GlassShader)
        .SetVector("color", { 0.55f, 0.75f, 0.95f })
        .SetFloat("ior", 1.45f)
        .SetFloat("extinction", 1.2f)
        .SetFloat("roughness", 0.35f);
    AddInstance(cube4);

    InstanceDescription torus2;
    torus2.mesh = MeshTorus;
    torus2.transform = Transform::Translation({ -2.0f, 0.144f, 4.3f }) * Transform::RotationY(Radians(-35.0f)) * Transform::Scale({ 0.45f, 0.45f, 0.45f });
    torus2.material = &AddMaterial(g_GlassShader)
        .SetVector("color", { 0.85f, 0.15f, 0.2f })
        .SetFloat("ior", 1.55f)
        .SetFloat("extinction", 3.0f)
        .SetFloat("roughness", 0.0f);
    AddInstance(torus2);

    InstanceDescription sphere4;
    sphere4.mesh = MeshSphere;
    sphere4.transform = Transform::Translation({ 4.4f, 0.6f, 2.7f }) * Transform::Scale({ 0.6f, 0.6f, 0.6f });
    sphere4.material = &AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.05f, 0.15f, 0.55f })
        .SetFloat("ior", 1.974f)
        .SetFloat("roughness", 0.15f);
    AddInstance(sphere4);

    InstanceDescription sphere5;
    sphere5.mesh = MeshSphere;
    sphere5.transform = Transform::Translation({ 2.0f, 0.5f, -0.8f }) * Transform::Scale({ 0.5f, 0.5f, 0.5f });
    sphere5.material = &AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.45f, 0.3f, 0.6f })
        .SetFloat("roughness", 0.4f);
    AddInstance(sphere5);

    InstanceDescription cube5;
    cube5.mesh = MeshCube;
    cube5.transform = Transform::Translation({ 5.2f, 1.0f, -2.4f }) * Transform::RotationY(Radians(15.0f)) * Transform::Scale({ 0.35f, 1.0f, 0.35f });
    cube5.material = &AddMaterial(g_GlassShader)
        .SetVector("color", { 0.3f, 0.7f, 0.35f })
        .SetFloat("ior", 1.52f)
        .SetFloat("extinction", 2.0f)
        .SetFloat("roughness", 0.05f);
    AddInstance(cube5);

    InstanceDescription cylinder1;
    cylinder1.mesh = MeshCylinder;
    cylinder1.transform = Transform::Translation({ -1.7f, 1.2f, -3.6f }) * Transform::Scale({ 0.4f, 1.2f, 0.4f });
    cylinder1.material = &AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.9f, 0.9f, 0.87f })
        .SetFloat("roughness", 0.2f);
    AddInstance(cylinder1);

    InstanceDescription cylinder2;
    cylinder2.mesh = MeshCylinder;
    cylinder2.transform = Transform::Translation({ 3.2f, 0.12f, 4.0f }) * Transform::Scale({ 0.6f, 0.12f, 0.6f });
    cylinder2.material = &AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.03f, 0.03f, 0.035f })
        .SetFloat("roughness", 0.1f);
    AddInstance(cylinder2);

    // Stands on cylinder2, lifted a hair above its top so the two faces don't coincide.
    InstanceDescription cylinder3;
    cylinder3.mesh = MeshCylinder;
    cylinder3.transform = Transform::Translation({ 3.2f, 0.645f, 4.0f }) * Transform::Scale({ 0.3f, 0.4f, 0.3f });
    cylinder3.material = &AddMaterial(g_GlassShader)
        .SetVector("color", { 0.95f, 0.6f, 0.15f })
        .SetFloat("extinction", 1.5f)
        .SetFloat("roughness", 0.0f);
    AddInstance(cylinder3);

    InstanceDescription torus3;
    torus3.mesh = MeshTorus;
    torus3.transform = Transform::Translation({ -4.8f, 0.73f, 1.0f }) * Transform::RotationY(Radians(60.0f)) * Transform::RotationX(Radians(90.0f)) * Transform::Scale({ 0.55f, 0.55f, 0.55f });
    torus3.material = &AddMaterial(g_DiffuseShader)
        .SetVector("color", { 0.6f, 0.04f, 0.04f })
        .SetFloat("ior", 1.6f)
        .SetFloat("roughness", 0.05f);
    AddInstance(torus3);

    InstanceDescription cylinder4;
    cylinder4.mesh = MeshCylinder;
    cylinder4.transform = Transform::Translation({ -0.4f, 0.302f, 4.5f }) * Transform::RotationY(Radians(30.0f)) * Transform::RotationX(Radians(90.0f)) * Transform::Scale({ 0.3f, 0.6f, 0.3f });
    cylinder4.material = &AddMaterial(g_DiffuseShader).SetVector("color", { 0.85f, 0.35f, 0.08f });
    AddInstance(cylinder4);

    InstanceDescription sphere6;
    sphere6.mesh = MeshSphere;
    sphere6.transform = Transform::Translation({ 1.6f, 0.45f, 4.8f }) * Transform::Scale({ 0.45f, 0.45f, 0.45f });
    sphere6.material = &AddMaterial(g_MetalShader)
        .SetVector("color", { 1.0f, 0.766f, 0.336f })
        .SetFloat("roughness", 0.1f);
    AddInstance(sphere6);

    InstanceDescription cube6;
    cube6.mesh = MeshCube;
    cube6.transform = Transform::Translation({ -3.9f, 0.4f, 3.6f }) * Transform::RotationY(Radians(45.0f)) * Transform::Scale({ 0.4f, 0.4f, 0.4f });
    cube6.material = &AddMaterial(g_MetalShader)
        .SetVector("color", { 0.562f, 0.565f, 0.578f })
        .SetFloat("roughness", 0.0f);
    AddInstance(cube6);

    InstanceDescription torus4;
    torus4.mesh = MeshTorus;
    torus4.transform = Transform::Translation({ 7.5f, 0.795f, -3.5f }) * Transform::RotationY(Radians(-50.0f)) * Transform::RotationX(Radians(90.0f)) * Transform::Scale({ 0.6f, 0.6f, 0.6f });
    torus4.material = &AddMaterial(g_MetalShader)
        .SetVector("color", { 0.955f, 0.638f, 0.538f })
        .SetFloat("roughness", 0.3f);
    AddInstance(torus4);

    InstanceDescription cube7;
    cube7.mesh = MeshCube;
    cube7.transform = Transform::Translation({ 9.0f, 0.6f, -2.5f }) * Transform::RotationY(Radians(30.0f)) * Transform::Scale({ 0.6f, 0.6f, 0.6f });
    cube7.material = &AddMaterial(g_MetalShader)
        .SetVector("color", { 0.549f, 0.556f, 0.554f })
        .SetFloat("roughness", 0.0f);
    AddInstance(cube7);

    InstanceDescription sphere7;
    sphere7.mesh = MeshSphere;
    sphere7.transform = Transform::Translation({ -10.5f, 0.8f, -4.5f }) * Transform::Scale({ 0.8f, 0.8f, 0.8f });
    sphere7.material = &AddMaterial(g_MetalShader)
        .SetVector("color", { 0.972f, 0.960f, 0.915f })
        .SetFloat("roughness", 0.2f);
    AddInstance(sphere7);
}

static void CreateInstances()
{
    // The ground keeps its quad. Its uv spans 0 to 1 over the whole 32 units, so the texture is repeated across it.
    InstanceDescription ground;
    ground.mesh = MeshQuad;
    ground.transform = Transform::Scale({ 16.0f, 1.0f, 16.0f });
    ground.material = &AddMaterial(g_DiffuseShader)
        .SetTexture("BaseColorMap", g_TerrainTextureSlot)
        .SetVector("uvScale", { 12.0f, 12.0f });
    AddInstance(ground);

    // One of these. The others stay as they are, ready to be swapped in.
    CreateTeapotGrid();
    //CreateScatteredTeapots();
    //CreatePrimitiveInstances();
}

static void BuildBLASes()
{
    const size_t blasCount = g_Meshes.size();

    std::vector<VkAccelerationStructureGeometryKHR>             geometries(blasCount);
    std::vector<VkAccelerationStructureBuildRangeInfoKHR>       buildRanges(blasCount);
    std::vector<VkAccelerationStructureBuildGeometryInfoKHR>    buildInfos(blasCount);
    std::vector<VkDeviceSize>                                   scratchOffsets(blasCount);

    for (size_t i = 0; i < blasCount; i++)
    {
        const Mesh& mesh = g_Meshes[i];

        VkAccelerationStructureGeometryKHR& geometry = geometries[i];
        geometry = {};
        geometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        // Opaque unless an instance overrides it, as glass does for shadow rays. Its any-hit shader multiplies the
        // shadow ray's transmittance per crossing, so it must run once per triangle.
        geometry.flags = VK_GEOMETRY_OPAQUE_BIT_KHR | VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR;
        geometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        geometry.geometry.triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
        geometry.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        geometry.geometry.triangles.vertexData.deviceAddress = mesh.vertexBuffer.address;
        geometry.geometry.triangles.vertexStride = sizeof(shared::Vertex);
        geometry.geometry.triangles.maxVertex = mesh.vertexCount - 1;
        geometry.geometry.triangles.indexType = VK_INDEX_TYPE_UINT32;
        geometry.geometry.triangles.indexData.deviceAddress = mesh.indexBuffer.address;

        buildRanges[i] = {};
        buildRanges[i].primitiveCount = mesh.indexCount / 3;

        VkAccelerationStructureBuildGeometryInfoKHR& buildInfo = buildInfos[i];
        buildInfo = {};
        buildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        buildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        buildInfo.geometryCount = 1;
        buildInfo.pGeometries = &geometry;
    }

    const VkDeviceSize scratchAlignment = g_VkPhysicalDevices[g_CurrentPhysicalDevice].deviceAccelerationStructureProperties.minAccelerationStructureScratchOffsetAlignment;
    VkDeviceSize scratchSize = 0;

    for (size_t i = 0; i < blasCount; i++)
    {
        VkAccelerationStructureBuildSizesInfoKHR buildSizes = {};
        buildSizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;

        vkGetAccelerationStructureBuildSizesKHR(g_VkDevice, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &buildInfos[i], &buildRanges[i].primitiveCount, &buildSizes);

        AccelerationStructure& blas = g_Meshes[i].blas;
        blas = CreateAccelerationStructure(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, buildSizes.accelerationStructureSize, "BLAS");
        buildInfos[i].dstAccelerationStructure = blas.handle;

        scratchOffsets[i] = scratchSize;
        scratchSize = AlignUp(scratchSize + buildSizes.buildScratchSize, scratchAlignment);
    }

    Buffer scratch = CreateBuffer(scratchSize + scratchAlignment, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, "BLAS Scratch");
    VkDeviceAddress scratchBase = AlignUp(scratch.address, scratchAlignment);

    std::vector<const VkAccelerationStructureBuildRangeInfoKHR*> buildRangePointers(blasCount);

    for (size_t i = 0; i < blasCount; i++)
    {
        buildInfos[i].scratchData.deviceAddress = scratchBase + scratchOffsets[i];
        buildRangePointers[i] = &buildRanges[i];
    }

    VkCommandBuffer commandBuffer = BeginOneTimeCommands();

    vkCmdBuildAccelerationStructuresKHR(commandBuffer, (uint32_t)blasCount, buildInfos.data(), buildRangePointers.data());

    VkMemoryBarrier memoryBarrier = {};
    memoryBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    memoryBarrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    memoryBarrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;

    vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &memoryBarrier, 0, nullptr, 0, nullptr);

    EndOneTimeCommands(commandBuffer);

    DestroyBuffer(scratch);
}

static VkAccelerationStructureGeometryKHR GetTLASGeometry(VkDeviceAddress instanceData)
{
    VkAccelerationStructureGeometryKHR geometry = {};
    geometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    geometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    geometry.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    geometry.geometry.instances.data.deviceAddress = instanceData;

    return geometry;
}

static VkAccelerationStructureBuildGeometryInfoKHR GetTLASBuildInfo(const VkAccelerationStructureGeometryKHR* geometry)
{
    VkAccelerationStructureBuildGeometryInfoKHR buildInfo = {};
    buildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    buildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    buildInfo.geometryCount = 1;
    buildInfo.pGeometries = geometry;

    return buildInfo;
}

static void CreateTLAS()
{
    const VkDeviceSize instanceBufferSize = g_Instances.size() * sizeof(VkAccelerationStructureInstanceKHR);

    g_InstanceBuffers.resize(g_MaxFramesInFlight);

    for (Buffer& instanceBuffer : g_InstanceBuffers)
        instanceBuffer = CreateBuffer(instanceBufferSize, VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, "TLAS Instances");

    const VkAccelerationStructureGeometryKHR geometry = GetTLASGeometry(0);
    const VkAccelerationStructureBuildGeometryInfoKHR buildInfo = GetTLASBuildInfo(&geometry);

    uint32_t instanceCount = (uint32_t)g_Instances.size();

    VkAccelerationStructureBuildSizesInfoKHR buildSizes = {};
    buildSizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;

    vkGetAccelerationStructureBuildSizesKHR(g_VkDevice, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &buildInfo, &instanceCount, &buildSizes);

    g_Tlas = CreateAccelerationStructure(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, buildSizes.accelerationStructureSize, "TLAS");

    const VkDeviceSize scratchAlignment = g_VkPhysicalDevices[g_CurrentPhysicalDevice].deviceAccelerationStructureProperties.minAccelerationStructureScratchOffsetAlignment;
    g_TlasScratch = CreateBuffer(buildSizes.buildScratchSize + scratchAlignment, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, "TLAS Scratch");
    g_TlasScratchAddress = AlignUp(g_TlasScratch.address, scratchAlignment);
}

void BuildTLAS(VkCommandBuffer commandBuffer, size_t frame)
{
    const Buffer& instanceBuffer = g_InstanceBuffers[frame];
    VkAccelerationStructureInstanceKHR* instances = (VkAccelerationStructureInstanceKHR*)instanceBuffer.mapped;

    for (uint32_t i = 0; i < g_Instances.size(); i++)
    {
        const InstanceDescription& source = g_Instances[i];

        VkAccelerationStructureInstanceKHR instance = {};
        memcpy(instance.transform.matrix, source.transform.m, sizeof(instance.transform.matrix));
        instance.instanceCustomIndex = i;
        instance.instanceShaderBindingTableRecordOffset = i * shared::RAY_TYPE_COUNT;
        instance.mask = 0xFF;
        instance.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;

        // Non-opaque so rays run the surface's any-hit shader, as shadow rays do for glass; radiance rays force
        // everything opaque.
        const RayTracingSurfaceShader* shader = source.material != nullptr ? source.material->Shader() : nullptr;

        if (shader != nullptr && !shader->IsOpaque())
            instance.flags |= VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR;

        instance.accelerationStructureReference = g_Meshes[source.mesh].blas.address;

        instances[i] = instance;
    }

    const VkAccelerationStructureGeometryKHR geometry = GetTLASGeometry(instanceBuffer.address);

    VkAccelerationStructureBuildGeometryInfoKHR buildInfo = GetTLASBuildInfo(&geometry);
    buildInfo.dstAccelerationStructure = g_Tlas.handle;
    buildInfo.scratchData.deviceAddress = g_TlasScratchAddress;

    VkAccelerationStructureBuildRangeInfoKHR buildRange = {};
    buildRange.primitiveCount = (uint32_t)g_Instances.size();

    const VkAccelerationStructureBuildRangeInfoKHR* buildRangePointer = &buildRange;

    VkMemoryBarrier memoryBarrier = {};
    memoryBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    memoryBarrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    memoryBarrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;

    vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, 0, 1, &memoryBarrier, 0, nullptr, 0, nullptr);

    vkCmdBuildAccelerationStructuresKHR(commandBuffer, 1, &buildInfo, &buildRangePointer);

    memoryBarrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    memoryBarrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;

    vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, 0, 1, &memoryBarrier, 0, nullptr, 0, nullptr);
}

// The hit record of each instance: its material's surface shader and local data, with the buffers of its mesh.
void GetHitRecords(RayTracingHitRecords& hitRecords)
{
    hitRecords.Clear();

    std::vector<uint8_t> localData;
    ShaderProperties     meshProperties; // the one thing in a record the material doesn't decide: the instance's mesh

    for (const InstanceDescription& instance : g_Instances)
    {
        if (instance.material == nullptr)
        {
            hitRecords.Add(nullptr, nullptr);
            continue;
        }

        const Mesh& mesh = g_Meshes[instance.mesh];

        meshProperties.SetBuffer("Vertices", mesh.vertexBuffer.address);
        meshProperties.SetBuffer("Indices", mesh.indexBuffer.address);

        instance.material->WriteLocalData(localData, &meshProperties);

        hitRecords.Add(instance.material->Shader(), localData.data());
    }
}

bool CreateRayTracingScene(const RayTracingGlobalResources& globals, DescriptorHeap& resourceHeap)
{
    // Before the shaders: the white texture is one of the defaults a material of a shader starts with.
    if (!CreateTextures(resourceHeap) || !CreateSurfaceShaders(globals))
        return false;

    CreateMeshes();
    CreateInstances();
    BuildBLASes();
    CreateTLAS();

    return true;
}

void DestroyRayTracingScene()
{
    DestroyAccelerationStructure(g_Tlas);
    DestroyBuffer(g_TlasScratch);
    g_TlasScratchAddress = 0;

    for (Buffer& instanceBuffer : g_InstanceBuffers)
        DestroyBuffer(instanceBuffer);

    g_InstanceBuffers.clear();

    for (Mesh& mesh : g_Meshes)
    {
        DestroyAccelerationStructure(mesh.blas);
        DestroyBuffer(mesh.vertexBuffer);
        DestroyBuffer(mesh.indexBuffer);
    }

    for (Image& texture : g_Textures)
        DestroyImage(texture);

    g_Textures.clear();
    g_WhiteTextureSlot = UINT32_MAX;
    g_CheckerTextureSlot = UINT32_MAX;
    g_MarbleTextureSlot = UINT32_MAX;

    g_Meshes.clear();
    g_Instances.clear();
    g_Materials.clear();

    g_DiffuseShader.Destroy();
    g_MetalShader.Destroy();
    g_GlassShader.Destroy();
}
#endif
