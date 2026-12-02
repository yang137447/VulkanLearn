#pragma once

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <vector>

#include <Eigen/Geometry>

namespace VL::Hair::HsuSagFree
{
struct LocalForceSolution
{
    double restLength;
    Eigen::Vector3d director;
};

struct LocalForceInitialization
{
    LocalForceSolution segment;
    Eigen::Quaterniond orientation;
};

inline std::vector<LocalForceSolution> SolveLocalForce(
    const Eigen::Vector3d& chord, const Eigen::Vector3d& force, double stiffness)
{
    const double length = chord.stableNorm();
    if (!chord.allFinite() || !force.allFinite() || !std::isfinite(length) ||
        length <= 0.0 || !std::isfinite(stiffness) || stiffness <= 0.0)
        return {};

    const Eigen::Vector3d direction = chord / length;
    const Eigen::Vector3d scaledForce = (force / stiffness) * length;
    const double magnitude = scaledForce.stableNorm();
    const double linear = 1.0 + 2.0 * direction.dot(scaledForce);
    if (!std::isfinite(magnitude) || !std::isfinite(linear) || linear <= 0.0)
        return {};
    if (magnitude == 0.0)
        return {{length, direction}};

    const double discriminantFactor = linear - 2.0 * magnitude;
    const double tolerance = 8.0 * std::numeric_limits<double>::epsilon() * linear;
    if (discriminantFactor < -tolerance)
        return {};
    const double root = std::sqrt(std::max(0.0, discriminantFactor)) *
        std::sqrt(linear + 2.0 * magnitude);
    const double denominator = linear + root;
    std::vector<LocalForceSolution> solutions;
    const auto addSolution = [&](double lengthRatio) {
        const double restLength = length * lengthRatio;
        const Eigen::Vector3d director = direction / lengthRatio - scaledForce * lengthRatio;
        if (std::isfinite(restLength) && restLength > 0.0 && director.allFinite())
            solutions.push_back({restLength, director});
    };
    addSolution(std::sqrt(2.0 / denominator));
    if (root > 0.0)
        addSolution(std::sqrt(denominator / 2.0) / magnitude);
    return solutions;
}

inline std::optional<LocalForceInitialization> InitializeLocalForce(
    const Eigen::Vector3d& chord, const Eigen::Vector3d& force, double stiffness,
    const Eigen::Quaterniond& referenceOrientation = Eigen::Quaterniond::Identity())
{
    const auto solutions = SolveLocalForce(chord, force, stiffness);
    if (solutions.empty() || !referenceOrientation.coeffs().allFinite() ||
        std::abs(referenceOrientation.norm() - 1.0) > 1e-12)
        return std::nullopt;
    const double currentLength = chord.stableNorm();
    const auto selected = std::min_element(solutions.begin(), solutions.end(),
        [currentLength](const auto& left, const auto& right) {
            return std::abs(left.restLength - currentLength) <
                std::abs(right.restLength - currentLength);
        });
    const auto alignment = Eigen::Quaterniond::FromTwoVectors(
        referenceOrientation * Eigen::Vector3d::UnitZ(), selected->director);
    return LocalForceInitialization{*selected, (alignment * referenceOrientation).normalized()};
}
}
