#include <gtest/gtest.h>
#include "core/renderer.h"

namespace
{
using namespace VL::Offline;
constexpr Vec3 kNormal{0, 0, 1};
constexpr Vec3 kWhite{1, 1, 1};

Vec3 LightAtCosine(double cosine)
{
    const double sine = std::sqrt(std::max(0.0, 1.0 - cosine * cosine));
    return {sine, 0.0, cosine};
}

double TransmissionAt(double cosine, double opacity, double ao = 1.0)
{
    const Vec3 light = LightAtCosine(cosine);
    return ue4SubsurfaceTransmission(
        kNormal, kNormal, light, kWhite, opacity, ao).x;
}
}

TEST(Ue4Subsurface, MatchesSourceBacklightAndBackscatterTable)
{
    EXPECT_NEAR(TransmissionAt(-0.75, 0.0), 0.239060, 1e-6);
    EXPECT_NEAR(TransmissionAt(-0.75, 0.5), 0.151522, 1e-6);
    EXPECT_NEAR(TransmissionAt(-0.75, 1.0), 0.059259, 1e-6);
    EXPECT_NEAR(TransmissionAt(0.0, 1.0), 0.112540, 1e-6);
    EXPECT_NEAR(TransmissionAt(1.0, 1.0), 1.0 / (2.0 * kPi), 1e-12);
}

TEST(Ue4Subsurface, OpacityZeroKeepsThreeTimesInScatter)
{
    const Vec3 light = LightAtCosine(-0.75);
    const double inScatter = std::pow(0.75, 12.0) * 3.0;
    EXPECT_NEAR(ue4SubsurfaceTransmission(
        kNormal, kNormal, light, kWhite, 0.0, 0.0).x, inScatter, 1e-12);
}

TEST(Ue4Subsurface, AmbientOcclusionOnlyRemovesBackScatter)
{
    const Vec3 light = LightAtCosine(-0.75);
    const double withAo = ue4SubsurfaceTransmission(
        kNormal, kNormal, light, kWhite, 0.0, 1.0).x;
    const double withoutAo = ue4SubsurfaceTransmission(
        kNormal, kNormal, light, kWhite, 0.0, 0.0).x;
    EXPECT_GT(withAo, withoutAo);
    EXPECT_NEAR(withoutAo, std::pow(0.75, 12.0) * 3.0, 1e-12);
}

TEST(Ue4Subsurface, ExactOppositionUsesStableHalfVectorGuard)
{
    // UE 源码直接 normalize(V+L)；VL 在完全对向时把极限取为 noH=0。该端点的
    // 数值只用于固定 VL 实现，不声称复刻 UE 的 NaN 行为。
    EXPECT_NEAR(TransmissionAt(-1.0, 0.0), 3.0 - 1.0 / kPi, 1e-6);
    EXPECT_NEAR(TransmissionAt(-1.0, 1.0), 0.1, 1e-12);
}
