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

#if defined(VL_CLOTH_ASHIKHMIN)
#include "../common/ashikhminCloth.glsl"

vec3 EvaluateAshikhminClothDirectionalLight(
    in vec3 normal_WS,
    in vec3 pixelPos_WS,
    in vec3 cameraPos_WS,
    in vec3 diffuseColor,
    in vec3 specularTint,
    in float f0,
    in AshikhminClothFrame frame,
    in Light directionalLight,
    out vec3 outDiffuse,
    out vec3 outSpecular)
{
    vec3 radiance =
        directionalLight.colorIntensity.xyz *
        directionalLight.colorIntensity.w;
    return EvaluateAshikhminClothLight(
        normal_WS,
        normalize(cameraPos_WS - pixelPos_WS),
        normalize(-directionalLight.directionPad.xyz),
        radiance,
        diffuseColor,
        specularTint,
        f0,
        frame,
        outDiffuse,
        outSpecular);
}

vec3 EvaluateAshikhminClothPointLight(
    in sampler2DArrayShadow localShadowMap,
    in vec3 normal_WS,
    in vec3 pixelPos_WS,
    in vec3 cameraPos_WS,
    in vec3 diffuseColor,
    in vec3 specularTint,
    in float f0,
    in AshikhminClothFrame frame,
    in Light pointLight,
    out vec3 outDiffuse,
    out vec3 outSpecular)
{
    outDiffuse = vec3(0.0);
    outSpecular = vec3(0.0);
    vec3 lightOffset = pointLight.positionRadius.xyz - pixelPos_WS;
    float distanceCm = length(lightOffset);
    float attenuation =
        EvaluateLocalLightRadiusWindow(
            distanceCm,
            pointLight.positionRadius.w) /
        (distanceCm * distanceCm + 1.0);
    if (attenuation <= 0.0)
    {
        return vec3(0.0);
    }
    vec3 radiance =
        attenuation *
        pointLight.colorIntensity.w *
        pointLight.colorIntensity.xyz;
    radiance *= SampleLocalLightShadow(
        localShadowMap,
        pointLight.shadowParams,
        pointLight.positionRadius.xyz,
        pointLight.directionPad.xyz,
        pointLight.coneAngleOuterInnerPadPad.x,
        pixelPos_WS,
        normal_WS);
    return EvaluateAshikhminClothLight(
        normal_WS,
        normalize(cameraPos_WS - pixelPos_WS),
        normalize(lightOffset),
        radiance,
        diffuseColor,
        specularTint,
        f0,
        frame,
        outDiffuse,
        outSpecular);
}

vec3 EvaluateAshikhminClothSpotLight(
    in sampler2DArrayShadow localShadowMap,
    in vec3 normal_WS,
    in vec3 pixelPos_WS,
    in vec3 cameraPos_WS,
    in vec3 diffuseColor,
    in vec3 specularTint,
    in float f0,
    in AshikhminClothFrame frame,
    in Light spotLight,
    out vec3 outDiffuse,
    out vec3 outSpecular)
{
    outDiffuse = vec3(0.0);
    outSpecular = vec3(0.0);
    vec3 lightOffset = spotLight.positionRadius.xyz - pixelPos_WS;
    vec3 lightDirection = normalize(lightOffset);
    float spotAngle = acos(dot(
        lightDirection,
        -spotLight.directionPad.xyz));
    float angleIntensity = 1.0 - smoothstep(
        spotLight.coneAngleOuterInnerPadPad.y,
        spotLight.coneAngleOuterInnerPadPad.x,
        spotAngle);
    float distanceCm = length(lightOffset);
    float attenuation =
        EvaluateLocalLightRadiusWindow(
            distanceCm,
            spotLight.positionRadius.w) /
        (distanceCm * distanceCm + 1.0);
    float shadowedAttenuation = attenuation * angleIntensity;
    if (shadowedAttenuation <= 0.0)
    {
        return vec3(0.0);
    }
    vec3 radiance =
        shadowedAttenuation *
        spotLight.colorIntensity.w *
        spotLight.colorIntensity.xyz;
    radiance *= SampleLocalLightShadow(
        localShadowMap,
        spotLight.shadowParams,
        spotLight.positionRadius.xyz,
        spotLight.directionPad.xyz,
        spotLight.coneAngleOuterInnerPadPad.x,
        pixelPos_WS,
        normal_WS);
    return EvaluateAshikhminClothLight(
        normal_WS,
        normalize(cameraPos_WS - pixelPos_WS),
        lightDirection,
        radiance,
        diffuseColor,
        specularTint,
        f0,
        frame,
        outDiffuse,
        outSpecular);
}

