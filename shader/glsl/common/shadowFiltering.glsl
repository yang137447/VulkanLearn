#ifndef VL_COMMON_SHADOW_FILTERING_GLSL
#define VL_COMMON_SHADOW_FILTERING_GLSL

// 单次硬件阴影采样入口。
// sampler2DArrayShadow 会在采样时完成深度比较；当前 sampler 使用线性过滤，
// 因此一次 texture() 会对邻近 texel 的比较结果做硬件插值，而不是读取原始深度。
float SampleShadowMapHardwarePcf(
    in sampler2DArrayShadow shadowMap,
    vec2 shadowUv,
    int cascadeIndex,
    float compareDepth)
{
    return texture(
        shadowMap,
        vec4(shadowUv, float(cascadeIndex), compareDepth));
}

// 在四个偏移位置分别执行一次硬件 comparison sampling，再平均可见性。
// 这里的“4 tap PCF”是在硬件过滤之上扩大采样范围，不是 shader 手动读取
// 原始深度并比较。偏移使用 texel 单位，使过滤范围不随阴影图分辨率变化。
float FilterShadowMapPcf4(
    in sampler2DArrayShadow shadowMap,
    vec2 shadowUv,
    int cascadeIndex,
    float compareDepth)
{
    vec2 texelSize = 1.0 / vec2(textureSize(shadowMap, 0).xy);
    const vec2 pcfOffsets[4] = vec2[](
        vec2(-0.75, -0.75),
        vec2( 0.75, -0.75),
        vec2(-0.75,  0.75),
        vec2( 0.75,  0.75));

    float visibility = 0.0;
    for (int sampleIndex = 0; sampleIndex < 4; ++sampleIndex)
    {
        visibility += SampleShadowMapHardwarePcf(
            shadowMap,
            shadowUv + pcfOffsets[sampleIndex] * texelSize,
            cascadeIndex,
            compareDepth);
    }
    return visibility * 0.25;
}

// 阴影过滤策略的唯一入口。后续接 Low / Medium / High 质量档时，只在这里
// 选择单次硬件 PCF、4 tap PCF 或更高质量采样核，不要复制 CSM 投影和 bias。
float FilterShadowMap(
    in sampler2DArrayShadow shadowMap,
    vec2 shadowUv,
    int cascadeIndex,
    float compareDepth)
{
    return FilterShadowMapPcf4(
        shadowMap,
        shadowUv,
        cascadeIndex,
        compareDepth);
}

// PCSS 的 blocker search 必须读取未比较的原始深度；comparison sampler 只返回
// 比较结果，无法提供遮挡物深度。因此 pass 额外绑定同一张 shadowMap 的
// nearest 原始深度 sampler（sampler2DArray）。
float SampleShadowMapRaw(
    in sampler2DArray rawShadowMap,
    vec2 shadowUv,
    int cascadeIndex)
{
    return texture(
        rawShadowMap,
        vec3(shadowUv, float(cascadeIndex))).r;
}

// 16 tap 固定 Poisson 盘。没有 TAA 时不能逐像素旋转抖动，否则阴影会闪烁；
// 固定核配合可变半径已经能表现接触硬化，并且保持截图可复现。
const vec2 kPcssPoissonDisk[16] = vec2[](
    vec2(-0.94201624, -0.39906216),
    vec2( 0.94558609, -0.76890725),
    vec2(-0.09418410, -0.92938870),
    vec2( 0.34495938,  0.29387760),
    vec2(-0.91588581,  0.45771432),
    vec2(-0.81544232, -0.87912464),
    vec2(-0.38277543,  0.27676845),
    vec2( 0.97484398,  0.75648379),
    vec2( 0.44323325, -0.97511554),
    vec2( 0.53742981, -0.47373420),
    vec2(-0.26496911, -0.41893023),
    vec2( 0.79197514,  0.19090188),
    vec2(-0.24188840,  0.99706507),
    vec2(-0.81409955,  0.91437590),
    vec2( 0.19984126,  0.78641367),
    vec2( 0.14383161, -0.14100790));

