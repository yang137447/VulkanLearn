#ifndef VL_ENGINE_FORWARD_LIGHTING_GLSL
#define VL_ENGINE_FORWARD_LIGHTING_GLSL

#include "../common/commonUbo.glsl"
#include "materialSurface.glsl"
#include "../common/lighting.glsl"


// 前向 pass 如果需要阴影，由具体 pass shader 在 include 前定义
// VL_FORWARD_DECLARE_SHADOWMAP_INPUT。默认 include 不占用 Set 3，只有真正带阴影的
// forward pass 才声明 shadowMap 输入，避免材质布局被无关 pass 污染。
#if defined(VL_FORWARD_DECLARE_SHADOWMAP_INPUT)
layout (set = 3, binding = 0) uniform sampler2DArrayShadow shadowMap;
// PCSS blocker search 的未比较深度。opaque 与 transparent 的 set 3 空闲槽不同，
// 由 pass 模板在 include 前定义 VL_FORWARD_SHADOWMAP_RAW_BINDING。
#ifndef VL_FORWARD_SHADOWMAP_RAW_BINDING
#define VL_FORWARD_SHADOWMAP_RAW_BINDING 8
#endif
layout (set = 3, binding = VL_FORWARD_SHADOWMAP_RAW_BINDING) uniform sampler2DArray shadowMapRaw;
#endif
// 局部光阴影图集是 forwardOpaque / forwardTransparent 的显式 pass 输入：
// binding 6 接在 shadowMap(0) 与 forwardOpaque 的 DBuffer(1..5) 之后。
// 透明 pass 不读 DBuffer，但仍共享同一 binding，保持两条 forward 布局一致。
layout (set = 3, binding = 6) uniform sampler2DArrayShadow localShadowMap;



struct ForwardLightingResult
{
    // 2026-09-12 清理后只保留与模型无关的光照分解；Hair / Eye / Cloth / TwoSidedFoliage 的
    // 逐模型 ledger 字段随各自实现删除。重建模型时由该模型的论文决定往这份快照里加什么，
    // 并同时接回 `materialForwardOutput.glsl` 里对应的 debug setter。
    vec3 directLighting;
    vec3 directDiffuse;
    vec3 directSpecular;
    vec3 transmissionLighting;
    float shadow;
    float shadowCascadeIndex;
    vec3 indirectDiffuse;
    vec3 indirectSpecular;
    vec3 indirectLighting;
    vec3 finalColor;
};

ForwardLightingResult CreateDefaultForwardLightingResult()
{
    ForwardLightingResult result;
    result.directLighting = vec3(0.0);
    result.directDiffuse = vec3(0.0);
    result.directSpecular = vec3(0.0);
    result.transmissionLighting = vec3(0.0);
    result.shadow = 1.0;
    result.shadowCascadeIndex = 0.0;
    result.indirectDiffuse = vec3(0.0);
    result.indirectSpecular = vec3(0.0);
    result.indirectLighting = vec3(0.0);
    result.finalColor = vec3(0.0);
    return result;
}

ForwardLightingResult ShadeDefaultLitForwardSurface(in MaterialSurface surface)
{
    ForwardLightingResult result = CreateDefaultForwardLightingResult();
    vec3 viewDir = normalize(uboVP.cameraPosition - surface.worldPosition);

    result.directLighting = CalculateDirectLighting(
        localShadowMap,
        surface.worldNormal,
        surface.worldPosition,
        uboVP.cameraPosition,
        surface.baseColor,
        surface.roughness,
        surface.metallic,
        surface.specular);
    #if defined(VL_FORWARD_DECLARE_SHADOWMAP_INPUT)
        int cascadeIndex = 0;
        result.shadow = CalculateCsmShadow(
            shadowMap,
            shadowMapRaw,
            surface.worldPosition,
            surface.worldNormal,
            cascadeIndex);
        result.shadowCascadeIndex = ShadowCascadeDebugValue(cascadeIndex);
    #else
        result.shadow = 1.0;
    #endif
    result.directLighting *= result.shadow;

    result.indirectDiffuse = CalculateDiffuseIbl(
        surface.worldNormal,
        surface.baseColor,
        surface.metallic);
    result.indirectSpecular = CalculateSpecularIbl(
        surface.worldNormal,
        viewDir,
        surface.baseColor,
        surface.roughness,
        surface.metallic,
        surface.specular);
    result.indirectLighting = result.indirectDiffuse + result.indirectSpecular;
    result.finalColor = surface.emissiveColor + result.directLighting + result.indirectLighting * surface.ambientOcclusion;
    return result;
}
ForwardLightingResult ShadeUnlitForwardSurface(in MaterialSurface surface)
{
    ForwardLightingResult result = CreateDefaultForwardLightingResult();
    result.finalColor = surface.emissiveColor;
    return result;
}

