#include <gtest/gtest.h>
#include "core/renderer.h"

namespace
{
using namespace VL::Offline;
constexpr Vec3 kNormal{0, 0, 1};
constexpr Vec3 kDielectric{0.04, 0.04, 0.04};
constexpr double kRoughness = 0.7071067811865476;

TEST(Ue4Cloth, ClothMixesGgxAndInverseGgxAtNormalIncidence)
{
    constexpr Vec3 diffuse{0.14, 0.11, 0.18};
    const auto evaluate = [&](double cloth)
    {
        return ue4ClothBrdf(kNormal, kNormal, kNormal, kRoughness,
            diffuse, kDielectric, kDielectric, cloth).x;
    };
    const double ggx = 1.0 / kPi;
    const double fuzz = 0.625 / (4.0 * kPi);
    EXPECT_NEAR(evaluate(0), diffuse.x / kPi + ggx * kDielectric.x, 1e-12);
    EXPECT_NEAR(evaluate(1), diffuse.x / kPi + fuzz * kDielectric.x, 1e-12);
    EXPECT_NEAR(evaluate(0.25), 0.75 * evaluate(0) + 0.25 * evaluate(1), 1e-12);
}

TEST(Ue4Cloth, KeepsLambertWhenBothSpecularColorsAreBlack)
{
    const Vec3 view = normalize(Vec3{1, 0, 0.1});
    const Vec3 light = normalize(Vec3{-1, 0, 0.1});
    constexpr Vec3 diffuse{0.14, 0.11, 0.18};
    for (const double cloth : {0.0, 0.5, 1.0})
    {
        const Vec3 result = ue4ClothBrdf(kNormal, view, light, kRoughness,
            diffuse, {}, {}, cloth);
        EXPECT_NEAR(result.x, diffuse.x / kPi, 1e-12);
        EXPECT_NEAR(result.z, diffuse.z / kPi, 1e-12);
    }
}

TEST(Ue4Cloth, FuzzIsNotTheOrderVelvetWithTheSameAlpha)
{
    const Vec3 ue4 = ue4ClothBrdf(kNormal, kNormal, kNormal, kRoughness,
        {}, kDielectric, kDielectric, 1.0);
    const Vec3 theOrder = theOrderClothBrdf(SurfaceModel::TheOrderVelvet,
        kNormal, kNormal, kNormal, 0.5, {}, kDielectric);
    EXPECT_GT(ue4.x, theOrder.x);
}
}
