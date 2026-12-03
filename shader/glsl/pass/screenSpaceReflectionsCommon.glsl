#ifndef VL_SCREEN_SPACE_REFLECTIONS_COMMON_GLSL
#define VL_SCREEN_SPACE_REFLECTIONS_COMMON_GLSL

#include "../common/commonUbo.glsl"
#include "../common/lighting.glsl"
#include "../engine/gbufferCodec.glsl"
#include "../engine/decalComposite.glsl"

layout(set = 3, binding = 1) uniform sampler2D sceneDepth;
layout(set = 3, binding = 4) uniform sampler2D gbufferA;
layout(set = 3, binding = 5) uniform sampler2D gbufferB;
layout(set = 3, binding = 6) uniform sampler2D gbufferC;
layout(set = 3, binding = 7) uniform sampler2D gbufferVelocity;
layout(set = 3, binding = 8) uniform sampler2D selectionMask;
layout(set = 3, binding = 9) uniform sampler2D dbufferA;
layout(set = 3, binding = 10) uniform sampler2D dbufferB;
layout(set = 3, binding = 11) uniform sampler2D dbufferC;
layout(set = 3, binding = 12) uniform sampler2D dbufferD;
layout(set = 3, binding = 13) uniform sampler2D dbufferMask;

const float SsrMirrorRoughness = 0.10;

bool InsideScreen(vec2 uv)
{
    return all(greaterThanEqual(uv, vec2(0.0))) && all(lessThan(uv, vec2(1.0)));
}

vec3 ReconstructWorld(vec2 uv, float deviceDepth)
{
    vec4 world = uboVP.invViewProjection * vec4(uv * 2.0 - 1.0, deviceDepth, 1.0);
    return world.xyz / world.w;
}

float ViewDepth(float deviceDepth)
{
    vec4 view = uboVP.invProjection * vec4(0.0, 0.0, deviceDepth, 1.0);
    return abs(view.z / view.w);
}

bool PreviousSsrPixel(vec2 uv, vec3 position, ivec2 extent,
    out vec2 previousUv, out float previousDeviceDepth)
{
    vec4 clip = uboVP.previousViewProjection * vec4(position, 1.0);
    if (clip.w <= 0.0) return false;
    vec3 ndc = clip.xyz / clip.w;
    if (ndc.z < 0.0 || ndc.z >= 1.0) return false;

    ivec2 pixel = ivec2(uv * vec2(extent));
    previousUv = ndc.xy * 0.5 + 0.5;
    bool forwardPixel = texelFetch(selectionMask, pixel, 0).g > 0.5;
    uint flags = DecodeGBufferFlags(texelFetch(gbufferB, pixel, 0).a);
    if (!forwardPixel && (flags & GBUFFER_HAS_VELOCITY_MASK) != 0u)
        previousUv = uv - texelFetch(gbufferVelocity, pixel, 0).xy;
    previousDeviceDepth = ndc.z;
    return InsideScreen(previousUv);
}

bool LoadSsrSurface(ivec2 pixel, out MaterialSurface surface)
{
    if (texelFetch(selectionMask, pixel, 0).g > 0.5)
        return false;
    vec4 packedSurface = texelFetch(gbufferB, pixel, 0);
    if (DecodeGBufferShadingModel(packedSurface.a) != SHADING_MODEL_DEFAULT_LIT)
        return false;

    vec4 packedColor = texelFetch(gbufferC, pixel, 0);
    surface = CreateDefaultMaterialSurface();
    surface.worldNormal = DecodeGBufferDirection(texelFetch(gbufferA, pixel, 0).rgb);
    surface.metallic = packedSurface.r;
    surface.specular = packedSurface.g;
    surface.roughness = packedSurface.b;
    surface.baseColor = packedColor.rgb;
    surface.ambientOcclusion = packedColor.a;
    ApplyDecalDBuffer(surface, texelFetch(dbufferA, pixel, 0), texelFetch(dbufferB, pixel, 0),
        texelFetch(dbufferC, pixel, 0), texelFetch(dbufferD, pixel, 0), texelFetch(dbufferMask, pixel, 0));
    return surface.metallic > 0.0 || surface.specular > 0.0;
}

#endif
