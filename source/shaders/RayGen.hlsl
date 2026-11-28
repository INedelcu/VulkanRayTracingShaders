#include "Common.hlsli"

// Input
RaytracingAccelerationStructure AccelStruct : register(t0, space1);


TextureCube<float4> EnvironmentMap : register(t1, space1);

SamplerState LinearSampler : register(s0, space1);

// Output
RWTexture2D<float4> Accumulation : register(u1, space1);
RWTexture2D<float4> Output : register(u2, space1);

static const uint   kMaxPathSegments = 12;
static const float  kExposure        = 0.9f;

// The share of sunlight reaching origin along direction, a point of the sun disc the hit shader picked: 0 behind an
// opaque surface, the glass's tint behind glass, 1 in the open. Glass is non-opaque only for shadow rays, so its
// any-hit shader filters them without stopping them.
float3 SunVisibility(float3 origin, float3 direction)
{
    RayDesc ray;
    ray.Origin    = origin;
    ray.Direction = direction;
    ray.TMin      = 0.0f;
    ray.TMax      = 10000.0f;

    ShadowPayload payload;
    payload.visibility    = 0.0f;
    payload.transmittance = float3(1.0f, 1.0f, 1.0f);
    payload.opticalDepth  = float3(0.0f, 0.0f, 0.0f);
    TraceRay(AccelStruct, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER, 0xFF, RAY_TYPE_SHADOW, RAY_TYPE_COUNT, RAY_TYPE_SHADOW, ray, payload);

    // A negative depth is an unpaired crossing, not a gain: glass only takes light away.
    return payload.visibility * payload.transmittance * exp(-max(payload.opticalDepth, 0.0f));
}

// Khronos PBR Neutral (2024): base colors stay as authored under neutral light; only the top of the range is compressed.
float3 PbrNeutral(float3 color)
{
    const float specularFloor    = 0.04f; // the reflection every dielectric adds, removed so an albedo of 0.8 maps to 0.8
    const float startCompression = 0.8f - specularFloor;
    const float desaturation     = 0.15f;

    // The specular floor fades in over a quadratic toe, so values near black are not pushed below zero.
    float x      = min(color.r, min(color.g, color.b));
    float offset = x < 2.0f * specularFloor ? x - x * x / (4.0f * specularFloor) : specularFloor;
    color -= offset;

    float peak = max(color.r, max(color.g, color.b));

    if (peak < startCompression)
        return color;

    const float d = 1.0f - startCompression;
    float newPeak = 1.0f - d * d / (peak + d - startCompression);
    color *= newPeak / peak;

    // The more a color was compressed, the more it is blended toward white.
    float g = 1.0f - 1.0f / (desaturation * (peak - newPeak) + 1.0f);

    return lerp(color, newPeak, g);
}

RayDesc CameraRay(float2 pixelPosition)
{
    float2 ndc        = pixelPosition / float2(DispatchRaysDimensions().xy) * 2.0f - 1.0f;
    float  tanHalfFov = Frame.cameraPosition.w;
    float  aspect     = Frame.cameraRight.w;

    RayDesc ray;
    ray.Origin    = Frame.cameraPosition.xyz;
    ray.Direction = normalize(Frame.cameraForward.xyz + Frame.cameraRight.xyz * (ndc.x * tanHalfFov * aspect) - Frame.cameraUp.xyz * (ndc.y * tanHalfFov));
    ray.TMin      = 0.0f;
    ray.TMax      = 10000.0f;

    return ray;
}

float3 TracePath(RayDesc ray, inout uint rng)
{
    float3 radiance   = float3(0.0f, 0.0f, 0.0f);
    float3 throughput = float3(1.0f, 1.0f, 1.0f);
    uint   flags      = kFlagSpecularPath;
    float  pathAlpha  = 0.0f;

    for (uint segment = 0; segment < kMaxPathSegments; segment++)
    {
        RadiancePayload payload;
        payload.emitted      = float3(0.0f, 0.0f, 0.0f);
        payload.direct       = float3(0.0f, 0.0f, 0.0f);
        payload.sunDirection = float3(0.0f, 0.0f, 0.0f);
        payload.weight       = float3(0.0f, 0.0f, 0.0f);
        payload.origin       = float3(0.0f, 0.0f, 0.0f);
        payload.direction    = float3(0.0f, 0.0f, 0.0f);
        payload.rngState     = rng;
        payload.flags        = flags;
        payload.pathAlpha    = pathAlpha;
        // Opaque for these rays: glass refracts them in its closest-hit shader, its any-hit shader is for shadow rays.
        TraceRay(AccelStruct, RAY_FLAG_FORCE_OPAQUE, 0xFF, RAY_TYPE_RADIANCE, RAY_TYPE_COUNT, RAY_TYPE_RADIANCE, ray, payload);
        rng       = payload.rngState;
        flags     = payload.flags;
        pathAlpha = payload.pathAlpha;

        radiance += throughput * payload.emitted;

        if (any(payload.direct > 0.0f))
            radiance += throughput * payload.direct * SunVisibility(payload.origin, payload.sunDirection);

        throughput *= payload.weight;

        if (all(throughput == 0.0f))
            break;

        // Russian roulette from the third segment on.
        if (segment >= 2)
        {
            float survival = saturate(max(throughput.r, max(throughput.g, throughput.b)));

            if (Random(rng) >= survival)
                break;

            throughput /= survival;
        }

        ray.Origin    = payload.origin;
        ray.Direction = payload.direction;
    }

    return radiance;
}

[shader("raygeneration")]
void RayGen()
{
    uint2  pixel = DispatchRaysIndex().xy;
    uint   rng   = PcgHash(PcgHash(pixel.x + PcgHash(pixel.y)) + Frame.frameIndex);
    float3 color = TracePath(CameraRay(float2(pixel) + Frame.jitter), rng);

    // Running average: frame n gets weight 1 / (n + 1).
    if (Frame.accumulatedFrames > 0)
        color = lerp(Accumulation[pixel].rgb, color, 1.0f / (Frame.accumulatedFrames + 1));

    Accumulation[pixel] = float4(color, 1.0f);
    Output[pixel]       = float4(PbrNeutral(color * kExposure), 1.0f);
}

[shader("miss")]
void MissRadiance(inout RadiancePayload payload)
{
    payload.emitted = EnvironmentMap.SampleLevel(LinearSampler, WorldRayDirection(), 0.0f).rgb;
}

[shader("miss")]
void MissShadow(inout ShadowPayload payload)
{
    payload.visibility = 1.0f;
}
