#include "core/renderer.h"

namespace VL::Offline
{
double theOrderVelvetDistribution(double noH, double alpha)
{
    constexpr double amplitude = 4.0;
    const double cosineSquared = noH * noH;
    const double sineSquared = (1.0 - noH) * (1.0 + noH);
    const double alphaSquared = alpha * alpha;
    const double scale = 1.0 / (kPi * (1.0 + amplitude * alphaSquared));
    if (sineSquared <= 0.0) return scale;
    // 式(22)的指数比 1/sin⁴ 衰减更快；合并指数避免法线端的下溢除上溢。
    return scale * (1.0 + amplitude * std::exp(
        -cosineSquared / (sineSquared * alphaSquared) - 2.0 * std::log(sineSquared)));
}

Vec3 theOrderClothBrdf(SurfaceModel model, Vec3 normal, Vec3 view, Vec3 light,
                       double alpha, Vec3 diffuse, Vec3 f0)
{
    const double noV = std::min(1.0, dot(normal, view));
    const double noL = std::min(1.0, dot(normal, light));
    if (noV <= 0.0 || noL <= 0.0) return {};

    const Vec3 halfVector = normalize(view + light);
    const double noH = std::clamp(dot(normal, halfVector), 0.0, 1.0);
    const double voH = std::clamp(dot(view, halfVector), 0.0, 1.0);
    const Vec3 one{1.0, 1.0, 1.0};
    const Vec3 fresnel = f0 + (one - f0) * std::pow(1.0 - voH, 5.0);

    double specular;
    if (model == SurfaceModel::TheOrderVelvet)
    {
        // 式(23)直接替换微表面分母，不再乘 Smith 遮蔽。
        specular = theOrderVelvetDistribution(noH, alpha) /
            (4.0 * (noL + noV - noL * noV));
    }
    else
    {
        const double alphaSquared = alpha * alpha;
        const double term = (1.0 - noH) * (1.0 + noH) + noH * noH * alphaSquared;
        const double distribution = alphaSquared / (kPi * term * term);
        // 对照组保持相同 Fresnel 和漫反射，只换 GGX 与可分离 Smith 项。
        const auto smithDenominator = [alphaSquared](double cosine)
        {
            return cosine + std::sqrt(alphaSquared +
                (1.0 - alphaSquared) * cosine * cosine);
        };
        specular = distribution / (smithDenominator(noL) * smithDenominator(noV));
    }
    return (one - fresnel) * diffuse / kPi + fresnel * specular;
}
}