vec3 AccumulateAshikhminClothLightByIndex(
    in int lightIndex,
    in sampler2DArrayShadow localShadowMap,
    in vec3 normal_WS,
    in vec3 pixelPos_WS,
    in vec3 cameraPos_WS,
    in vec3 diffuseColor,
    in vec3 specularTint,
    in float f0,
    in AshikhminClothFrame frame,
    out vec3 outDiffuse,
    out vec3 outSpecular)
{
    outDiffuse = vec3(0.0);
    outSpecular = vec3(0.0);
    int lightCount =
        uboLight.spotLightOffset + uboLight.spotLightCount;
    if (lightIndex < 0 || lightIndex >= lightCount)
    {
        return vec3(0.0);
    }
    if (lightIndex < uboLight.pointLightOffset)
    {
        return EvaluateAshikhminClothDirectionalLight(
            normal_WS,
            pixelPos_WS,
            cameraPos_WS,
            diffuseColor,
            specularTint,
            f0,
            frame,
            uboLight.lights[lightIndex],
            outDiffuse,
            outSpecular);
    }
    if (lightIndex < uboLight.spotLightOffset)
    {
        return EvaluateAshikhminClothPointLight(
            localShadowMap,
            normal_WS,
            pixelPos_WS,
            cameraPos_WS,
            diffuseColor,
            specularTint,
            f0,
            frame,
            uboLight.lights[lightIndex],
            outDiffuse,
            outSpecular);
    }
    return EvaluateAshikhminClothSpotLight(
        localShadowMap,
        normal_WS,
        pixelPos_WS,
        cameraPos_WS,
        diffuseColor,
        specularTint,
        f0,
        frame,
        uboLight.lights[lightIndex],
        outDiffuse,
        outSpecular);
}

void AccumulateAshikhminClothParticleLights(
    in sampler2DArrayShadow localShadowMap,
    in vec3 normal_WS,
    in vec3 pixelPos_WS,
    in vec3 cameraPos_WS,
    in vec3 diffuseColor,
    in vec3 specularTint,
    in float f0,
    in AshikhminClothFrame frame,
    inout vec3 outDiffuse,
    inout vec3 outSpecular)
{
    uint count = min(particleLightSSBO.header.x, 64u);
    for (uint index = 0u; index < count; ++index)
    {
        ParticleLightGPU source = particleLightSSBO.lights[index];
        if (source.colorIntensity.w <= 0.0)
        {
            continue;
        }
        Light pointLight;
        pointLight.colorIntensity = source.colorIntensity;
        pointLight.positionRadius = source.positionRadius;
        pointLight.directionPad = vec4(0.0);
        pointLight.coneAngleOuterInnerPadPad = vec4(0.0);
        pointLight.shadowParams = vec4(-1.0);
        vec3 lightDiffuse;
        vec3 lightSpecular;
        EvaluateAshikhminClothPointLight(
            localShadowMap,
            normal_WS,
            pixelPos_WS,
            cameraPos_WS,
            diffuseColor,
            specularTint,
            f0,
            frame,
            pointLight,
            lightDiffuse,
            lightSpecular);
        outDiffuse += lightDiffuse;
        outSpecular += lightSpecular;
    }
}

