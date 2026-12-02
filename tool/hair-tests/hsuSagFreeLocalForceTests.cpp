#include <gtest/gtest.h>

#include <Eigen/Geometry>

#include "../hair/hsuSagFreeLocalForce.h"

namespace
{
using VL::Hair::HsuSagFree::LocalForceSolution;
using VL::Hair::HsuSagFree::InitializeLocalForce;
using VL::Hair::HsuSagFree::SolveLocalForce;
using Vec3 = Eigen::Vector3d;

void ExpectForce(const LocalForceSolution& solution, const Vec3& chord,
    const Vec3& force, double stiffness)
{
    EXPECT_NEAR(solution.director.norm(), 1.0, 1e-12);
    const Vec3 reconstructed =
        (chord - solution.restLength * solution.director) *
        (stiffness / (solution.restLength * solution.restLength));
    EXPECT_LE((reconstructed - force).norm(),
        1e-12 * std::max(force.norm(), stiffness / chord.norm()));
}

TEST(HsuSagFreeLocalForce, UnloadedSegmentPreservesLengthAndDirection)
{
    const Vec3 chord(.02, -.03, .04);
    const auto solutions = SolveLocalForce(chord, Vec3::Zero(), .2);
    ASSERT_EQ(solutions.size(), 1u);
    EXPECT_DOUBLE_EQ(solutions.front().restLength, chord.norm());
    EXPECT_TRUE(solutions.front().director.isApprox(chord.normalized(), 1e-14));
    ExpectForce(solutions.front(), chord, Vec3::Zero(), .2);
}

TEST(HsuSagFreeLocalForce, ObliqueLoadRecoversKnownLengthAndDirector)
{
    const Vec3 chord(.011, -.008, .026);
    const double expectedLength = .030;
    const Vec3 expectedDirector = Vec3(.33, -.22, .92).normalized();
    const double stiffness = .12;
    const Vec3 force = (stiffness / expectedLength) *
        (chord / expectedLength - expectedDirector);
    const auto solutions = SolveLocalForce(chord, force, stiffness);
    ASSERT_EQ(solutions.size(), 2u);
    EXPECT_NEAR(solutions.front().restLength, expectedLength, 1e-13);
    EXPECT_TRUE(solutions.front().director.isApprox(expectedDirector, 1e-13));
    for (const auto& solution : solutions)
        ExpectForce(solution, chord, force, stiffness);
}

TEST(HsuSagFreeLocalForce, AxialLoadsCanGiveTwoPositiveRoots)
{
    const Vec3 chord = Vec3::UnitZ();
    const Vec3 force = 3.0 * Vec3::UnitZ();
    const auto solutions = SolveLocalForce(chord, force, 1.0);
    ASSERT_EQ(solutions.size(), 2u);
    EXPECT_NEAR(solutions.front().restLength, (std::sqrt(13.0) - 1.0) / 6.0, 1e-13);
    EXPECT_NEAR(solutions.back().restLength, (std::sqrt(13.0) + 1.0) / 6.0, 1e-13);
    EXPECT_LT(solutions.back().restLength, chord.norm());
    for (const auto& solution : solutions)
        ExpectForce(solution, chord, force, 1.0);

    const Vec3 compression = -.1 * Vec3::UnitZ();
    const auto compressed = SolveLocalForce(chord, compression, 1.0);
    ASSERT_EQ(compressed.size(), 2u);
    EXPECT_GT(compressed.front().restLength, chord.norm());
    for (const auto& solution : compressed)
        ExpectForce(solution, chord, compression, 1.0);
}

TEST(HsuSagFreeLocalForce, HandlesRepeatedRootAndRejectsInfeasibleLoad)
{
    const Vec3 chord = Vec3::UnitZ();
    const Vec3 force = .5 * Vec3::UnitX();
    const auto solutions = SolveLocalForce(chord, force, 1.0);
    ASSERT_EQ(solutions.size(), 1u);
    EXPECT_NEAR(solutions.front().restLength, std::sqrt(2.0), 1e-13);
    ExpectForce(solutions.front(), chord, force, 1.0);
    EXPECT_TRUE(SolveLocalForce(chord, .50000001 * Vec3::UnitX(), 1.0).empty());
    EXPECT_TRUE(SolveLocalForce(chord, -Vec3::UnitZ(), 1.0).empty());
    const Vec3 infeasibleForce = .6 * Vec3::UnitX();
    EXPECT_FALSE(InitializeLocalForce(chord, infeasibleForce, 1.0).has_value());
    const auto adjusted = InitializeLocalForce(chord, infeasibleForce, 1.21);
    ASSERT_TRUE(adjusted.has_value());
    ExpectForce(adjusted->segment, chord, infeasibleForce, 1.21);
}

TEST(HsuSagFreeLocalForce, ChoosesTheRootClosestToTheCurrentLength)
{
    const Vec3 chord = Vec3::UnitZ();
    const Vec3 force = 3.0 * Vec3::UnitZ();
    const auto initialized = InitializeLocalForce(chord, force, 1.0);
    ASSERT_TRUE(initialized.has_value());
    EXPECT_NEAR(initialized->segment.restLength, (std::sqrt(13.0) + 1.0) / 6.0, 1e-13);
    EXPECT_NEAR(initialized->orientation.norm(), 1.0, 1e-13);
    EXPECT_TRUE((initialized->orientation * Vec3::UnitZ()).isApprox(-chord, 1e-13));
    ExpectForce(initialized->segment, chord, force, 1.0);
}

TEST(HsuSagFreeLocalForce, KeepsReferenceRollWhenTheDirectorDoesNotMove)
{
    const Eigen::Quaterniond reference(Eigen::AngleAxisd(.41, Vec3::UnitZ()));
    const auto initialized = InitializeLocalForce(Vec3::UnitZ(), Vec3::Zero(), 1.0, reference);
    ASSERT_TRUE(initialized.has_value());
    EXPECT_TRUE(initialized->orientation.isApprox(reference, 1e-13));
}

TEST(HsuSagFreeLocalForce, SmallLoadKeepsTheShortRootWellConditioned)
{
    const Vec3 chord = .04 * Vec3::UnitZ();
    const Vec3 force = (1e-12 / chord.norm()) * Vec3::UnitX();
    const auto solutions = SolveLocalForce(chord, force, 1.0);
    ASSERT_EQ(solutions.size(), 2u);
    EXPECT_NEAR(solutions.front().restLength, chord.norm(), 1e-14);
    EXPECT_GT(solutions.back().restLength, 1e9 * chord.norm());
    for (const auto& solution : solutions)
        ExpectForce(solution, chord, force, 1.0);
}

TEST(HsuSagFreeLocalForce, RotationDoesNotChangeRestLength)
{
    const Vec3 chord(.031, .019, -.015);
    const Vec3 force(.13, -.07, .08);
    const Eigen::AngleAxisd rotation(.93, Vec3(1.0, 2.0, 3.0).normalized());
    const auto base = SolveLocalForce(chord, force, .12);
    const auto rotated = SolveLocalForce(rotation * chord, rotation * force, .12);
    ASSERT_EQ(base.size(), 2u);
    ASSERT_EQ(rotated.size(), base.size());
    for (size_t index = 0; index < base.size(); ++index)
    {
        EXPECT_NEAR(rotated[index].restLength, base[index].restLength, 1e-12);
        EXPECT_TRUE(rotated[index].director.isApprox(rotation * base[index].director, 1e-12));
    }
}

TEST(HsuSagFreeLocalForce, RejectsInvalidInput)
{
    const Vec3 invalid = Vec3::Constant(std::numeric_limits<double>::quiet_NaN());
    EXPECT_TRUE(SolveLocalForce(Vec3::Zero(), Vec3::Zero(), 1.0).empty());
    EXPECT_TRUE(SolveLocalForce(Vec3::UnitZ(), invalid, 1.0).empty());
    EXPECT_TRUE(SolveLocalForce(Vec3::UnitZ(), Vec3::Zero(), 0.0).empty());
}
}
