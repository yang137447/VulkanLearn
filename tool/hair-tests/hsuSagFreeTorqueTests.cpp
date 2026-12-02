#include <gtest/gtest.h>

#include "../hair/hsuSagFreeLocalForce.h"
#include "../hair/hsuSagFreeTorque.h"

namespace
{
using namespace VL::Hair::HsuSagFree;
using Vec3 = Eigen::Vector3d;
using Quat = Eigen::Quaterniond;
constexpr double FlipMargin = .05;
constexpr double DifferenceStep = 1e-6;

double BendEnergy(const Quat& left, const Quat& right,
    const Quat& restRelative, const TorqueJoint& joint)
{
    const Quat relative = left.conjugate() * right;
    const double sign = relative.coeffs().dot(restRelative.coeffs()) < 0.0 ? -1.0 : 1.0;
    const auto error = relative.coeffs() - sign * restRelative.coeffs();
    return 2.0 * joint.stiffness * error.squaredNorm() / (joint.restLength * joint.restLength);
}

template <class Energy>
Vec3 NegativeGradient(Energy energy)
{
    Vec3 result;
    for (int axis = 0; axis < 3; ++axis)
    {
        const Vec3 offset = DifferenceStep * Vec3::Unit(axis);
        result[axis] = (energy(-offset) - energy(offset)) / (2.0 * DifferenceStep);
    }
    return result;
}

Quat Rotate(const Quat& frame, const Vec3& worldOffset)
{
    return Quat(Eigen::AngleAxisd(worldOffset.norm(), worldOffset.normalized())) * frame;
}

TEST(HsuSagFreeTorque, ReproducesWorldTorqueAndItsOppositeByEnergyDifferences)
{
    const Quat left(Eigen::AngleAxisd(.35, Vec3(1, 2, 0).normalized()));
    const Quat right(Eigen::AngleAxisd(.72, Vec3(0, -1, 2).normalized()));
    const TorqueJoint joint{.06, .002};
    const Vec3 desired(.02, -.03, .04);
    const auto rest = InitializeLocalTorque(left, right, desired, joint, FlipMargin);
    ASSERT_TRUE(rest.has_value());
    EXPECT_NEAR(rest->norm(), 1.0, 1e-13);
    EXPECT_GT(rest->w(), 0.0);
    const Vec3 onRight = NegativeGradient([&](const Vec3& offset) {
        return BendEnergy(left, Rotate(right, offset), *rest, joint);
    });
    const Vec3 onLeft = NegativeGradient([&](const Vec3& offset) {
        return BendEnergy(Rotate(left, offset), right, *rest, joint);
    });
    EXPECT_LE((onRight - desired).norm(), 1e-10);
    EXPECT_LE((onLeft + desired).norm(), 1e-10);
}

TEST(HsuSagFreeTorque, QuaternionSignDoesNotChangeTheChosenBend)
{
    const Quat left(Eigen::AngleAxisd(.4, Vec3::UnitX()));
    const Quat right(Eigen::AngleAxisd(.8, Vec3::UnitY()));
    Quat negative = right;
    negative.coeffs() = -negative.coeffs();
    const TorqueJoint joint{.05, .004};
    const Vec3 desired(.02, .05, -.01);
    const auto base = InitializeLocalTorque(left, right, desired, joint, FlipMargin);
    const auto flipped = InitializeLocalTorque(left, negative, desired, joint, FlipMargin);
    ASSERT_TRUE(base.has_value());
    ASSERT_TRUE(flipped.has_value());
    EXPECT_TRUE(base->isApprox(*flipped, 1e-13));
    EXPECT_NEAR(BendEnergy(left, right, *base, joint),
        BendEnergy(left, negative, *flipped, joint), 1e-13);
}

TEST(HsuSagFreeTorque, RejectsSameSideAndSignMarginViolationsWithoutClampingTorque)
{
    const Quat identity = Quat::Identity();
    const Quat bent(Eigen::AngleAxisd(2.1, Vec3::UnitZ()));
    const TorqueJoint joint{1.0, 1.0};
    EXPECT_TRUE(InitializeLocalTorque(identity, bent, .8 * Vec3::UnitX(), joint, FlipMargin));
    EXPECT_FALSE(InitializeLocalTorque(identity, bent, 1.2 * Vec3::UnitX(), joint, FlipMargin));
    EXPECT_FALSE(InitializeLocalTorque(identity, identity, 1.92 * Vec3::UnitX(), joint, FlipMargin));
    EXPECT_TRUE(InitializeLocalTorque(identity, bent, 1.2 * Vec3::UnitX(),
        TorqueJoint{joint.restLength, 2.0 * joint.stiffness}, FlipMargin));
}

TEST(HsuSagFreeTorque, BalancesFixedCurvedStrandUnderGravityAndPrescribedTipReaction)
{
    const std::vector<Vec3> points{{0, .083, 0}, {.006, .068, .001},
        {.015, .051, .003}, {.026, .033, .006}, {.039, .016, .009}, {.052, .0005, .011}};
    const size_t segmentCount = points.size() - 1;
    const double shearStiffness = .025;
    std::vector<Vec3> loads(points.size(), Vec3(0, -8e-6 * 9.8, 0));
    loads.back().y() += 4e-6 * 9.8;
    std::vector<Quat> frames(segmentCount);
    std::vector<double> lengths(segmentCount);
    std::vector<Vec3> shearTorques(segmentCount);
    Vec3 internalLoad = Vec3::Zero();
    for (size_t end = points.size() - 1; end > 0; --end)
    {
        const size_t segment = end - 1;
        internalLoad -= loads[end];
        const Vec3 chord = points[segment] - points[end];
        const auto initialized = InitializeLocalForce(chord, internalLoad, shearStiffness,
            Quat::FromTwoVectors(Vec3::UnitZ(), chord));
        ASSERT_TRUE(initialized.has_value());
        frames[segment] = initialized->orientation;
        lengths[segment] = initialized->segment.restLength;
        shearTorques[segment] = lengths[segment] *
            initialized->segment.director.cross(internalLoad);
    }
    std::vector<TorqueJoint> joints;
    for (size_t joint = 0; joint + 1 < segmentCount; ++joint)
        joints.push_back({.5 * (lengths[joint] + lengths[joint + 1]), 1e-5});
    const auto rest = InitializeTorques(frames, shearTorques, joints, FlipMargin);
    ASSERT_TRUE(rest.has_value());
    for (size_t index = 0; index < rest->size(); ++index)
    {
        const auto& orientation = (*rest)[index];
        const Quat relative = frames[index].conjugate() * frames[index + 1];
        EXPECT_NEAR(orientation.norm(), 1.0, 1e-13);
        EXPECT_GE(orientation.w() * relative.w(), 0.0);
        EXPECT_GT(std::abs(orientation.coeffs().dot(relative.coeffs())), 0.0);
    }
    const auto energy = [&](const std::vector<Vec3>& positions, const std::vector<Quat>& orientations) {
        double result = 0.0;
        for (size_t segment = 0; segment < segmentCount; ++segment)
        {
            const Vec3 shear = (positions[segment] - positions[segment + 1]) / lengths[segment]
                - orientations[segment] * Vec3::UnitZ();
            result += .5 * shearStiffness * shear.squaredNorm();
        }
        for (size_t joint = 0; joint < joints.size(); ++joint)
            result += BendEnergy(orientations[joint], orientations[joint + 1], (*rest)[joint], joints[joint]);
        for (size_t point = 0; point < positions.size(); ++point)
            result -= loads[point].dot(positions[point]);
        return result;
    };
    for (size_t point = 1; point < points.size(); ++point)
    {
        const Vec3 force = NegativeGradient([&, point](const Vec3& offset) {
            auto positions = points;
            positions[point] += offset;
            return energy(positions, frames);
        });
        EXPECT_LE(force.norm(), 1e-9);
    }
    for (size_t segment = 1; segment < frames.size(); ++segment)
    {
        const Vec3 torque = NegativeGradient([&, segment](const Vec3& offset) {
            auto orientations = frames;
            orientations[segment] = Rotate(orientations[segment], offset);
            return energy(points, orientations);
        });
        EXPECT_LE(torque.norm(), 1e-9);
    }
    for (auto& joint : joints)
        joint.stiffness *= 1e-6;
    EXPECT_FALSE(InitializeTorques(frames, shearTorques, joints, FlipMargin).has_value());
}
}
