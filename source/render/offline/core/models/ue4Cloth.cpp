#include "core/renderer.h"

namespace VL::Offline
{
Vec3 ue4ClothBrdf(Vec3 normal, Vec3 view, Vec3 light, double roughness,
                 Vec3 diffuse, Vec3 f0, Vec3 fuzzColor, double cloth)
{
    const double noL = std::min(1.0, dot(normal, light));
    const double rawNoV = dot(normal, view);
    if (noL <= 0.0 || rawNoV <= 0.0) return {};

    const double noV = std::min(1.0, rawNoV + 1e-5);
    const Vec3 halfVector = normalize(view + light);
    const double noH = std::clamp(dot(normal, halfVector), 0.0, 1.0);
    const double voH = std::clamp(dot(view, halfVector), 0.0, 1.0);
    const double alpha = roughness * roughness;
    const double alphaSquared = alpha * alpha;
    const double fresnelWeight = std::pow(1.0 - voH, 5);
    const auto fresnel = [fresnelWeight](Vec3 color)
    {
        // UE4.27 F_Schlick 将低于 2% 的绿色通道用作掠射遮蔽系数。
        const double grazing = std::min(1.0, 50.0 * color.y) * fresnelWeight;
        return Vec3{grazing, grazing, grazing} + color * (1.0 - fresnelWeight);
    };

    const double cosineSquared = noH * noH;
    const double sineSquared = (1.0 - noH) * (1.0 + noH);
    const double ggxTerm = sineSquared + cosineSquared * alphaSquared;
    const double ggx = alphaSquared / (kPi * ggxTerm * ggxTerm);
    const double smithView = noL * (noV * (1.0 - alpha) + alpha);
    const double smithLight = noV * (noL * (1.0 - alpha) + alpha);
    const Vec3 baseSpecular = fresnel(f0) * (ggx * 0.5 / (smithView + smithLight));

    // UE 的旧注释写 Inverse Beckmann，实际 D_InvGGX 是有理式，不是 The Order 的指数式。
    const double inverseTerm = cosineSquared + sineSquared * alphaSquared;
    const double ratio = alphaSquared / inverseTerm;
    const double inverseGgx = (1.0 + 4.0 * ratio * ratio) /
        (kPi * (1.0 + 4.0 * alphaSquared));
    const double clothVisibility = 0.25 / (noL + noV - noL * noV);
    const Vec3 fuzzSpecular = fresnel(fuzzColor) * (inverseGgx * clothVisibility);

    // 对齐桌面非面积灯的 ClothBxDF：对高光插值，Lambert 不乘绒毛 Fresnel。
    return diffuse / kPi + baseSpecular * (1.0 - cloth) + fuzzSpecular * cloth;
}
}
