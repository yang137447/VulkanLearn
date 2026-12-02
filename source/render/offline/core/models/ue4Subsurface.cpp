#include "core/renderer.h"

namespace VL::Offline
{
namespace
{
Vec3 Schlick(Vec3 f0, double voH)
{
    const double f = std::pow(1.0 - std::clamp(voH, 0.0, 1.0), 5.0);
    return f0 + (Vec3{1.0, 1.0, 1.0} - f0) * f;
}
}

// UE 4.27.2 DefaultLitBxDF 的单方向非面积灯形式。Subsurface 的 Default Lit
// 部分仍走这条路径，Transmission 单独由 ue4SubsurfaceTransmission 提供。
Vec3 ue4SubsurfaceBrdf(Vec3 normal, Vec3 view, Vec3 light, double roughness,
                       Vec3 diffuse, Vec3 f0)
{
    const double noL = std::clamp(dot(normal, light), 0.0, 1.0);
    const double noV = std::clamp(dot(normal, view), 0.0, 1.0);
    if (noL <= 0.0 || noV <= 0.0) return {};

    const Vec3 halfVector = normalize(view + light);
    const double noH = std::clamp(dot(normal, halfVector), 0.0, 1.0);
    const double voH = std::clamp(dot(view, halfVector), 0.0, 1.0);
    const double alpha = std::clamp(roughness, 0.02, 1.0);
    const double alphaSquared = alpha * alpha;
    const double cosineSquared = noH * noH;
    const double sineSquared = std::max(0.0, 1.0 - cosineSquared);
    const double denominator = sineSquared + cosineSquared * alphaSquared;
    const double distribution =
        alphaSquared / (kPi * denominator * denominator);
    const double smithView = noL * (noV * (1.0 - alpha) + alpha);
    const double smithLight = noV * (noL * (1.0 - alpha) + alpha);
    const double visibility = 0.5 / std::max(smithView + smithLight, 1e-12);

    return diffuse / kPi + Schlick(f0, voH) * (distribution * visibility);
}

// UE 4.27.2 ShadingModels.ush::SubsurfaceBxDF 的 Transmission：
// InScatter 只夹点积，不夹结果；BackScatter 用半程向量塑形。
Vec3 ue4SubsurfaceTransmission(Vec3 normal, Vec3 view, Vec3 light,
                               Vec3 subsurfaceColor, double opacity,
                               double ambientOcclusion)
{
    const double o = std::clamp(opacity, 0.0, 1.0);
    const double backScatterDirection =
        std::clamp(-dot(normalize(light), normalize(view)), 0.0, 1.0);
    const double inScatter =
        std::pow(backScatterDirection, 12.0) * (3.0 * (1.0 - o) + 0.1 * o);

    const Vec3 halfSum = normalize(view) + normalize(light);
    const double halfLengthSquared = dot(halfSum, halfSum);
    const double noH = halfLengthSquared > 1e-12
        ? std::clamp(dot(normalize(normal), halfSum * (1.0 / std::sqrt(halfLengthSquared))), 0.0, 1.0)
        : 0.0;
    const double normalContribution =
        std::clamp(o * noH + 1.0 - o, 0.0, 1.0);
    const double backScatter =
        std::clamp(ambientOcclusion, 0.0, 1.0) * normalContribution / (2.0 * kPi);
    const double transmission = backScatter * (1.0 - inScatter) + inScatter;
    return subsurfaceColor * transmission;
}
}