vec3 CalculateAshikhminClothDirectLighting(
    in sampler2DArrayShadow localShadowMap,
    in vec3 normal_WS,
    in vec3 pixelPos_WS,
    in vec3 cameraPos_WS,
    in vec3 diffuseColor,
    in vec3 specularTint,
    in float f0,
    in AshikhminClothFrame frame,
    out vec3 outDiffuse,
    out vec3 outSpecular)
{
    outDiffuse = vec3(0.0);
    outSpecular = vec3(0.0);
    if (LightGridEnabled())
    {
        uint tileIndex =
            LightGridTileIndexFromFragCoord(gl_FragCoord.xy);
        uint visibleLightCount =
            LightGridVisibleLightCount(tileIndex);
        for (uint slot = 0u; slot < visibleLightCount; ++slot)
        {
            int lightIndex = int(
                LightGridLightIndex(tileIndex, slot));
            vec3 lightDiffuse;
            vec3 lightSpecular;
            AccumulateAshikhminClothLightByIndex(
                lightIndex,
                localShadowMap,
                normal_WS,
                pixelPos_WS,
                cameraPos_WS,
                diffuseColor,
                specularTint,
                f0,
                frame,
                lightDiffuse,
                lightSpecular);
            outDiffuse += lightDiffuse;
            outSpecular += lightSpecular;
        }
    }
    else
    {
        int offset = uboLight.directionalLightOffset;
        int end = offset + uboLight.directionalLightCount;
        for (int i = offset; i < end; ++i)
        {
            vec3 lightDiffuse;
            vec3 lightSpecular;
            EvaluateAshikhminClothDirectionalLight(
                normal_WS,
                pixelPos_WS,
                cameraPos_WS,
                diffuseColor,
                specularTint,
                f0,
                frame,
                uboLight.lights[i],
                lightDiffuse,
                lightSpecular);
            outDiffuse += lightDiffuse;
            outSpecular += lightSpecular;
        }
        offset = uboLight.pointLightOffset;
        end = offset + uboLight.pointLightCount;
        for (int i = offset; i < end; ++i)
        {
            vec3 lightDiffuse;
            vec3 lightSpecular;
            EvaluateAshikhminClothPointLight(
                localShadowMap,
                normal_WS,
                pixelPos_WS,
                cameraPos_WS,
                diffuseColor,
                specularTint,
                f0,
                frame,
                uboLight.lights[i],
                lightDiffuse,
                lightSpecular);
            outDiffuse += lightDiffuse;
            outSpecular += lightSpecular;
        }
        offset = uboLight.spotLightOffset;
        end = offset + uboLight.spotLightCount;
        for (int i = offset; i < end; ++i)
        {
            vec3 lightDiffuse;
            vec3 lightSpecular;
            EvaluateAshikhminClothSpotLight(
                localShadowMap,
                normal_WS,
                pixelPos_WS,
                cameraPos_WS,
                diffuseColor,
                specularTint,
                f0,
                frame,
                uboLight.lights[i],
                lightDiffuse,
                lightSpecular);
            outDiffuse += lightDiffuse;
            outSpecular += lightSpecular;
        }
    }
    AccumulateAshikhminClothParticleLights(
        localShadowMap,
        normal_WS,
        pixelPos_WS,
        cameraPos_WS,
        diffuseColor,
        specularTint,
        f0,
        frame,
        outDiffuse,
        outSpecular);
    return outDiffuse + outSpecular;
}

// 影棚环境是干净、静态且可采样的：按闭包 p(h) 对预过滤环境做少量方向加权，
// 让柔光箱/窗光在布面上形成方向性，而不是退化成一个常数半球平均。
// 采样方向围绕镜面反射方向铺开，权重来自闭包自身的 p(h)，因此 Satin 的
// 圆柱高斯、Velvet 的逆高斯的各向异性都会保留下来。采样数固定且很少；
// 均匀环境下归一化结果与 EvaluateIrradianceSH(n)/PI 一致，能量口径不变。
vec3 SampleAshikhminClothIndirectRadiance(
    in AshikhminClothFrame frame,
    in vec3 normal,
    in vec3 view,
    in float roughness)
{
    vec3 reflected = reflect(-view, normal);
    vec3 helper = abs(reflected.z) < 0.999
        ? vec3(0.0, 0.0, 1.0)
        : vec3(1.0, 0.0, 0.0);
    vec3 tangent = normalize(cross(helper, reflected));
    vec3 bitangent = cross(reflected, tangent);

    float maxLod = float(max(textureQueryLevels(prefilteredEnvironmentCube) - 1, 0));
    float clampedRoughness = clamp(roughness, 0.02, 1.0);
    float lod = clampedRoughness * maxLod;
    // sheenRoughness 越小，lobe 越窄、环境反射越锐。
    float cone = mix(0.10, 1.10, clampedRoughness);
    const int kSampleCount = 6;
    vec3 radiance = vec3(0.0);
    float weightSum = 0.0;
    for (int i = 0; i < kSampleCount; ++i)
    {
        float t = (float(i) + 0.5) / float(kSampleCount);
        float radius = sqrt(t) * cone;
        float azimuth = float(i) * 2.39996323;
        vec3 direction = normalize(
            reflected * cos(radius) +
            (tangent * cos(azimuth) + bitangent * sin(azimuth)) * sin(radius));
        vec3 halfVector = normalize(view + direction);
        float weight = AshikhminClothDensity(
            AshikhminClothLocalDirection(frame, halfVector));
        if (weight <= 0.0)
        {
            continue;
        }
        radiance += weight * textureLod(
            prefilteredEnvironmentCube, direction, lod).rgb;
        weightSum += weight;
    }
    if (weightSum <= 1.0e-5)
    {
        // 闭包在该锥内全为零（例如 slanted velvet 的背向半空间）：退回一次
        // 镜面方向采样，避免环境高光整块消失。
        return textureLod(prefilteredEnvironmentCube, reflected, lod).rgb;
    }
    return radiance / weightSum;
}

