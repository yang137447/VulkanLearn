#pragma once

#include <algorithm>
#include <cmath>
#include <optional>
#include <vector>

#include <Eigen/Geometry>

namespace VL::Hair::HsuSagFree
{
struct TorqueJoint
{
    double restLength;
    double stiffness;
};

inline bool IsUnitFrame(const Eigen::Quaterniond& orientation)
{
    return orientation.coeffs().allFinite() && std::abs(orientation.norm() - 1.0) <= 1e-12;
}

inline std::optional<Eigen::Quaterniond> InitializeLocalTorque(
    const Eigen::Quaterniond& left, const Eigen::Quaterniond& right,
    const Eigen::Vector3d& torqueOnRightWorld, const TorqueJoint& joint, double flipMargin)
{
    if (!IsUnitFrame(left) || !IsUnitFrame(right) || !torqueOnRightWorld.allFinite() ||
        !std::isfinite(joint.restLength) || joint.restLength <= 0.0 ||
        !std::isfinite(joint.stiffness) || joint.stiffness <= 0.0 ||
        !std::isfinite(flipMargin) || flipMargin <= 0.0 || flipMargin >= 1.0)
        return std::nullopt;

    Eigen::Quaterniond relative = left.conjugate() * right;
    if (relative.w() < 0.0)
        relative.coeffs() = -relative.coeffs();
    const double tangentScale = .5 * joint.restLength * (joint.restLength / joint.stiffness);
    const Eigen::Vector3d tangent = tangentScale * (right.conjugate() * torqueOnRightWorld);
    const double tangentNorm = tangent.stableNorm();
    if (!std::isfinite(tangentNorm) ||
        tangentNorm > std::min(relative.w(), 1.0 - flipMargin))
        return std::nullopt;

    const double radial = std::sqrt(1.0 - tangentNorm * tangentNorm);
    return relative * Eigen::Quaterniond(radial, tangent.x(), tangent.y(), tangent.z());
}

inline std::optional<std::vector<Eigen::Quaterniond>> InitializeTorques(
    const std::vector<Eigen::Quaterniond>& frames,
    const std::vector<Eigen::Vector3d>& shearTorquesWorld,
    const std::vector<TorqueJoint>& joints, double flipMargin)
{
    if (frames.size() < 2 || frames.size() != shearTorquesWorld.size() ||
        joints.size() != frames.size() - 1 || !shearTorquesWorld.front().allFinite())
        return std::nullopt;

    std::vector<Eigen::Quaterniond> restRelative(joints.size());
    Eigen::Vector3d torqueOnRight = Eigen::Vector3d::Zero();
    for (size_t segment = frames.size() - 1; segment > 0; --segment)
    {
        torqueOnRight -= shearTorquesWorld[segment];
        const size_t index = segment - 1;
        const auto local = InitializeLocalTorque(
            frames[index], frames[segment], torqueOnRight, joints[index], flipMargin);
        if (!local)
            return std::nullopt;
        restRelative[index] = *local;
    }
    return restRelative;
}
}
