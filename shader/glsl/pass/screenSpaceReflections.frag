#version 450

#include "screenSpaceReflectionsCommon.glsl"
#include "ssrDepthPyramidLayout.glsl"

layout(location = 0) in vec2 inUV;
layout(location = 0) out vec4 outTrace;
layout(location = 1) out vec4 outReceiver;

layout(std140, set = 1, binding = 0) uniform UBOMIParameters {
    vec4 u_ssrParams;
    float u_ssrUseHiZ;
};

layout(set = 3, binding = 2) uniform sampler2D historyColor;
layout(set = 3, binding = 3) uniform sampler2D historyDepth;
layout(set = 3, binding = 14) uniform sampler2D depthBounds;

const int SsrStepCount = 48;

float ScreenEdgeWeight(vec2 uv)
{
    vec2 edge = min(uv, 1.0 - uv);
    return smoothstep(0.0, 0.06, min(edge.x, edge.y));
}

bool ProjectRay(vec4 clip, out vec2 uv, out float rayDepth)
{
    if (clip.w <= 0.0) return false;
    vec3 ndc = clip.xyz / clip.w;
    uv = ndc.xy * 0.5 + 0.5;
    if (!InsideScreen(uv) || ndc.z < 0.0 || ndc.z >= 1.0) return false;
    rayDepth = ndc.z;
    return true;
}

float SsrStepDistance(int stepIndex, float distanceLimit)
{
    float fraction = float(stepIndex) / float(SsrStepCount);
    return distanceLimit * fraction * fraction;
}

bool SkipSsrDepthBlock(vec4 clipOrigin, vec4 clipDirection, ivec2 extent,
    vec2 firstPixel, float firstDepth, float endDistance, inout bool wasInFront)
{
    vec2 endUv;
    float endDepth;
    if (!ProjectRay(clipOrigin + endDistance * clipDirection, endUv, endDepth))
        return false;
    vec2 endPixel = endUv * vec2(extent);
    ivec2 begin = ivec2(firstPixel);
    ivec2 end = ivec2(endPixel);
    int differentBits = (begin.x ^ end.x) | (begin.y ^ end.y);
    if (differentBits >= (1 << SsrDepthLevelCount)) return false;
    int level = max(1, 1 + findMSB(differentBits));
    int side = 1 << level;
    ivec2 tile = begin / side;
    vec2 tileStart = vec2(tile * side);
    vec2 tileEnd = min(tileStart + float(side), vec2(extent));
    if (any(lessThanEqual(min(firstPixel, endPixel), tileStart + 0.001)) ||
        any(greaterThanEqual(max(firstPixel, endPixel), tileEnd - 0.001)))
        return false;

    // 正 W 的投影线段在同一个 tile 内，设备深度也单调；只在整个区间
    // 都能证明在前方（或已在后方且整段仍在后方）时跳过原始步进点。
    vec2 bounds = texelFetch(depthBounds, SsrDepthLevelOffset(extent, level) + tile, 0).rg;
    const float depthMargin = 2.0e-6;
    if (max(firstDepth, endDepth) + depthMargin < bounds.x)
    {
        wasInFront = true;
        return true;
    }
    return !wasInFront && min(firstDepth, endDepth) - depthMargin >= bounds.y;
}