ForwardLightingResult ShadeClothAshikhminForwardSurface(
    in MaterialSurface surface)
{
    ForwardLightingResult result = CreateDefaultForwardLightingResult();
    vec3 normal = normalize(surface.worldNormal);
    vec3 view = normalize(uboVP.cameraPosition - surface.worldPosition);
    float fiberRotation = radians(
        surface.modelInputs.cloth.fiberRotationDegrees);
    AshikhminClothFrame frame = BuildAshikhminClothFrame(
        normal,
        surface.worldTangent,
        fiberRotation);
    vec3 diffuseColor = surface.baseColor;
    vec3 specularTint = surface.modelInputs.cloth.sheenColor;
    float f0 = clamp(surface.modelInputs.cloth.f0, 0.0, 1.0);

    vec3 directDiffuse;
    vec3 directSpecular;
    CalculateAshikhminClothDirectLighting(
        localShadowMap,
        normal,
        surface.worldPosition,
        uboVP.cameraPosition,
        diffuseColor,
        specularTint,
        f0,
        frame,
        directDiffuse,
        directSpecular);

    result.shadow = 1.0;
    result.shadowCascadeIndex = 0.0;
#if defined(VL_FORWARD_DECLARE_SHADOWMAP_INPUT)
    int cascadeIndex = 0;
    result.shadow = CalculateCsmShadow(
        shadowMap,
        surface.worldPosition,
        normal,
        cascadeIndex);
    result.shadowCascadeIndex = ShadowCascadeDebugValue(cascadeIndex);
#endif
    result.directDiffuse = directDiffuse * result.shadow;
    result.directSpecular = directSpecular * result.shadow;
    result.directLighting =
        result.directDiffuse + result.directSpecular;

    vec3 averageRadiance = EvaluateIrradianceSH(normal) / PI;
#if defined(VL_CLOTH_INDIRECT_ENV) && VL_CLOTH_INDIRECT_ENV
    // 影棚/室内环境有明确的柔光箱和窗光，布料高光必须吃到方向性环境，
    // 不能退回论文的常数半球平均。按闭包 p(h) 对预过滤环境做方向加权，
    // sheenRoughness 同时控制 lobe 宽度和 mip。
    vec3 clothSpecularRadiance =
        SampleAshikhminClothIndirectRadiance(
            frame,
            normal,
            view,
            surface.modelInputs.cloth.sheenRoughness) *
        uboVP.environmentIntensity;
#else
    vec3 clothSpecularRadiance = averageRadiance;
#endif
    EvaluateAshikhminClothIndirect(
        view,
        frame,
        diffuseColor,
        specularTint,
        f0,
        averageRadiance,
        clothSpecularRadiance,
        result.indirectDiffuse,
        result.indirectSpecular);
    result.indirectLighting =
        result.indirectDiffuse + result.indirectSpecular;
    result.finalColor =
        surface.emissiveColor +
        result.directLighting +
        result.indirectLighting * surface.ambientOcclusion;
    return result;
}
#endif

#if VL_CLOTH_UE4
ForwardLightingResult ShadeUe4ClothForwardSurface(in MaterialSurface surface)
{
    ForwardLightingResult result = CreateDefaultForwardLightingResult();
#if defined(VL_FORWARD_DECLARE_SHADOWMAP_INPUT)
    int cascadeIndex = 0;
    result.shadow = CalculateCsmShadow(
        shadowMap, surface.worldPosition, surface.worldNormal, cascadeIndex);
    result.shadowCascadeIndex = ShadowCascadeDebugValue(cascadeIndex);
#endif

    vec3 normal = normalize(surface.worldNormal);
    vec3 view = normalize(uboVP.cameraPosition - surface.worldPosition);
    float roughness = clamp(surface.roughness, 0.02, 1.0);
    vec3 fuzzColor = clamp(surface.modelInputs.cloth.fuzzColor, 0.0, 1.0);
    float cloth = clamp(surface.modelInputs.cloth.weight, 0.0, 1.0);
    LightingLobes direct = CalculateDirectLightingLobes(
        localShadowMap, normal, surface.worldPosition, uboVP.cameraPosition,
        surface.baseColor, roughness, surface.metallic, surface.specular,
        DirectLightOptions(true, fuzzColor, cloth, result.shadow));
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

ForwardLightingResult ShadeForwardSurfaceDetailed(in MaterialSurface surface)
{
    switch (surface.shadingModel)
    {
        case SHADING_MODEL_UNLIT:
            return ShadeUnlitForwardSurface(surface);
#if VL_CLOTH_UE4
        case SHADING_MODEL_CLOTH:
            return ShadeUe4ClothForwardSurface(surface);
#elif defined(VL_CLOTH_ASHIKHMIN)
        case SHADING_MODEL_CLOTH:
            return ShadeClothAshikhminForwardSurface(surface);
#endif
        // 旧实现清理（2026-09-12）后只剩 DefaultLit 与 Unlit；ClearCoat / ThinTranslucent /
        // Hair / Cloth / TwoSidedFoliage / Eye 的 case 随各自实现删除，按论文重建时逐个接回。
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
