#ifndef VL_COMMON_UE4_SUBSURFACE_GLSL
#define VL_COMMON_UE4_SUBSURFACE_GLSL

// UE 4.27.2 ShadingModels.ush::SubsurfaceBxDF 的逐灯 Transmission 项。
// 它不是 BRDF：没有再乘 NoL，因此背光面也能收到这一项；调用方必须把它
// 与 Default Lit 的 diffuse/specular 分开记账，不能塞回半球反射积分。
vec3 EvaluateUe4SubsurfaceTransmission(
    vec3 normalWS,
    vec3 viewWS,
    vec3 lightWS,
    vec3 radiance,
    vec3 subsurfaceColor,
    float opacity,
    float ambientOcclusion)
{
    vec3 N = normalize(normalWS);
    vec3 V = normalize(viewWS);
    vec3 L = normalize(lightWS);
    float o = clamp(opacity, 0.0, 1.0);

    // 只夹点积，不夹整个 InScatter；低 Opacity 的 3x 振幅会外插。
    float backScatterDirection = clamp(-dot(L, V), 0.0, 1.0);
    float inScatter = pow(backScatterDirection, 12.0) * mix(3.0, 0.1, o);

    // UE 源码直接 normalize(V+L)；L == -V 时退化。这里把极限取为
    // noH = 0（半程向量落在切平面），与“光正好在物体背后”的补底消失一致；
    // 合同里记录为 VL 的健壮性补丁，不把它写成 UE 原行为。
    vec3 halfSum = V + L;
    float halfLengthSquared = dot(halfSum, halfSum);
    float noH = halfLengthSquared > 1e-12
        ? clamp(dot(N, halfSum * inversesqrt(halfLengthSquared)), 0.0, 1.0)
        : 0.0;
    float normalContribution = clamp(o * noH + 1.0 - o, 0.0, 1.0);
    float backScatter = clamp(ambientOcclusion, 0.0, 1.0) *
        normalContribution / (2.0 * PI);

    float transmission = mix(backScatter, 1.0, inScatter);
    return radiance * transmission * subsurfaceColor;
}

#endif