bool TraceReflection(vec3 origin, vec3 direction, ivec2 extent, out vec2 hitUv, out float hitDepth)
{
    const int refineCount = 5;
    vec4 clipOrigin = uboVP.viewProjection * vec4(origin, 1.0);
    vec4 clipDirection = uboVP.viewProjection * vec4(direction, 0.0);
    float lastDistance = 0.0;
    bool wasInFront = true;
    float distanceLimit = max(u_ssrParams.z, 1.0);
    float thickness = max(u_ssrParams.w, 0.01);
    bool useHiZ = u_ssrUseHiZ > 0.5 && min(extent.x, extent.y) >= 4;

    // cm 视距步进，近处更密；只接受由可见深度前方跨入其后的交点。
    for (int stepIndex = 1; stepIndex <= SsrStepCount; ++stepIndex)
    {
        float distance = SsrStepDistance(stepIndex, distanceLimit);
        vec2 rayUv;
        float rayDepth;
        if (!ProjectRay(clipOrigin + distance * clipDirection, rayUv, rayDepth))
            return false;
        vec2 rayPixel = rayUv * vec2(extent);
        if (useHiZ && ((stepIndex - 1) & 3) == 0)
        {
            int blockEnd = stepIndex + 3;
            float endDistance = SsrStepDistance(blockEnd, distanceLimit);
            if (SkipSsrDepthBlock(clipOrigin, clipDirection, extent, rayPixel,
                rayDepth, endDistance, wasInFront))
            {
                lastDistance = endDistance;
                stepIndex = blockEnd;
                continue;
            }
        }
        float surfaceDepth = texelFetch(sceneDepth, ivec2(rayPixel), 0).r;
        bool inFront = rayDepth < surfaceDepth;
        if (!inFront && wasInFront && distance > 2.0)
        {
            float front = lastDistance;
            float behind = distance;
            for (int refineIndex = 0; refineIndex < refineCount; ++refineIndex)
            {
                float middle = (front + behind) * 0.5;
                vec2 middleUv;
                float middleRayDepth;
                if (!ProjectRay(clipOrigin + middle * clipDirection, middleUv, middleRayDepth))
                    return false;
                float middleSurfaceDepth = texelFetch(sceneDepth, ivec2(middleUv * vec2(extent)), 0).r;
                if (middleRayDepth < middleSurfaceDepth)
                {
                    front = middle;
                }
                else
                {
                    behind = middle;
                    rayUv = middleUv;
                    rayDepth = middleRayDepth;
                    surfaceDepth = middleSurfaceDepth;
                }
            }
            if (behind > 2.0 && ViewDepth(rayDepth) - ViewDepth(surfaceDepth) <= thickness)
            {
                hitUv = (floor(rayUv * vec2(extent)) + 0.5) / vec2(extent);
                hitDepth = surfaceDepth;
                return true;
            }
        }
        lastDistance = distance;
        wasInFront = inFront;
    }
    return false;
}

bool ReadHistory(vec2 hitUv, float hitDepth, ivec2 extent, out vec3 radiance, out float confidence)
{
    vec2 previousUv;
    float previousDeviceDepth;
    if (!PreviousSsrPixel(hitUv, ReconstructWorld(hitUv, hitDepth), extent,
        previousUv, previousDeviceDepth))
        return false;

    ivec2 previousPixel = ivec2(previousUv * vec2(extent));
    float sampledDepth = texelFetch(historyDepth, previousPixel, 0).r;
    if (sampledDepth >= 1.0) return false;
    // 速度仅校正 UV；Z 仍按相机重投影估计，大幅沿深度运动宁可丢弃历史。
    float expectedDepth = ViewDepth(previousDeviceDepth);
    if (abs(ViewDepth(sampledDepth) - expectedDepth) > max(4.0, expectedDepth * 0.02))
        return false;

    radiance = texelFetch(historyColor, previousPixel, 0).rgb;
    confidence = min(ScreenEdgeWeight(hitUv), ScreenEdgeWeight(previousUv));
    return confidence > 0.0;
}

uint SsrHash(uint key)
{
    key ^= key >> 16u;
    key *= 0x7feb352du;
    key ^= key >> 15u;
    key *= 0x846ca68bu;
    return key ^ (key >> 16u);
}

vec2 SsrSampleShift(ivec2 pixel, uint phase)
{
    uint key = uint(pixel.x) * 0x9e3779b9u ^ uint(pixel.y) * 0x85ebca6bu ^ phase * 0xc2b2ae35u;
    return vec2(SsrHash(key) >> 8u, SsrHash(key ^ 0xa511e9b3u) >> 8u) / 16777216.0;
}