#if VL_CLOTH_UE4
ForwardLightingResult ShadeUe4ClothForwardSurface(in MaterialSurface surface)
{
    ForwardLightingResult result = CreateDefaultForwardLightingResult();
#if defined(VL_FORWARD_DECLARE_SHADOWMAP_INPUT)
    int cascadeIndex = 0;
    // Cloth 是 forward-only 模型，但仍与 DefaultLit 共用当前 CSM 过滤路径；
    // 传入 raw depth，默认 PCSS 开启时不会被降级成固定 PCF。
    result.shadow = CalculateCsmShadow(
        shadowMap,
        shadowMapRaw,
        surface.worldPosition,
        surface.worldNormal,
        cascadeIndex);
    result.shadowCascadeIndex = ShadowCascadeDebugValue(cascadeIndex);
#endif

    vec3 normal = normalize(surface.worldNormal);
    vec3 view = normalize(uboVP.cameraPosition - surface.worldPosition);
    float roughness = clamp(surface.roughness, 0.02, 1.0);
    vec3 fuzzColor = clamp(surface.modelInputs.cloth.fuzzColor, 0.0, 1.0);
    float cloth = clamp(surface.modelInputs.cloth.weight, 0.0, 1.0);
    DirectLightOptions options = CreateDefaultDirectLightOptions();
    options.useUe4Cloth = true;
    options.fuzzColor = fuzzColor;
    options.cloth = cloth;
    options.directionalVisibility = result.shadow;
    LightingLobes direct = CalculateDirectLightingLobes(
        localShadowMap, normal, surface.worldPosition, uboVP.cameraPosition,
        surface.baseColor, roughness, surface.metallic, surface.specular,
        options);
    result.directDiffuse = direct.diffuse;
    result.directSpecular = direct.specular;
    result.directLighting = direct.diffuse + direct.specular;

    vec3 diffuseColor = surface.baseColor * (1.0 - surface.metallic);
    result.indirectDiffuse = EvaluateIrradianceSH(normal) / PI *
        (diffuseColor + cloth * fuzzColor);
    vec3 f0 = mix(vec3(0.08 * surface.specular), surface.baseColor, surface.metallic);
    float noV = clamp(abs(dot(normal, view)) + 1e-5, 0.0, 1.0);
    vec2 brdfAB = SampleEnvironmentBrdf(noV, roughness);
    result.indirectSpecular = SamplePrefilteredEnvironment(normal, view, roughness) *
        (f0 * brdfAB.x + Ue4ClothGrazingFresnel(f0) * brdfAB.y) *
        uboVP.environmentIntensity;
    result.indirectLighting = result.indirectDiffuse + result.indirectSpecular;
    result.finalColor = surface.emissiveColor + result.directLighting +
        result.indirectLighting * surface.ambientOcclusion;
    return result;
}
#endif

#if VL_SUBSURFACE_UE4
ForwardLightingResult ShadeUe4SubsurfaceForwardSurface(in MaterialSurface surface)
{
    ForwardLightingResult result = CreateDefaultForwardLightingResult();
#if defined(VL_FORWARD_DECLARE_SHADOWMAP_INPUT)
    int cascadeIndex = 0;
    // 与 DefaultLit 共用当前 CSM 过滤路径；传入 raw depth，PCSS 开启时不会被降级。
    result.shadow = CalculateCsmShadow(
        shadowMap,
        shadowMapRaw,
        surface.worldPosition,
        surface.worldNormal,
        cascadeIndex);
    result.shadowCascadeIndex = ShadowCascadeDebugValue(cascadeIndex);
#endif

    vec3 normal = normalize(surface.worldNormal);
    vec3 view = normalize(uboVP.cameraPosition - surface.worldPosition);
    vec3 subsurfaceColor = clamp(surface.modelInputs.subsurface.color, 0.0, 1.0);

    DirectLightOptions options = CreateDefaultDirectLightOptions();
    options.useUe4Subsurface = true;
    options.subsurfaceColor = subsurfaceColor;
    options.subsurfaceOpacity = clamp(surface.opacity, 0.0, 1.0);
    options.ambientOcclusion = clamp(surface.ambientOcclusion, 0.0, 1.0);
    options.directionalVisibility = result.shadow;

    LightingLobes direct = CalculateDirectLightingLobes(
        localShadowMap,
        normal,
        surface.worldPosition,
        uboVP.cameraPosition,
        surface.baseColor,
        surface.roughness,
        surface.metallic,
        surface.specular,
        options);
    result.directDiffuse = direct.diffuse;
    result.directSpecular = direct.specular;
    result.transmissionLighting = direct.transmission;
    result.directLighting =
        direct.diffuse + direct.specular + direct.transmission;

    vec3 diffuseColor = surface.baseColor * (1.0 - surface.metallic);
    result.indirectDiffuse = EvaluateIrradianceSH(normal) / PI *
        (diffuseColor + subsurfaceColor);
    result.indirectSpecular = CalculateSpecularIbl(
        normal,
        view,
        surface.baseColor,
        surface.roughness,
        surface.metallic,
        surface.specular);
    result.indirectLighting =
        result.indirectDiffuse + result.indirectSpecular;
    result.finalColor = surface.emissiveColor + result.directLighting +
        result.indirectLighting * surface.ambientOcclusion;
    return result;
}
#endif

ForwardLightingResult ShadeForwardSurfaceDetailed(in MaterialSurface surface)
{
    switch (surface.shadingModel)
    {
        case SHADING_MODEL_UNLIT:
            return ShadeUnlitForwardSurface(surface);
#if VL_CLOTH_UE4
        case SHADING_MODEL_CLOTH:
            return ShadeUe4ClothForwardSurface(surface);
#endif
#if VL_SUBSURFACE_UE4
        case SHADING_MODEL_SUBSURFACE:
            return ShadeUe4SubsurfaceForwardSurface(surface);
#endif
        // 旧实现清理（2026-09-12）后只剩 DefaultLit 与 Unlit；ClearCoat / ThinTranslucent /
        // Hair / TwoSidedFoliage / Eye 的 case 随各自实现删除，按论文重建时逐个接回。
        // 未实现的 ShadingModelID 会落到 default（= DefaultLit），这正是 A-07 记录的风险，
        // 重建模型时必须同时补 case 与校验。
        default:
            return ShadeDefaultLitForwardSurface(surface);
    }
}

vec3 ShadeForwardSurface(in MaterialSurface surface)
{
    return ShadeForwardSurfaceDetailed(surface).finalColor;
}

#endif
