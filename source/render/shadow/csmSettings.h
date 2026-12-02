#pragma once

#include <array>
#include <cstdint>
#include <string_view>

#include <Eigen/Dense>
#include <nlohmann/json.hpp>

#include "core/runtimeResult.h"

namespace VL
{

// CSM 方向光过滤模式。PCF 是固定四 tap；PCSS 用 blocker search 估算半影。
enum class CsmShadowFiltering
{
    Pcf,
    Pcss,
};

struct CsmSettings
{
    static constexpr uint32_t MaxCascadeCount = 4;
    static constexpr float MaxReceiverDepthBias = 0.006f;
    static constexpr float MaxSlopeBiasMultiplier = 8.0f;
    // PCSS 的方向光光源角（度）。0 表示退回固定 4-tap PCF；
    // 默认值比真实太阳（约 0.53°）略大，保证常规场景尺度下半影可见。
    static constexpr float MaxShadowSourceAngle = 8.0f;
    // PCSS blocker search 的最大半径，单位是 shadow-map texel。
    // 估算出的半影超过该值时会被 clamp，避免单像素成本继续增长。
    static constexpr float PcssSearchRadiusTexels = 24.0f;

    bool castShadows = true;
    uint32_t cascadeCount = 4;
    float dynamicShadowDistance = 300.0f;
    float cascadeDistributionExponent = 3.0f;
    float cascadeTransitionFraction = 0.1f;
    float shadowDistanceFadeoutFraction = 0.1f;
    float shadowBias = 0.5f;
    float shadowSlopeBias = 0.5f;
    float shadowCascadeBiasDistribution = 1.0f;
    float shadowSourceAngle = 3.0f;
    CsmShadowFiltering shadowFiltering = CsmShadowFiltering::Pcss;
    bool lightSpaceCasterBounds = true;
};

// 对齐 UE 的组件所有权：方向光持有美术调节参数，
// RenderGraph 只持有最大级联资源容量。
RuntimeResult<CsmSettings> BuildDirectionalLightCsmSettings(
    const nlohmann::json& directionalLightJson,
    uint32_t shadowCascadeCapacity,
    std::string_view scenePath);

} // namespace VL