vec3 SsrVisibleGgxNormal(vec3 localView, float alpha, vec2 sampleUv)
{
    // 将 GGX 椭球拉成半球，在可见圆盘采样后再把微表面法线拉回。
    vec3 stretchedView = normalize(vec3(alpha * localView.xy, localView.z));
    float xyLength = length(stretchedView.xy);
    vec3 tangent = xyLength > 1.0e-6
        ? vec3(-stretchedView.y, stretchedView.x, 0.0) / xyLength
        : vec3(1.0, 0.0, 0.0);
    vec3 bitangent = cross(stretchedView, tangent);
    float radius = sqrt(sampleUv.x);
    float angle = 6.28318530718 * sampleUv.y;
    float diskX = radius * cos(angle);
    float diskY = radius * sin(angle);
    diskY = mix(sqrt(max(0.0, 1.0 - diskX * diskX)), diskY, (1.0 + stretchedView.z) * 0.5);
    vec3 hemisphereNormal = diskX * tangent + diskY * bitangent +
        sqrt(max(0.0, 1.0 - diskX * diskX - diskY * diskY)) * stretchedView;
    return normalize(vec3(alpha * hemisphereNormal.xy, max(0.0, hemisphereNormal.z)));
}

vec4 TraceSsrRadiance(vec3 origin, vec3 direction, ivec2 extent)
{
    vec2 hitUv;
    float hitDepth;
    vec3 radiance;
    float confidence;
    if (!TraceReflection(origin, direction, extent, hitUv, hitDepth) ||
        !ReadHistory(hitUv, hitDepth, extent, radiance, confidence))
        return vec4(0.0);
    return vec4(radiance * confidence, confidence);
}

void main()
{
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    outTrace = vec4(0.0);
    outReceiver = vec4(0.0);
    if (uboVP.frameHistoryAvailable == 0u || uboVP.debugViewMode != 0 || u_ssrParams.x <= 0.0)
        return;

    float deviceDepth = texelFetch(sceneDepth, pixel, 0).r;
    MaterialSurface surface;
    if (deviceDepth >= 1.0 || !LoadSsrSurface(pixel, surface))
        return;
    float cutoff = clamp(u_ssrParams.y, 0.01, 1.0);
    float weight = clamp(u_ssrParams.x, 0.0, 1.0) *
        (1.0 - smoothstep(cutoff * 0.6, cutoff, surface.roughness));
    if (weight <= 0.0)
        return;

    vec3 position = ReconstructWorld(inUV, deviceDepth);
    vec3 viewDirection = normalize(uboVP.cameraPosition - position);
    vec3 normal = surface.worldNormal;
    if (dot(normal, viewDirection) <= 0.0) return;
    ivec2 extent = textureSize(sceneDepth, 0);
    vec3 origin = position + normal;
    outReceiver = vec4(EncodeOctahedralDirection(normal), surface.roughness, log2(1.0 + ViewDepth(deviceDepth)));

    if (surface.roughness <= SsrMirrorRoughness)
    {
        outTrace = TraceSsrRadiance(origin, reflect(-viewDirection, normal), extent) * weight;
        return;
    }

    vec3 helper = abs(normal.z) < 0.999 ? vec3(0.0, 0.0, 1.0) : vec3(0.0, 1.0, 0.0);
    vec3 tangent = normalize(cross(helper, normal));
    mat3 basis = mat3(tangent, cross(normal, tangent), normal);
    vec3 localView = transpose(basis) * viewDirection;
    float alpha = surface.roughness * surface.roughness;
    vec2 shift = SsrSampleShift(pixel, uboVP.frameHistoryAvailable);
    const int rayCount = 8;
    for (int rayIndex = 0; rayIndex < rayCount; ++rayIndex)
    {
        vec2 sampleUv = fract(shift + vec2((float(rayIndex) + 0.5) / float(rayCount),
            float(bitfieldReverse(uint(rayIndex))) * 2.32830643654e-10));
        vec3 localDirection = reflect(-localView, SsrVisibleGgxNormal(localView, alpha, sampleUv));
        if (localDirection.z > 0.0)
            outTrace += TraceSsrRadiance(origin, basis * localDirection, extent);
    }
    // Miss 仍占波瓣的采样权重；A 留给 IBL 补缺，RGB 已乘覆盖率。
    outTrace *= weight / float(rayCount);
}