// 返回搜索半径内的平均 blocker 深度；没有 blocker 时返回 -1。
// 越界 tap 直接跳过：raw sampler 使用 clamp-to-edge，边界外不是有效遮挡物。
float SearchAverageBlockerDepth(
    in sampler2DArray rawShadowMap,
    vec2 shadowUv,
    int cascadeIndex,
    float compareDepth,
    float searchRadiusTexels)
{
    vec2 texelSize =
        1.0 / vec2(textureSize(rawShadowMap, 0).xy);
    float depthSum = 0.0;
    float blockerCount = 0.0;
    for (int sampleIndex = 0; sampleIndex < 16; ++sampleIndex)
    {
        vec2 tapUv =
            shadowUv +
            kPcssPoissonDisk[sampleIndex] *
                texelSize *
                searchRadiusTexels;
        if (tapUv.x < 0.0 || tapUv.x > 1.0 ||
            tapUv.y < 0.0 || tapUv.y > 1.0)
        {
            continue;
        }
        float sampleDepth = SampleShadowMapRaw(
            rawShadowMap,
            tapUv,
            cascadeIndex);
        if (sampleDepth < compareDepth)
        {
            depthSum += sampleDepth;
            blockerCount += 1.0;
        }
    }
    return blockerCount > 0.0
        ? depthSum / blockerCount
        : -1.0;
}

// PCSS：先估计 blocker 与接收面的距离，再把半影宽度换算成 shadow-map texel，
// 最后用该半径做可见性过滤。近接触时 avgBlockerDepth 接近 compareDepth，
// 半影趋近 0；遮挡物远离接收面时半影变宽，形成接触硬化。
//
// tanHalfSourceAngle 由 CPU 从 shadow.sourceAngle 计算；worldPerTexel 与
// worldPerNdcDepth 由 CPU 从正交投影矩阵反推后放在 shadowBias[cascade].z/w。
float FilterShadowMapPcss(
    in sampler2DArrayShadow shadowMap,
    in sampler2DArray rawShadowMap,
    vec2 shadowUv,
    int cascadeIndex,
    float compareDepth,
    float tanHalfSourceAngle,
    float worldPerTexel,
    float worldPerNdcDepth,
    float searchRadiusTexels)
{
    if (tanHalfSourceAngle <= 0.0 ||
        worldPerTexel <= 0.0 ||
        worldPerNdcDepth <= 0.0 ||
        searchRadiusTexels <= 0.0)
    {
        return FilterShadowMapPcf4(
            shadowMap,
            shadowUv,
            cascadeIndex,
            compareDepth);
    }

    float averageBlockerDepth = SearchAverageBlockerDepth(
        rawShadowMap,
        shadowUv,
        cascadeIndex,
        compareDepth,
        searchRadiusTexels);
    if (averageBlockerDepth < 0.0)
    {
        return 1.0;
    }

    float penumbraWorld =
        max(compareDepth - averageBlockerDepth, 0.0) *
        worldPerNdcDepth *
        tanHalfSourceAngle;
    float penumbraTexels = clamp(
        penumbraWorld / worldPerTexel,
        0.75,
        searchRadiusTexels);
    if (penumbraTexels <= 1.0)
    {
        return FilterShadowMapPcf4(
            shadowMap,
            shadowUv,
            cascadeIndex,
            compareDepth);
    }

    vec2 texelSize =
        1.0 / vec2(textureSize(shadowMap, 0).xy);
    float visibility = 0.0;
    for (int sampleIndex = 0; sampleIndex < 16; ++sampleIndex)
    {
        vec2 tapUv =
            shadowUv +
            kPcssPoissonDisk[sampleIndex] *
                texelSize *
                penumbraTexels;
        visibility += SampleShadowMapHardwarePcf(
            shadowMap,
            tapUv,
            cascadeIndex,
            compareDepth);
    }
    return visibility / 16.0;
}

#endif
