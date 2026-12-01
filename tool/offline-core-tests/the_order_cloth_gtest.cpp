#include <gtest/gtest.h>
#include "core/renderer.h"

namespace
{
using namespace VL::Offline;

Vec3 direction(double cosine, double azimuth)
{
    const double sine = std::sqrt(1.0 - cosine * cosine);
    return {sine * std::cos(azimuth), sine * std::sin(azimuth), cosine};
}

TEST(TheOrderCloth, DistributionNormalizesProjectedArea)
{
    constexpr int steps = 16384;
    for (const double alpha : {0.02, 0.25, 0.5, 1.0})
    {
        double integral = 0.0;
        for (int index = 0; index < steps; ++index)
        {
            const double mu = (index + 0.5) / steps;
            integral += theOrderVelvetDistribution(mu, alpha) * mu;
        }
        EXPECT_NEAR(integral * 2.0 * kPi / steps, 1.0, 5e-6);
        const double normal = 1.0 / (kPi * (1.0 + 4.0 * alpha * alpha));
        EXPECT_NEAR(theOrderVelvetDistribution(1.0, alpha), normal, 1e-12);
        EXPECT_NEAR(theOrderVelvetDistribution(0.0, alpha), 5.0 * normal, 1e-12);
    }
}

TEST(TheOrderCloth, VelvetKeepsNormalOffsetAndReversesGgxAngularTrend)
{
    constexpr double alpha = 0.5;
    const Vec3 normal{0, 0, 1};
    const Vec3 grazing = direction(0.05, 0.0);
    const Vec3 f0{0.04, 0.04, 0.04};
    const auto evaluate = [&](SurfaceModel model, Vec3 direction)
    {
        return theOrderClothBrdf(model, normal, direction, direction, alpha, {}, f0).x;
    };
    EXPECT_GT(evaluate(SurfaceModel::TheOrderVelvet, normal), 0.0);
    EXPECT_GT(evaluate(SurfaceModel::TheOrderGgx, normal),
              evaluate(SurfaceModel::TheOrderVelvet, normal));
    EXPECT_GT(evaluate(SurfaceModel::TheOrderVelvet, grazing),
              evaluate(SurfaceModel::TheOrderGgx, grazing));
}

TEST(TheOrderCloth, ReflectanceIsFiniteAndReciprocalAtGrazing)
{
    const Vec3 normal{0, 0, 1};
    const Vec3 view = direction(1e-7, 0.1);
    const Vec3 light = direction(2e-7, 0.2);
    const Vec3 color{0.14, 0.11, 0.18};
    const Vec3 f0{0.04, 0.05, 0.06};
    const auto model = SurfaceModel::TheOrderVelvet;
    const Vec3 reflected = theOrderClothBrdf(model, normal, view, light, 0.5, color, f0);
    const Vec3 reverse = theOrderClothBrdf(model, normal, light, view, 0.5, color, f0);
    EXPECT_TRUE(std::isfinite(reflected.x));
    EXPECT_NEAR(reflected.x, reverse.x, 1e-10);
    EXPECT_EQ(theOrderClothBrdf(model, normal, view, -normal, 0.5, color, f0).x, 0.0);
}

TEST(TheOrderCloth, Fig6PresetStaysBelowUnitReflectance)
{
    const Vec3 normal{0, 0, 1};
    constexpr int steps = 128;
    for (const auto model : {SurfaceModel::TheOrderVelvet, SurfaceModel::TheOrderGgx})
    {
        for (const double noV : {0.01, 0.1, 0.5, 1.0})
        {
            double reflectance = 0.0;
            for (int row = 0; row < steps; ++row)
            {
                const double noL = (row + 0.5) / steps;
                for (int column = 0; column < steps; ++column)
                {
                    const double phi = 2.0 * kPi * (column + 0.5) / steps;
                    reflectance += noL * theOrderClothBrdf(model, normal,
                        direction(noV, 0.0), direction(noL, phi), 0.5,
                        {0.14, 0.11, 0.18}, {0.04, 0.04, 0.04}).z;
                }
            }
            EXPECT_GT(reflectance, 0.0);
            EXPECT_LT(reflectance * 2.0 * kPi / (steps * steps), 1.0);
        }
    }
}
}
