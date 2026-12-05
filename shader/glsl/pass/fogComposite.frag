#version 450

#include "../common/commonUbo.glsl"

layout(location = 0) in vec2 inUV;
// rgb = in-scatter（预乘），a = 1 - transmittance。
// 管线使用 One / OneMinusSrcAlpha 混合：
//   dst' = fog.rgb + dst * (1 - fog.a) = S + sceneColor * T
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 1) uniform sampler2DArray fogVolume;
layout(set = 0, binding = 2) uniform sampler2D sceneDepth;
layout(set = 0, binding = 3) uniform sampler2D distantSkyLight;

float ExponentialHeightFogOpacity(vec3 worldOffset)
{
    float density = uboVP.fogParams0.x * 0.01;
    float falloff = uboVP.fogParams0.y * 0.01;
    float startExponent = -falloff * (uboVP.cameraPosition.y - uboVP.fogParams0.z);
    float heightDelta = falloff * worldOffset.y;
    float meanDensity;
    if (abs(heightDelta) < 0.001)
        meanDensity = exp(clamp(startExponent, -80.0, 40.0)) * (1.0 - 0.5 * heightDelta);
    else
    {
        float denseEnd = max(startExponent, startExponent - heightDelta);
        meanDensity = exp(clamp(denseEnd, -80.0, 40.0)) *
            (1.0 - exp(-abs(heightDelta))) / abs(heightDelta);
    }
    return 1.0 - exp(-min(density * length(worldOffset) * meanDensity, 80.0));
}

float FogSliceCoordinate(float viewDepthCm, float nearCm, float farCm,
    float layerCount)
{
    // 与 volumetricFog.comp / volumetricFogSettings.h 的指数分布互逆。
    float safeNear = max(nearCm, 1.0);
    float safeFar = max(farCm, safeNear + 1.0);
    float clampedDepth = clamp(viewDepthCm, safeNear, safeFar);
    return
        log(clampedDepth / safeNear) /
        max(log(safeFar / safeNear), 1.0e-6) *
        max(layerCount - 1.0, 1.0);
}

void main()
{
    vec2 ndc = inUV * 2.0 - 1.0;
    float deviceDepth = texture(sceneDepth, inUV).r;
    vec4 sceneView = uboVP.invProjection * vec4(ndc, deviceDepth, 1.0);
    float sceneViewDepth = -sceneView.z / max(sceneView.w, 1.0e-6);

    float nearCm = max(uboVP.fogParams2.x, 1.0);
    float farCm = max(uboVP.fogParams2.y, nearCm + 1.0);
    float layerCount = clamp(uboVP.fogParams2.z, 2.0, 32.0);

    float coordinate = FogSliceCoordinate(
        sceneViewDepth, nearCm, farCm, layerCount);
    float baseLayer = floor(coordinate);
    float fraction = coordinate - baseLayer;
    int layer0 = clamp(int(baseLayer), 0, int(layerCount) - 1);
    int layer1 = min(layer0 + 1, int(layerCount) - 1);

    vec4 fog0 = texture(fogVolume, vec3(inUV, float(layer0)));
    vec4 fog1 = texture(fogVolume, vec3(inUV, float(layer1)));
    // 相邻层线性插值：两者都存的是“从相机累计到该层”的结果，
    // 因而插值近似等于在像素真实深度处截断积分。
    vec4 fog = mix(fog0, fog1, clamp(fraction, 0.0, 1.0));
    float opacity = clamp(fog.a, 0.0, 1.0);
    vec3 scattering = max(fog.rgb, vec3(0.0));
    if (uboVP.environmentType == 2 && uboVP.fogParams3.x > 0.0 && uboVP.fogParams2.w > 0.5)
    {
        if (uboVP.fogParams1.w <= 0.0)
        {
            vec3 worldOffset = mat3(uboVP.invView) * (sceneView.xyz / sceneView.w);
            opacity = ExponentialHeightFogOpacity(worldOffset);
        }
        vec3 skyAmbient = texelFetch(distantSkyLight, ivec2(0), 0).rgb * uboVP.sunDirectionIntensity.w;
        scattering += skyAmbient * (opacity * uboVP.fogParams3.x);
    }
    outColor = vec4(scattering, opacity);
}
