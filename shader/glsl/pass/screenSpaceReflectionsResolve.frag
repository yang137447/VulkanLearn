#version 450

#include "screenSpaceReflectionsCommon.glsl"

layout(location = 0) in vec2 inUV;
layout(location = 0) out vec4 outColor;
layout(location = 1) out vec4 outReflectionHistory;

layout(std140, set = 1, binding = 0) uniform UBOMIParameters {
    float u_ssrHistoryWeight;
};

layout(set = 3, binding = 0) uniform sampler2D opaqueColor;
layout(set = 3, binding = 2) uniform sampler2D traceReflection;
layout(set = 3, binding = 3) uniform sampler2D traceReceiver;
layout(set = 3, binding = 14) uniform sampler2D historyReflection;
layout(set = 3, binding = 15) uniform sampler2D historyReceiver;

bool CompatibleSsrReceiver(vec4 receiver, vec4 other, vec3 normal, float expectedLogDepth, float depthLimit)
{
    return other.a > 0.0 && abs(other.a - expectedLogDepth) <= depthLimit &&
        abs(other.b - receiver.b) <= 0.04 &&
        dot(normal, DecodeOctahedralDirection(other.rg)) >= 0.96;
}

vec4 FilterRoughReflection(ivec2 pixel, ivec2 extent, vec4 receiver, vec3 position, vec4 center)
{
    vec3 normal = DecodeOctahedralDirection(receiver.rg);
    vec4 sum = center * 4.0;
    float weightSum = 4.0;
    vec4 lower = center;
    vec4 upper = center;
    int stride = 1 + int(floor(receiver.b * 4.0));
    for (int offsetY = -1; offsetY <= 1; ++offsetY)
    {
        for (int offsetX = -1; offsetX <= 1; ++offsetX)
        {
            if (offsetX == 0 && offsetY == 0) continue;
            ivec2 neighbor = pixel + ivec2(offsetX, offsetY) * stride;
            if (any(lessThan(neighbor, ivec2(0))) || any(greaterThanEqual(neighbor, extent)))
                continue;
            vec4 neighborReceiver = texelFetch(traceReceiver, neighbor, 0);
            if (neighborReceiver.b <= SsrMirrorRoughness ||
                !CompatibleSsrReceiver(receiver, neighborReceiver, normal, receiver.a, 0.035))
                continue;
            vec4 sampleValue = texelFetch(traceReflection, neighbor, 0);
            float weight = offsetX != 0 && offsetY != 0 ? 0.5 : 1.0;
            sum += sampleValue * weight;
            weightSum += weight;
            lower = min(lower, sampleValue);
            upper = max(upper, sampleValue);
        }
    }
    vec4 filtered = sum / weightSum;
    if (upper.a <= 0.0 || u_ssrHistoryWeight <= 0.0)
        return filtered;

    // 在接收面处重投影滤波结果；射线命中处的历史 HDR 由前一 pass 独立处理。
    vec2 previousUv;
    float previousDeviceDepth;
    if (!PreviousSsrPixel(inUV, position, extent, previousUv, previousDeviceDepth))
        return filtered;
    ivec2 previousPixel = ivec2(previousUv * vec2(extent));
    vec4 previousReceiver = texelFetch(historyReceiver, previousPixel, 0);
    if (previousReceiver.b <= SsrMirrorRoughness || !CompatibleSsrReceiver(receiver,
        previousReceiver, normal, log2(1.0 + ViewDepth(previousDeviceDepth)), 0.05))
        return filtered;

    vec4 history = texelFetch(historyReflection, previousPixel, 0);
    float coverageChange = abs(history.a - filtered.a);
    float historyWeight = clamp(u_ssrHistoryWeight, 0.0, 0.95) *
        (1.0 - smoothstep(0.12, 0.48, coverageChange));
    return mix(filtered, clamp(history, lower, upper), historyWeight);
}

void main()
{
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    outColor = texelFetch(opaqueColor, pixel, 0);
    outReflectionHistory = vec4(0.0);
    if (uboVP.frameHistoryAvailable == 0u || uboVP.debugViewMode != 0)
        return;
    vec4 receiver = texelFetch(traceReceiver, pixel, 0);
    if (receiver.a <= 0.0)
        return;

    float deviceDepth = texelFetch(sceneDepth, pixel, 0).r;
    vec3 position = ReconstructWorld(inUV, deviceDepth);
    vec4 reflection = texelFetch(traceReflection, pixel, 0);
    if (receiver.b > SsrMirrorRoughness)
        reflection = FilterRoughReflection(pixel, textureSize(sceneDepth, 0), receiver, position, reflection);
    if (reflection.a <= 0.0)
        return;

    MaterialSurface surface;
    if (!LoadSsrSurface(pixel, surface))
        return;
    outReflectionHistory = reflection;
    vec3 viewDirection = normalize(uboVP.cameraPosition - position);
    vec3 fallback = CalculateSpecularIbl(surface.worldNormal, viewDirection, surface.baseColor,
        surface.roughness, surface.metallic, surface.specular);
    vec3 f0 = mix(vec3(0.08 * surface.specular), surface.baseColor, surface.metallic);
    vec2 brdf = SampleEnvironmentBrdf(max(dot(surface.worldNormal, viewDirection), 0.0), surface.roughness);
    // 反射 RGB 已乘覆盖率。仅替换相同覆盖率的间接镜面项，不二次乘权。
    outColor.rgb = max(outColor.rgb + (reflection.rgb * (f0 * brdf.x + brdf.y) -
        reflection.a * fallback) * surface.ambientOcclusion, vec3(0.0));
}
