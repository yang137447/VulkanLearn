#include "hsuSagFreeLocalForce.h"
#include "hsuSagFreeTorque.h"
#include "hair/rod/rodContactImplicit.h"
#include "hair/rod/rodMath.h"
#include "hair/rod/rodSectionInertia.h"
#include "hair/tfxLoader.h"

#include <Eigen/Cholesky>
#include <Eigen/Eigenvalues>
#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>

namespace
{
using namespace VL::Hair::HsuSagFree;
using namespace VL::Hair::Rod;
using Json = nlohmann::json;
using Matrix43 = Eigen::Matrix<double, 4, 3>;

constexpr double Dt = .001;
constexpr unsigned Sweeps = 64;
constexpr double FlipMargin = .05;
constexpr double DecayPerSecond = 12.0;
constexpr double SphereRadius = .009;
constexpr double KickSpeed = .16;
constexpr double StopSpeed = .002;
constexpr double StabilityBendCap = 4.0;
constexpr double CapsuleClearance = .0005;
const Vec3 Gravity(0, -9.8, 0);

struct Chain
{
    std::vector<Vec3> authored;
    std::vector<Quat> balancedFrames;
    std::vector<double> lengths;
    std::vector<double> shearStiffness;
    std::vector<TorqueJoint> joints;
    std::vector<Quat> restBend;
    std::vector<double> inverseMass;
    std::vector<Vec3> inverseInertia;
    std::vector<Vec3> nodalLoads;
    double maximumShearScale = 1.0;
    double maximumBendScale = 1.0;
    double length = 0.0;
};

RestState BuildAuthored(const std::vector<Vec3>& points)
{
    std::vector<double> pins(points.size(), 1.0);
    pins[0] = pins[1] = 0.0;
    return BuildSectionInertiaRestState(points, {}, {}, pins);
}

Chain Prepare(const std::vector<Vec3>& points, double nominalBendScale = 1.0,
    const std::vector<Vec3>& reactions = {}, bool balanceGravity = true)
{
    const auto authored = BuildAuthored(points);
    Chain result;
    result.authored = points;
    result.inverseMass = authored.inverseMasses;
    result.inverseInertia = authored.inverseInertias;
    result.length = authored.totalLength;
    result.nodalLoads.resize(points.size(), Vec3::Zero());
    for (size_t point = 2; point < points.size(); ++point)
    {
        if (balanceGravity)
            result.nodalLoads[point] = authored.masses[point] * Gravity;
        if (!reactions.empty())
            result.nodalLoads[point] += reactions.at(point);
    }
    const size_t count = points.size() - 1;
    result.balancedFrames.resize(count);
    result.lengths.resize(count);
    result.shearStiffness.resize(count);
    result.joints.resize(count - 1);
    std::vector<Vec3> shearTorque(count);
    Vec3 internalLoad = Vec3::Zero();
    const Quat reverse(Eigen::AngleAxisd(Pi, Vec3::UnitX()));
    for (size_t end = count; end > 0; --end)
    {
        const size_t segment = end - 1;
        if (authored.inverseMasses[end] == 0.0)
            internalLoad.setZero();
        else
            internalLoad -= result.nodalLoads[end];
        const Vec3 chord = points[segment] - points[end];
        const double nominal = authored.stretchShear[segment].z() * authored.lengths[segment];
        const double floor = 2.0 * (chord.norm() * internalLoad.norm() - chord.dot(internalLoad));
        const double stiffness = std::max(nominal, 1.02 * floor);
        const auto mapped = InitializeLocalForce(chord, internalLoad, stiffness,
            authored.orientations[segment] * reverse);
        if (!mapped)
            throw std::runtime_error("Local force inverse is infeasible");
        result.lengths[segment] = mapped->segment.restLength;
        result.shearStiffness[segment] = stiffness;
        result.balancedFrames[segment] = mapped->orientation;
        result.maximumShearScale = std::max(result.maximumShearScale, stiffness / nominal);
        shearTorque[segment] = result.lengths[segment] * mapped->segment.director.cross(internalLoad);
    }
    Vec3 torqueOnRight = Vec3::Zero();
    for (size_t right = count - 1; right > 0; --right)
    {
        const size_t joint = right - 1;
        torqueOnRight -= shearTorque[right];
        const double length = .5 * (result.lengths[joint] + result.lengths[right]);
        const double nominal = authored.bendTwist[joint].head<2>().mean() * length;
        const double budget = std::min(std::abs(result.balancedFrames[joint].dot(
            result.balancedFrames[right])), 1.0 - FlipMargin);
        if (budget <= 0.0)
            throw std::runtime_error("Adjacent authored frames have no same-side torque budget");
        const double floor = .5 * length * length * torqueOnRight.norm() / budget;
        const double stiffness = std::max(nominal * nominalBendScale, 1.02 * floor);
        result.joints[joint] = {length, stiffness};
        result.maximumBendScale = std::max(result.maximumBendScale, stiffness / nominal);
    }
    const auto inverse = InitializeTorques(result.balancedFrames, shearTorque, result.joints, FlipMargin);
    if (!inverse)
        throw std::runtime_error("Local torque inverse is infeasible");
    result.restBend = *inverse;
    return result;
}

struct DynamicState
{
    std::vector<Vec3> points;
    std::vector<Quat> frames;
    std::vector<Vec3> velocity;
    std::vector<Vec3> angularVelocity;
};

Mat3 WorldInverseInertia(const Chain& chain, const DynamicState& state, size_t segment)
{
    if (segment == 0)
        return Mat3::Zero();
    const Mat3 rotation = state.frames[segment].toRotationMatrix();
    return rotation * chain.inverseInertia[segment].asDiagonal() * rotation.transpose();
}

void RotateWorld(Quat& frame, const Vec3& offset)
{
    frame = (Exp(offset) * frame).normalized();
}

void Stretch(const Chain& chain, DynamicState& state, size_t segment, Vec3& lambda)
{
    const double inverseLength = 1.0 / chain.lengths[segment];
    const double first = chain.inverseMass[segment];
    const double last = chain.inverseMass[segment + 1];
    const double compliance = 1.0 / (chain.shearStiffness[segment] * Dt * Dt);
    const Vec3 director = state.frames[segment] * Vec3::UnitZ();
    const Vec3 error = (state.points[segment] - state.points[segment + 1]) * inverseLength - director;
    const Mat3 jacobian = CrossMatrix(director);
    const Mat3 inverseInertia = WorldInverseInertia(chain, state, segment);
    Mat3 system = jacobian * inverseInertia * jacobian.transpose();
    system.diagonal().array() += (first + last) * inverseLength * inverseLength + compliance;
    const Vec3 delta = system.ldlt().solve(-error - compliance * lambda);
    lambda += delta;
    state.points[segment] += first * inverseLength * delta;
    state.points[segment + 1] -= last * inverseLength * delta;
    RotateWorld(state.frames[segment], inverseInertia * jacobian.transpose() * delta);
}

void Bend(const Chain& chain, DynamicState& state, size_t joint, Eigen::Vector4d& lambda)
{
    const Quat left = state.frames[joint];
    const Quat right = state.frames[joint + 1];
    const Quat relative = left.conjugate() * right;
    const double scale = 2.0 / chain.joints[joint].restLength;
    const double sign = relative.dot(chain.restBend[joint]) < 0.0 ? -1.0 : 1.0;
    const Eigen::Vector4d error = scale * (relative.coeffs() - sign * chain.restBend[joint].coeffs());
    Matrix43 jacobian;
    for (int axis = 0; axis < 3; ++axis)
    {
        const Vec3 unit = Vec3::Unit(axis);
        const Quat generator(0, unit.x(), unit.y(), unit.z());
        jacobian.col(axis) = (.5 * scale) * (left.conjugate() * generator * right).coeffs();
    }
    const Mat3 first = WorldInverseInertia(chain, state, joint);
    const Mat3 last = WorldInverseInertia(chain, state, joint + 1);
    const double compliance = 1.0 / (chain.joints[joint].stiffness * Dt * Dt);
    Eigen::Matrix4d system = jacobian * (first + last) * jacobian.transpose();
    system.diagonal().array() += compliance;
    const Eigen::Vector4d delta = system.ldlt().solve(-error - compliance * lambda);
    lambda += delta;
    RotateWorld(state.frames[joint], -first * jacobian.transpose() * delta);
    RotateWorld(state.frames[joint + 1], last * jacobian.transpose() * delta);
}

struct Probe
{
    double fraction;
    Vec3 offset;
};

Probe Closest(const Vec3& first, const Vec3& last, const Vec3& center)
{
    const Vec3 edge = last - first;
    const double denominator = edge.squaredNorm();
    const double fraction = denominator > 0.0 ?
        std::clamp((center - first).dot(edge) / denominator, 0.0, 1.0) : 0.0;
    return {fraction, first + fraction * edge - center};
}

void Contact(const Chain& chain, DynamicState& state, const Vec3& center)
{
    for (size_t segment = 0; segment + 1 < state.points.size(); ++segment)
    {
        const auto probe = Closest(state.points[segment], state.points[segment + 1], center);
        const double distance = probe.offset.norm();
        if (distance >= SphereRadius)
            continue;
        const double first = 1.0 - probe.fraction;
        const double last = probe.fraction;
        const double inverseFirst = chain.inverseMass[segment];
        const double inverseLast = chain.inverseMass[segment + 1];
        const double denominator = inverseFirst * first * first + inverseLast * last * last;
        if (denominator <= 0.0)
            continue;
        const Vec3 direction = distance > 1e-12 ?
            (probe.offset / distance).eval() : (-Vec3::UnitX()).eval();
        const Vec3 correction = ((SphereRadius - distance) / denominator) * direction;
        state.points[segment] += (inverseFirst * first) * correction;
        state.points[segment + 1] += (inverseLast * last) * correction;
    }
}

bool Step(const Chain& chain, DynamicState& state, const std::optional<Vec3>& sphere,
    unsigned sweeps = Sweeps)
{
    const auto oldPoints = state.points;
    const auto oldFrames = state.frames;
    for (size_t point = 2; point < state.points.size(); ++point)
        state.points[point] += Dt * (state.velocity[point] + Dt * Gravity);
    for (size_t segment = 1; segment < state.frames.size(); ++segment)
        RotateWorld(state.frames[segment], Dt * state.angularVelocity[segment]);
    std::vector<Vec3> shear(chain.lengths.size(), Vec3::Zero());
    std::vector<Eigen::Vector4d> bend(chain.joints.size(), Eigen::Vector4d::Zero());
    for (unsigned sweep = 0; sweep < sweeps; ++sweep)
    {
        for (size_t index = 0; index < shear.size(); ++index)
        {
            const size_t segment = sweep % 2 == 0 ? index : shear.size() - 1 - index;
            Stretch(chain, state, segment, shear[segment]);
        }
        for (size_t index = 0; index < bend.size(); ++index)
        {
            const size_t joint = sweep % 2 == 0 ? index : bend.size() - 1 - index;
            Bend(chain, state, joint, bend[joint]);
        }
        if (sphere)
            Contact(chain, state, *sphere);
    }
    const double decay = std::exp(-DecayPerSecond * Dt);
    for (size_t point = 2; point < state.points.size(); ++point)
    {
        state.velocity[point] = decay / Dt * (state.points[point] - oldPoints[point]);
        if (!state.velocity[point].allFinite())
            return false;
    }
    for (size_t segment = 1; segment < state.frames.size(); ++segment)
    {
        state.angularVelocity[segment] = decay / Dt *
            Log(state.frames[segment] * oldFrames[segment].conjugate());
        if (!state.angularVelocity[segment].allFinite())
            return false;
    }
    return true;
}

double Deviation(const std::vector<Vec3>& first, const std::vector<Vec3>& last)
{
    double maximum = 0.0;
    for (size_t index = 0; index < first.size(); ++index)
        maximum = std::max(maximum, (first[index] - last[index]).norm());
    return maximum;
}

double Penetration(const std::vector<Vec3>& points, const Vec3& center)
{
    double maximum = 0.0;
    for (size_t index = 1; index < points.size(); ++index)
        maximum = std::max(maximum,
            SphereRadius - Closest(points[index - 1], points[index], center).offset.norm());
    return maximum;
}

double Ramp(double amount)
{
    const double fraction = std::clamp(amount, 0.0, 1.0);
    return fraction * fraction * (3.0 - 2.0 * fraction);
}

DynamicState InitialState(const Chain& chain)
{
    return {chain.authored, chain.balancedFrames,
        std::vector<Vec3>(chain.authored.size(), Vec3::Zero()),
        std::vector<Vec3>(chain.balancedFrames.size(), Vec3::Zero())};
}

double Potential(const Chain& chain, const DynamicState& state, bool relativeLoads = false)
{
    double result = 0.0;
    for (size_t segment = 0; segment < chain.lengths.size(); ++segment)
    {
        const Vec3 error = (state.points[segment] - state.points[segment + 1]) /
            chain.lengths[segment] - state.frames[segment] * Vec3::UnitZ();
        result += .5 * chain.shearStiffness[segment] * error.squaredNorm();
    }
    for (size_t joint = 0; joint < chain.joints.size(); ++joint)
    {
        const Quat relative = state.frames[joint].conjugate() * state.frames[joint + 1];
        const double sign = relative.dot(chain.restBend[joint]) < 0.0 ? -1.0 : 1.0;
        const double scale = 2.0 / chain.joints[joint].restLength;
        const Eigen::Vector4d error = scale * (relative.coeffs() - sign * chain.restBend[joint].coeffs());
        result += .5 * chain.joints[joint].stiffness * error.squaredNorm();
    }
    for (size_t point = 2; point < state.points.size(); ++point)
    {
        const Vec3 position = relativeLoads ? (state.points[point] - chain.authored[point]).eval() :
            state.points[point];
        result -= chain.nodalLoads[point].dot(position);
    }
    return result;
}

constexpr double ReferenceContactStiffness = 2000.0;
constexpr double ReferenceContactOnset = 1e-5;
constexpr double CapsuleGradientTolerance = 1e-10;
constexpr double ShapeSlackFraction = .02;
constexpr double ShapeRampFraction = .03;

struct WeakShape
{
    const std::vector<Vec3>& reference;
    double gravityFraction;
};

struct ShapeSample
{
    double energy = 0.0;
    Vec3 gradient = Vec3::Zero();
    Mat3 hessian = Mat3::Zero();
};

ShapeSample EvaluateWeakShape(const Vec3& displacement, double length, double forceCap, bool curvature)
{
    const double distance = displacement.norm();
    const double excess = distance - ShapeSlackFraction * length;
    if (excess <= 0.0)
        return {};
    const double width = ShapeRampFraction * length;
    const double ramp = std::min(1.0, excess / width);
    const double force = forceCap * ramp * ramp * (3.0 - 2.0 * ramp);
    const Vec3 direction = displacement / distance;
    ShapeSample result;
    result.energy = forceCap * (width * ramp * ramp * ramp * (1.0 - .5 * ramp) +
        std::max(0.0, excess - width));
    result.gradient = force * direction;
    if (curvature)
    {
        const double slope = 6.0 * forceCap * ramp * (1.0 - ramp) / width;
        const double tangent = force / distance;
        result.hessian = tangent * Mat3::Identity() + (slope - tangent) * direction * direction.transpose();
    }
    return result;
}

Mat3 LeftJacobian(const Vec3& offset)
{
    const Mat3 cross = CrossMatrix(offset);
    const double squared = offset.squaredNorm();
    if (squared < 1e-8)
        return Mat3::Identity() + .5 * cross + (cross * cross) / 6.0;
    const double angle = std::sqrt(squared);
    return Mat3::Identity() + ((1.0 - std::cos(angle)) / squared) * cross +
        ((angle - std::sin(angle)) / (squared * angle)) * cross * cross;
}

double AccumulateForces(const Chain& chain, const DynamicState& state,
    const std::optional<Vec3>& sphere, std::vector<Vec3>& forces, std::vector<Vec3>& torques)
{
    for (size_t point = 2; point < state.points.size(); ++point)
        forces[point] = chain.nodalLoads[point];
    for (size_t segment = 0; segment < chain.lengths.size(); ++segment)
    {
        const Vec3 director = state.frames[segment] * Vec3::UnitZ();
        const Vec3 error = (state.points[segment] - state.points[segment + 1]) /
            chain.lengths[segment] - director;
        const Vec3 exerted = (chain.shearStiffness[segment] / chain.lengths[segment]) * error;
        forces[segment] -= exerted;
        forces[segment + 1] += exerted;
        torques[segment] += chain.shearStiffness[segment] * director.cross(error);
    }
    for (size_t joint = 0; joint < chain.joints.size(); ++joint)
    {
        const Quat relative = state.frames[joint].conjugate() * state.frames[joint + 1];
        const double sign = relative.dot(chain.restBend[joint]) < 0.0 ? -1.0 : 1.0;
        const Vec3 arm = (relative.conjugate() * chain.restBend[joint]).vec();
        const double length = chain.joints[joint].restLength;
        const Vec3 torque = (2.0 * sign * chain.joints[joint].stiffness / (length * length)) *
            (state.frames[joint + 1] * arm);
        torques[joint] -= torque;
        torques[joint + 1] += torque;
    }
    double contactEnergy = 0.0;
    if (sphere)
        for (size_t segment = 0; segment + 1 < state.points.size(); ++segment)
        {
            const auto contact = Closest(state.points[segment], state.points[segment + 1], *sphere);
            const double distance = contact.offset.norm();
            if (distance >= SphereRadius)
                continue;
            const Vec3 normal = distance > 1e-12 ?
                (contact.offset / distance).eval() : (-Vec3::UnitX()).eval();
            const double overlap = SphereRadius - distance;
            const double onset = ReferenceContactOnset;
            const double magnitude = ReferenceContactStiffness *
                (overlap <= onset ? .5 * overlap * overlap / onset : overlap - .5 * onset);
            const Vec3 force = magnitude * normal;
            forces[segment] += (1.0 - contact.fraction) * force;
            forces[segment + 1] += contact.fraction * force;
            contactEnergy += ReferenceContactStiffness *
                (overlap <= onset ? overlap * overlap * overlap / (6.0 * onset) :
                    .5 * overlap * (overlap - onset) + onset * onset / 6.0);
        }
    return contactEnergy;
}

struct FrozenFriction
{
    size_t point;
    Vec3 normal;
    Vec3 surfaceDelta;
    double forceCap;
    double lastWeight = 0.0;
};

Vec3 FrictionDisplacement(const FrozenFriction& contact, const DynamicState& initial, const DynamicState& current)
{
    const Vec3 first = current.points[contact.point] - initial.points[contact.point];
    if (contact.lastWeight == 0.0)
        return first;
    return (1.0 - contact.lastWeight) * first +
        contact.lastWeight * (current.points[contact.point + 1] - initial.points[contact.point + 1]);
}

constexpr double RegularizedSlipSpeed = .00002;
constexpr double FrictionForceTolerance = 1e-7;

ShapeSample FrictionPotential(const FrozenFriction& contact, const Vec3& displacement,
    double dt, bool curvature)
{
    const Vec3 relative = displacement - contact.surfaceDelta;
    const Vec3 tangent = relative - relative.dot(contact.normal) * contact.normal;
    const double smoothing = RegularizedSlipSpeed * dt;
    const double denominator = std::sqrt(tangent.squaredNorm() + smoothing * smoothing);
    ShapeSample sample;
    sample.energy = contact.forceCap * tangent.squaredNorm() / (denominator + smoothing);
    sample.gradient = (contact.forceCap / denominator) * tangent;
    if (curvature)
    {
        const Mat3 projection = Mat3::Identity() - contact.normal * contact.normal.transpose();
        const Vec3 direction = tangent / denominator;
        sample.hessian = (contact.forceCap / denominator) *
            (projection - direction * direction.transpose());
    }
    return sample;
}

struct SegmentCapsuleProbe
{
    Vec3 offset = Vec3::Zero();
    double fraction = 0.0;
};

SegmentCapsuleProbe ClosestSegmentCapsule(const Vec3& first, const Vec3& last,
    const CollisionCapsule& capsule)
{
    const Vec3 strand = last - first;
    const Vec3 axis = capsule.b - capsule.a;
    const Vec3 origin = first - capsule.a;
    const double strandSquared = strand.squaredNorm();
    const double axisSquared = axis.squaredNorm();
    const double alignment = strand.dot(axis);
    const double alongStrand = origin.dot(strand);
    const double alongAxis = origin.dot(axis);
    SegmentCapsuleProbe best;
    double bestSquared = std::numeric_limits<double>::infinity();
    const auto consider = [&](double fraction, double axisFraction) {
        const Vec3 offset = origin + fraction * strand - axisFraction * axis;
        const double squared = offset.squaredNorm();
        if (squared < bestSquared)
        {
            bestSquared = squared;
            best = {offset, fraction};
        }
    };
    const auto fraction = [](double numerator, double denominator) {
        return denominator > 0.0 ? std::clamp(numerator / denominator, 0.0, 1.0) : 0.0;
    };
    consider(0.0, fraction(alongAxis, axisSquared));
    consider(1.0, fraction(alongAxis + alignment, axisSquared));
    consider(fraction(-alongStrand, strandSquared), 0.0);
    consider(fraction(alignment - alongStrand, strandSquared), 1.0);
    const double determinant = strandSquared * axisSquared - alignment * alignment;
    if (determinant > 1e-14 * strandSquared * axisSquared)
    {
        const double onStrand = (alignment * alongAxis - axisSquared * alongStrand) / determinant;
        const double onAxis = (strandSquared * alongAxis - alignment * alongStrand) / determinant;
        if (onStrand > 0.0 && onStrand < 1.0 && onAxis > 0.0 && onAxis < 1.0)
            consider(onStrand, onAxis);
    }
    return best;
}

double AccumulateSegmentShoulder(const CollisionCapsule& capsule, const DynamicState& state,
    std::vector<Vec3>& forces, Eigen::MatrixXd* hessian, double lengthScale)
{
    double energy = 0.0;
    const double radius = capsule.radius + CapsuleClearance;
    const Vec3 minimum = capsule.a.cwiseMin(capsule.b).array() - radius;
    const Vec3 maximum = capsule.a.cwiseMax(capsule.b).array() + radius;
    for (size_t segment = 1; segment + 1 < state.points.size(); ++segment)
    {
        const Vec3& first = state.points[segment];
        const Vec3& last = state.points[segment + 1];
        if ((first.cwiseMin(last).array() > maximum.array()).any() ||
            (first.cwiseMax(last).array() < minimum.array()).any())
            continue;
        const auto probe = ClosestSegmentCapsule(first, last, capsule);
        const double distance = probe.offset.norm();
        if (distance >= radius)
            continue;
        const double overlap = radius - distance;
        if (distance <= 1e-12)
            throw std::runtime_error("Segment contact normal is undefined on capsule axis");
        const Vec3 normal = probe.offset / distance;
        const Vec3 force = (ReferenceContactStiffness * overlap) * normal;
        forces[segment] += (1.0 - probe.fraction) * force;
        forces[segment + 1] += probe.fraction * force;
        if (hessian)
        {
            const Mat3 block = (ReferenceContactStiffness * lengthScale * lengthScale) *
                normal * normal.transpose();
            const std::array<double, 2> weights{1.0 - probe.fraction, probe.fraction};
            for (size_t row = 0; row < weights.size(); ++row)
                for (size_t column = 0; column < weights.size(); ++column)
                    if (segment + row >= 2 && segment + column >= 2)
                        hessian->block<3, 3>(3 * (segment + row - 2), 3 * (segment + column - 2)) +=
                            (weights[row] * weights[column]) * block;
        }
        energy += .5 * ReferenceContactStiffness * overlap * overlap;
    }
    return energy;
}

bool StepImplicitReference(const Chain& chain, DynamicState& state,
    const std::optional<Vec3>& sphere, std::string* failure = nullptr,
    unsigned* roundoffTerminations = nullptr,
    const std::vector<ContactConstraint>* capsules = nullptr, double dt = Dt,
    const WeakShape* weakShape = nullptr, const std::vector<FrozenFriction>* frozenFriction = nullptr,
    Json* rejectedStep = nullptr, const CollisionCapsule* continuousShoulder = nullptr,
    unsigned* trustLimitedIterations = nullptr)
{
    const double tolerance = capsules ? CapsuleGradientTolerance : 2e-12;
    const size_t freePoints = state.points.size() - 2;
    const size_t freeFrames = state.frames.size() - 1;
    const auto degrees = static_cast<Eigen::Index>(3 * (freePoints + freeFrames));
    const double lengthScale = chain.length / static_cast<double>(chain.lengths.size());
    auto displaced = state;
    std::vector<Mat3> frameMass(freeFrames);
    for (size_t segment = 0; segment < freeFrames; ++segment)
    {
        const Mat3 rotation = state.frames[segment + 1].toRotationMatrix();
        frameMass[segment] = rotation *
            chain.inverseInertia[segment + 1].cwiseInverse().asDiagonal() * rotation.transpose() /
            (dt * dt);
    }
    const auto pointOffset = [](size_t point) { return static_cast<Eigen::Index>(3 * point); };
    const auto frameOffset = [freePoints](size_t segment) {
        return static_cast<Eigen::Index>(3 * (freePoints + segment));
    };
    const auto evaluate = [&](const Eigen::VectorXd& trial, Eigen::VectorXd& gradient,
                              bool sampleExtraEnergies = true, Eigen::MatrixXd* hessian = nullptr) {
        auto candidate = state;
        double kinetic = 0.0;
        for (size_t point = 0; point < freePoints; ++point)
        {
            const Vec3 delta = lengthScale * trial.segment<3>(pointOffset(point));
            const Vec3 defect = delta - dt * state.velocity[point + 2];
            const double mass = 1.0 / (dt * dt * chain.inverseMass[point + 2]);
            candidate.points[point + 2] += delta;
            kinetic += .5 * mass * defect.squaredNorm();
            gradient.segment<3>(pointOffset(point)) = (lengthScale * mass) * defect;
        }
        for (size_t segment = 0; segment < freeFrames; ++segment)
        {
            const Vec3 delta = trial.segment<3>(frameOffset(segment));
            const Vec3 defect = delta - dt * state.angularVelocity[segment + 1];
            RotateWorld(candidate.frames[segment + 1], delta);
            gradient.segment<3>(frameOffset(segment)) = frameMass[segment] * defect;
            kinetic += .5 * defect.dot(frameMass[segment] * defect);
        }
        std::vector<Vec3> forces(state.points.size(), Vec3::Zero());
        std::vector<Vec3> torques(state.frames.size(), Vec3::Zero());
        double extraEnergy = AccumulateForces(chain, candidate, sphere, forces, torques);
        if (continuousShoulder && sampleExtraEnergies)
            extraEnergy += AccumulateSegmentShoulder(*continuousShoulder, candidate, forces, hessian, lengthScale);
        if (capsules && sampleExtraEnergies)
            for (size_t point = 0; point < freePoints; ++point)
                for (const auto& capsule : *capsules)
                {
                    const auto geometry = capsule.sample(candidate.points[point + 2]);
                    const double gap = geometry.distance - CapsuleClearance;
                    if (!geometry.valid || gap >= 0.0)
                        continue;
                    const double stiffness = ReferenceContactStiffness;
                    extraEnergy += .5 * stiffness * gap * gap;
                    forces[point + 2] -= (stiffness * gap) * geometry.gradient;
                    if (hessian)
                        hessian->block<3, 3>(pointOffset(point), pointOffset(point)) +=
                            (stiffness * lengthScale * lengthScale) *
                            (geometry.gradient * geometry.gradient.transpose() + gap * geometry.hessian);
                }
        if (weakShape && sampleExtraEnergies)
            for (size_t point = 0; point < freePoints; ++point)
            {
                const size_t node = point + 2;
                const auto shape = EvaluateWeakShape(candidate.points[node] - weakShape->reference[node],
                    chain.length, weakShape->gravityFraction * Gravity.norm() / chain.inverseMass[node],
                    hessian != nullptr);
                extraEnergy += shape.energy;
                forces[node] -= shape.gradient;
                if (hessian)
                    hessian->block<3, 3>(pointOffset(point), pointOffset(point)) +=
                        lengthScale * lengthScale * shape.hessian;
            }
        if (frozenFriction && sampleExtraEnergies)
            for (const auto& entry : *frozenFriction)
            {
                if (entry.forceCap == 0.0)
                    continue;
                const auto sample = FrictionPotential(entry, FrictionDisplacement(entry, state, candidate),
                    dt, hessian != nullptr);
                extraEnergy += sample.energy;
                const std::array<double, 2> weights{1.0 - entry.lastWeight, entry.lastWeight};
                for (size_t endpoint = 0; endpoint < weights.size(); ++endpoint)
                    if (weights[endpoint] > 0.0)
                        forces[entry.point + endpoint] -= weights[endpoint] * sample.gradient;
                if (hessian)
                    for (size_t row = 0; row < weights.size(); ++row)
                        for (size_t column = 0; column < weights.size(); ++column)
                            if (weights[row] > 0.0 && weights[column] > 0.0 &&
                                entry.point + row >= 2 && entry.point + column >= 2)
                                hessian->block<3, 3>(pointOffset(entry.point + row - 2),
                                    pointOffset(entry.point + column - 2)) +=
                                    (weights[row] * weights[column] * lengthScale * lengthScale) * sample.hessian;
            }
        for (size_t point = 0; point < freePoints; ++point)
            gradient.segment<3>(pointOffset(point)) -= lengthScale * forces[point + 2];
        for (size_t segment = 0; segment < freeFrames; ++segment)
            gradient.segment<3>(frameOffset(segment)) -=
                LeftJacobian(trial.segment<3>(frameOffset(segment))).transpose() * torques[segment + 1];
        return kinetic + extraEnergy + Potential(chain, candidate, capsules != nullptr);
    };

    Eigen::VectorXd offset = Eigen::VectorXd::Zero(degrees);
    Eigen::VectorXd gradient(degrees);
    double value = evaluate(offset, gradient);
    const double initialValue = value;
    const double initialResidual = gradient.cwiseAbs().maxCoeff();
    unsigned newtonIterations = 0, shiftedIterations = 0, chartRejections = 0;
    double lastAcceptedScale = 0.0;
    double minimumNegativeEigenvalue = 0.0;
    bool roundoffLimited = false;
    const auto saveRejection = [&](const char* reason) {
        if (!rejectedStep)
            return;
        double residual = std::numeric_limits<double>::quiet_NaN();
        double numericalSlope = std::numeric_limits<double>::quiet_NaN();
        Eigen::Index component = 0;
        if (gradient.allFinite())
        {
            residual = gradient.cwiseAbs().maxCoeff(&component);
            constexpr double probe = 1e-6;
            const Eigen::VectorXd axis = probe * Eigen::VectorXd::Unit(degrees, component);
            Eigen::VectorXd scratch(degrees);
            const double plus = evaluate(offset + axis, scratch);
            const double minus = evaluate(offset - axis, scratch);
            numericalSlope = (plus - minus) / (2.0 * probe);
        }
        *rejectedStep = {{"reason", reason}, {"newton_iterations", newtonIterations},
            {"initial_objective_j", initialValue}, {"final_objective_j", value},
            {"initial_scaled_residual_j", initialResidual}, {"final_scaled_residual_j", residual},
            {"residual_threshold_j", tolerance}, {"largest_gradient_component", component},
            {"analytic_gradient_component_j", gradient[component]}, {"numerical_gradient_component_j", numericalSlope},
            {"hessian_shift_iterations", shiftedIterations}, {"most_negative_unshifted_eigenvalue_j", minimumNegativeEigenvalue},
            {"rotation_chart_rejections", chartRejections}, {"last_accepted_line_scale", lastAcceptedScale}};
    };
    const auto reject = [&](const char* reason) {
        saveRejection(reason);
        if (failure)
            *failure = reason;
        return false;
    };
    for (unsigned iteration = 0; iteration < 64 && gradient.cwiseAbs().maxCoeff() > tolerance; ++iteration)
    {
        ++newtonIterations;
        if (!std::isfinite(value) || !gradient.allFinite())
            return reject("nonfinite_objective");
        Eigen::MatrixXd hessian(degrees, degrees);
        constexpr double hessianStep = 1e-5;
        Eigen::VectorXd positive(degrees), negative(degrees);
        for (Eigen::Index column = 0; column < degrees; ++column)
        {
            const Eigen::VectorXd axis = hessianStep * Eigen::VectorXd::Unit(degrees, column);
            evaluate(offset + axis, positive, false);
            evaluate(offset - axis, negative, false);
            hessian.col(column) = (positive - negative) / (2.0 * hessianStep);
        }
        hessian = .5 * (hessian + hessian.transpose()).eval();
        if (capsules || weakShape || frozenFriction || continuousShoulder)
            evaluate(offset, gradient, true, &hessian);
        if (!hessian.allFinite())
            return reject("nonfinite_hessian");
        Eigen::LDLT<Eigen::MatrixXd> factor(hessian);
        const bool unshiftedPositive = factor.info() == Eigen::Success &&
            factor.isPositive() && factor.vectorD().minCoeff() > 0.0;
        Eigen::VectorXd direction;
        if (!unshiftedPositive)
        {
            Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd> eigen(hessian,
                trustLimitedIterations ? Eigen::ComputeEigenvectors : Eigen::EigenvaluesOnly);
            if (eigen.info() != Eigen::Success)
                return reject("hessian_eigensolve");
            const double smallest = eigen.eigenvalues().minCoeff();
            minimumNegativeEigenvalue = std::min(minimumNegativeEigenvalue, smallest);
            ++shiftedIterations;
            const double floor = std::max(0.0, -smallest) + 1e-8;
            if (trustLimitedIterations)
            {
                constexpr double radius = .25;
                const Eigen::VectorXd spectralGradient = eigen.eigenvectors().transpose() * -gradient;
                const auto spectralStep = [&](double shift) -> Eigen::VectorXd {
                    return (spectralGradient.array() / (eigen.eigenvalues().array() + shift)).matrix();
                };
                Eigen::VectorXd coordinates = spectralStep(floor);
                if (coordinates.norm() > radius)
                {
                    double low = floor;
                    double high = floor + spectralGradient.norm() / radius;
                    for (unsigned bracket = 0; bracket < 32; ++bracket)
                    {
                        const double middle = .5 * (low + high);
                        if (spectralStep(middle).norm() > radius)
                            low = middle;
                        else
                            high = middle;
                    }
                    coordinates = spectralStep(high);
                    ++*trustLimitedIterations;
                }
                direction = eigen.eigenvectors() * coordinates;
            }
            else
            {
                hessian.diagonal().array() += floor;
                factor.compute(hessian);
                if (factor.info() != Eigen::Success)
                    return reject("hessian_factorization");
                direction = factor.solve(-gradient);
            }
        }
        else
            direction = factor.solve(-gradient);
        const double slope = gradient.dot(direction);
        if (!direction.allFinite() || slope >= 0.0)
            return reject("non_descent_direction");
        Eigen::VectorXd trialGradient(degrees);
        bool accepted = false;
        const double firstStep = std::min(1.0, .25 / direction.cwiseAbs().maxCoeff());
        for (double step = firstStep; step >= firstStep / 65536.0; step *= .5)
        {
            const Eigen::VectorXd trial = offset + step * direction;
            bool inChart = true;
            for (size_t segment = 0; segment < freeFrames; ++segment)
                if (trial.segment<3>(frameOffset(segment)).norm() >= .9 * RotationLimit)
                {
                    inChart = false;
                    break;
                }
            if (!inChart)
            {
                ++chartRejections;
                continue;
            }
            const double next = evaluate(trial, trialGradient);
            if (trialGradient.allFinite() && std::isfinite(next) &&
                next <= value + 1e-4 * step * slope)
            {
                offset = trial;
                gradient = trialGradient;
                value = next;
                accepted = true;
                lastAcceptedScale = step;
                break;
            }
        }
        if (!accepted)
        {
            const double gradientNorm = gradient.cwiseAbs().maxCoeff();
            const double correctionNorm = direction.cwiseAbs().maxCoeff();
            const double objectiveRoundoff =
                8.0 * std::numeric_limits<double>::epsilon() * std::abs(value);
            if (unshiftedPositive && gradientNorm <= 1e-10 && correctionNorm <= 1e-8 &&
                -slope <= objectiveRoundoff)
            {
                roundoffLimited = true;
                if (roundoffTerminations)
                    ++*roundoffTerminations;
                break;
            }
            if (failure)
            {
                std::ostringstream details;
                details << std::setprecision(8) << "line_search gradient="
                    << gradientNorm << " value=" << value
                    << " slope=" << slope << " step_norm=" << correctionNorm;
                *failure = details.str();
            }
            saveRejection("line_search");
            return false;
        }
    }
    if (!gradient.allFinite() || (!roundoffLimited && gradient.cwiseAbs().maxCoeff() > tolerance))
        return reject("iteration_budget");
    const double decay = std::exp(-DecayPerSecond * dt) / dt;
    for (size_t point = 0; point < freePoints; ++point)
    {
        const Vec3 delta = lengthScale * offset.segment<3>(pointOffset(point));
        displaced.points[point + 2] += delta;
        displaced.velocity[point + 2] = decay * delta;
    }
    for (size_t segment = 0; segment < freeFrames; ++segment)
    {
        const Vec3 delta = offset.segment<3>(frameOffset(segment));
        RotateWorld(displaced.frames[segment + 1], delta);
        displaced.angularVelocity[segment + 1] = decay * delta;
    }
    state = std::move(displaced);
    return true;
}

struct FrictionIterationEvidence
{
    unsigned maxOuterIterations = 0;
    double maxForceMismatch = 0.0;
    double maxSeparatedForce = 0.0;
    double relativeDissipation = 0.0;
};

struct SegmentFrictionInput
{
    const CollisionCapsule& geometry;
    const ContactConstraint& movingSurface;
    Vec3 pinnedPointDelta;
};

struct SplitSegmentFrictionEvidence
{
    unsigned impulses = 0;
    double maxImpulseRatio = 0.0;
    double dissipation = 0.0;
};

void ApplySplitSegmentFriction(const Chain& chain, DynamicState& state, const std::vector<Vec3>& oldPoints,
    size_t segment, double lastWeight, const ContactGeometry& surface, double dt,
    double coefficient, double normalForce, SplitSegmentFrictionEvidence& evidence)
{
    const double firstWeight = 1.0 - lastWeight;
    const double invMassFirst = chain.inverseMass[segment];
    const double invMassLast = chain.inverseMass[segment + 1];
    const double effectiveInverseMass = firstWeight * firstWeight * invMassFirst +
        lastWeight * lastWeight * invMassLast;
    if (effectiveInverseMass <= 0.0 || normalForce <= 0.0)
        return;
    const Vec3 firstVelocity = invMassFirst > 0.0 ? state.velocity[segment] :
        ((state.points[segment] - oldPoints[segment]) / dt).eval();
    const Vec3 relativeVelocity = firstWeight * firstVelocity +
        lastWeight * state.velocity[segment + 1] - surface.surfaceVelocity;
    const Vec3 tangent = relativeVelocity - relativeVelocity.dot(surface.gradient) * surface.gradient;
    const double speed = tangent.norm();
    if (speed == 0.0)
        return;
    const double normalImpulse = dt * normalForce;
    const double impulse = std::min(coefficient * normalImpulse, speed / effectiveInverseMass);
    const Vec3 correction = (impulse / speed) * tangent;
    state.velocity[segment] -= (firstWeight * invMassFirst) * correction;
    state.velocity[segment + 1] -= (lastWeight * invMassLast) * correction;
    ++evidence.impulses;
    evidence.maxImpulseRatio = std::max(evidence.maxImpulseRatio, impulse / normalImpulse);
    evidence.dissipation += impulse * (speed - .5 * effectiveInverseMass * impulse);
}

bool StepWithIteratedFriction(const Chain& chain, DynamicState& state,
    const std::vector<ContactConstraint>& constraints, const std::string& shoulder, const Vec3& surfaceDelta,
    double dt, double coefficient, std::string& failure, unsigned& roundoff, FrictionIterationEvidence& evidence,
    bool useSampledSurfaceVelocity = false, const SegmentFrictionInput* continuous = nullptr,
    unsigned* trustLimitedIterations = nullptr, Json* rejectedStep = nullptr)
{
    const auto freeze = [&](const DynamicState& candidate) {
        std::vector<FrozenFriction> samples;
        if (continuous)
        {
            samples.reserve(state.points.size() - 2);
            for (size_t segment = 1; segment + 1 < state.points.size(); ++segment)
            {
                const auto probe = ClosestSegmentCapsule(candidate.points[segment], candidate.points[segment + 1],
                    continuous->geometry);
                const double overlap = continuous->geometry.radius + CapsuleClearance - probe.offset.norm();
                if (overlap <= 0.0)
                {
                    samples.push_back({segment, Vec3::Zero(), Vec3::Zero(), 0.0, probe.fraction});
                    continue;
                }
                const Vec3 closest = (1.0 - probe.fraction) * candidate.points[segment] +
                    probe.fraction * candidate.points[segment + 1];
                const auto geometry = continuous->movingSurface.sample(closest);
                if (!geometry.valid)
                    throw std::runtime_error("Invalid shoulder surface during friction iteration");
                Vec3 delta = dt * geometry.surfaceVelocity;
                if (segment == 1)
                    delta -= (1.0 - probe.fraction) * continuous->pinnedPointDelta;
                samples.push_back({segment, geometry.gradient.normalized(), delta,
                    coefficient * ReferenceContactStiffness * overlap, probe.fraction});
            }
            return samples;
        }
        samples.reserve((state.points.size() - 2) * constraints.size());
        for (size_t point = 2; point < state.points.size(); ++point)
            for (const auto& capsule : constraints)
            {
                const auto geometry = capsule.sample(candidate.points[point]);
                if (!geometry.valid)
                    throw std::runtime_error("Invalid capsule during friction iteration");
                const Vec3 delta = useSampledSurfaceVelocity ? (dt * geometry.surfaceVelocity).eval() :
                    (capsule.identity == shoulder ? surfaceDelta : Vec3::Zero().eval());
                samples.push_back({point, geometry.gradient.normalized(), delta,
                    coefficient * ReferenceContactStiffness * std::max(0.0, CapsuleClearance - geometry.distance)});
            }
        return samples;
    };
    auto frozen = freeze(state);
    double lastMismatch = 0.0;
    double lastSeparated = 0.0;
    for (unsigned iteration = 1; iteration <= 48; ++iteration)
    {
        auto trial = state;
        if (!StepImplicitReference(chain, trial, std::nullopt, &failure, &roundoff, &constraints,
                dt, nullptr, &frozen, rejectedStep, continuous ? &continuous->geometry : nullptr,
                trustLimitedIterations))
        {
            if (rejectedStep)
                (*rejectedStep)["friction_outer_iteration"] = iteration;
            return false;
        }
        auto updated = freeze(trial);
        double mismatch = 0.0;
        double separated = 0.0;
        double dissipation = 0.0;
        for (size_t index = 0; index < frozen.size(); ++index)
        {
            const auto& sample = frozen[index];
            const auto& fresh = updated[index];
            if (sample.forceCap == 0.0 && fresh.forceCap == 0.0)
                continue;
            const Vec3 displacement = FrictionDisplacement(sample, state, trial);
            const Vec3 used = FrictionPotential(sample, displacement, dt, false).gradient;
            const Vec3 actual = FrictionPotential(fresh, FrictionDisplacement(fresh, state, trial), dt, false).gradient;
            mismatch = std::max({mismatch,
                ((1.0 - sample.lastWeight) * used - (1.0 - fresh.lastWeight) * actual).norm(),
                (sample.lastWeight * used - fresh.lastWeight * actual).norm()});
            if (fresh.forceCap == 0.0)
                separated = std::max(separated, used.norm());
            dissipation += used.dot(displacement - sample.surfaceDelta);
        }
        lastMismatch = mismatch;
        lastSeparated = separated;
        if (mismatch <= FrictionForceTolerance && separated <= 1e-11)
        {
            evidence.maxOuterIterations = std::max(evidence.maxOuterIterations, iteration);
            evidence.maxForceMismatch = std::max(evidence.maxForceMismatch, mismatch);
            evidence.maxSeparatedForce = std::max(evidence.maxSeparatedForce, separated);
            evidence.relativeDissipation += dissipation;
            state = std::move(trial);
            return true;
        }
        for (size_t index = 0; index < frozen.size(); ++index)
            if (frozen[index].forceCap > 0.0 && updated[index].forceCap > 0.0)
                updated[index].forceCap = .5 * (frozen[index].forceCap + updated[index].forceCap);
        frozen = std::move(updated);
    }
    failure = "friction_outer_iteration_budget";
    if (rejectedStep)
        *rejectedStep = {{"reason", failure}, {"friction_outer_iteration", 48},
            {"coupled_force_mismatch_n", lastMismatch}, {"separated_force_n", lastSeparated}};
    return false;
}

struct ActiveCapsule
{
    size_t point;
    const ContactConstraint& constraint;
    double reaction;
};

Json DiagnoseStatic(const Chain& chain, bool includeForward = true, const ActiveCapsule* active = nullptr,
    const std::vector<ContactConstraint>* witnessConstraints = nullptr)
{
    const size_t freePoints = chain.authored.size() - 2;
    const size_t freeFrames = chain.balancedFrames.size() - 1;
    const double scale = chain.length / static_cast<double>(chain.lengths.size());
    const Eigen::Index count = static_cast<Eigen::Index>(3 * (freePoints + freeFrames));
    Eigen::MatrixXd tangent;
    ContactGeometry base;
    if (active)
    {
        base = active->constraint.sample(chain.authored.at(active->point));
        if (active->point < 2 || !base.valid || active->reaction <= 0.0 ||
            std::abs(base.distance - CapsuleClearance) > 1e-9 * chain.length)
            throw std::runtime_error("Expected a single strictly active capsule at zero gap");
        const Eigen::Index block = static_cast<Eigen::Index>(3 * (active->point - 2));
        tangent = Eigen::MatrixXd::Zero(count, count - 1);
        tangent.topLeftCorner(block, block).setIdentity();
        const Vec3 first = base.gradient.unitOrthogonal();
        tangent.block<3, 1>(block, block) = first;
        tangent.block<3, 1>(block, block + 1) = base.gradient.cross(first);
        const Eigen::Index tail = count - block - 3;
        tangent.bottomRightCorner(tail, tail).setIdentity();
    }
    const auto stateAt = [&](const Eigen::VectorXd& offset) {
        auto state = InitialState(chain);
        for (size_t point = 0; point < freePoints; ++point)
            state.points[point + 2] += scale * offset.segment<3>(3 * point);
        for (size_t segment = 0; segment < freeFrames; ++segment)
            RotateWorld(state.frames[segment + 1], offset.segment<3>(3 * (freePoints + segment)));
        return state;
    };
    const auto energyAt = [&](const Eigen::VectorXd& offset) {
        return Potential(chain, stateAt(offset));
    };
    Json checks = Json::array();
    Json witness = Json::array();
    for (const double step : {1e-4, 5e-5})
    {
        const Eigen::VectorXd zero = Eigen::VectorXd::Zero(count);
        const double energy = energyAt(zero);
        Eigen::MatrixXd hessian(count, count);
        double maximumForce = 0.0;
        double maximumTorque = 0.0;
        for (Eigen::Index row = 0; row < count; ++row)
        {
            const Eigen::VectorXd rowStep = step * Eigen::VectorXd::Unit(count, row);
            const double positive = energyAt(rowStep);
            const double negative = energyAt(-rowStep);
            const double gradient = std::abs(positive - negative) / (2.0 * step);
            if (row < static_cast<Eigen::Index>(3 * freePoints))
                maximumForce = std::max(maximumForce, gradient / scale);
            else
                maximumTorque = std::max(maximumTorque, gradient);
            hessian(row, row) = (positive + negative - 2.0 * energy) / (step * step);
            for (Eigen::Index column = row + 1; column < count; ++column)
            {
                const Eigen::VectorXd columnStep = step * Eigen::VectorXd::Unit(count, column);
                const double mixed = energyAt(rowStep + columnStep) - energyAt(rowStep - columnStep) -
                    energyAt(-rowStep + columnStep) + energyAt(-rowStep - columnStep);
                hessian(row, column) = hessian(column, row) = mixed / (4.0 * step * step);
            }
        }
        if (active)
        {
            const size_t block = 3 * (active->point - 2);
            hessian.block<3, 3>(block, block) -= active->reaction * scale * scale * base.hessian;
            hessian = (tangent.transpose() * hessian * tangent).eval();
        }
        const bool buildWitness = active && witnessConstraints && step == 5e-5;
        Eigen::SelfAdjointEigenSolver<Eigen::MatrixXd> eigen(hessian,
            buildWitness ? Eigen::ComputeEigenvectors : Eigen::EigenvaluesOnly);
        if (eigen.info() != Eigen::Success)
            throw std::runtime_error("Static Hessian eigensolve failed");
        checks.push_back({{"step", step}, {"max_force_component_n", maximumForce},
            {"max_torque_component_nm", maximumTorque},
            {"lambda_min_j", eigen.eigenvalues().minCoeff()},
            {"lambda_max_j", eigen.eigenvalues().maxCoeff()},
            {"negative_modes", (eigen.eigenvalues().array() < 0.0).count()}});
        if (buildWitness && eigen.eigenvalues().minCoeff() < 0.0)
        {
            const Eigen::VectorXd axis = tangent * eigen.eigenvectors().col(0);
            for (const double amplitude : {-0.04, -0.02, 0.02, 0.04})
            {
                auto state = stateAt(amplitude * axis);
                Vec3& sample = state.points[active->point];
                for (unsigned iteration = 0; iteration < 3; ++iteration)
                {
                    const auto geometry = active->constraint.sample(sample);
                    sample -= (geometry.distance - CapsuleClearance) * geometry.gradient;
                }
                double minimumGap = std::numeric_limits<double>::infinity();
                for (size_t point = 2; point < state.points.size(); ++point)
                    for (const auto& constraint : *witnessConstraints)
                    {
                        const auto geometry = constraint.sample(state.points[point]);
                        if (!geometry.valid)
                            throw std::runtime_error("Invalid capsule geometry in perturbation witness");
                        minimumGap = std::min(minimumGap, geometry.distance - CapsuleClearance);
                    }
                const double physicalDelta = Potential(chain, state) - energy +
                    active->reaction * base.gradient.dot(sample - chain.authored[active->point]);
                witness.push_back({{"amplitude", amplitude},
                    {"max_displacement_m", Deviation(chain.authored, state.points)},
                    {"minimum_gap_m", minimumGap}, {"physical_energy_delta_j", physicalDelta}});
            }
        }
    }
    if (!includeForward)
        return {{"energy_checks", checks}, {"feasible_direction_samples", witness}};
    Json forward = Json::array();
    for (const unsigned sweeps : {Sweeps, 4 * Sweeps, 16 * Sweeps})
    {
        auto state = InitialState(chain);
        const bool finite = Step(chain, state, std::nullopt, sweeps);
        forward.push_back({{"sweeps", sweeps}, {"finite", finite},
            {"deviation_m", Deviation(chain.authored, state.points)}});
    }
    auto reference = InitialState(chain);
    const bool accepted = StepImplicitReference(chain, reference, std::nullopt);
    return {{"energy_checks", checks}, {"first_forward_step", forward},
        {"implicit_reference_first_step", {{"accepted", accepted},
            {"deviation_m", Deviation(chain.authored, reference.points)}}}};
}

Json Run(const Chain& chain, bool blocked, const std::filesystem::path& tracePath, bool implicitReference)
{
    const double threshold = std::max(.0001, .005 * chain.length);
    const Vec3 tip = chain.authored.back();
    DynamicState state = InitialState(chain);
    bool finite = true;
    double initialPeak = 0.0;
    double strokePeak = 0.0;
    double holdPeakPenetration = 0.0;
    double holdPeakSpeed = 0.0;
    double holdMinimumDeviation = std::numeric_limits<double>::infinity();
    double endPeak = 0.0;
    double endSpeed = 0.0;
    unsigned completedSteps = 0;
    unsigned roundoffTerminations = 0;
    std::string failure;
    const Vec3 holdCenter = tip + .2 * SphereRadius * Vec3::UnitX();
    const double authoredObstruction = blocked ? Penetration(chain.authored, holdCenter) : 0.0;
    std::ofstream trace(tracePath);
    if (!trace)
        throw std::runtime_error("Cannot write trajectory");
    trace << std::setprecision(12) << "step,time_s,point,x_m,y_m,z_m,sphere_x_m,sphere_y_m,sphere_z_m\n";
    for (unsigned step = 1; step <= 4500; ++step)
    {
        const double time = step * Dt;
        std::optional<Vec3> center;
        if (blocked)
        {
            const double amount = Ramp((time - .5) / .4) - Ramp((time - 1.8) / .4);
            center = tip + (2.6 - 2.4 * amount) * SphereRadius * Vec3::UnitX();
        }
        else if (step == 501)
            state.velocity.back().z() += KickSpeed;
        const bool accepted = implicitReference ?
            StepImplicitReference(chain, state, center, &failure, &roundoffTerminations) :
            Step(chain, state, center);
        if (!accepted)
        {
            finite = false;
            break;
        }
        completedSteps = step;
        const double deviation = Deviation(chain.authored, state.points);
        double speed = 0.0;
        for (const auto& velocity : state.velocity)
            speed = std::max(speed, velocity.norm());
        if (step <= 500)
            initialPeak = std::max(initialPeak, deviation);
        else
            strokePeak = std::max(strokePeak, deviation);
        if (blocked && time >= 1.55 && time <= 1.8)
        {
            holdPeakPenetration = std::max(holdPeakPenetration, Penetration(state.points, *center));
            holdPeakSpeed = std::max(holdPeakSpeed, speed);
            holdMinimumDeviation = std::min(holdMinimumDeviation, deviation);
        }
        if (time >= 4.25)
        {
            endPeak = std::max(endPeak, deviation);
            endSpeed = std::max(endSpeed, speed);
        }
        if (step % 16 == 0)
            for (size_t point = 0; point < state.points.size(); ++point)
            {
                const Vec3& position = state.points[point];
                trace << step << ',' << time << ',' << point << ',' << position.x() << ','
                    << position.y() << ',' << position.z() << ',';
                if (center)
                    trace << center->x() << ',' << center->y() << ',' << center->z();
                else
                    trace << ",,";
                trace << '\n';
            }
    }
    const bool heldClear = !blocked || (authoredObstruction > .003 &&
        holdPeakPenetration <= .00005 && holdMinimumDeviation >= .75 * authoredObstruction &&
        holdPeakSpeed <= StopSpeed);
    return {{"finite", finite}, {"completed_steps", completedSteps}, {"failure", failure},
        {"roundoff_terminations", roundoffTerminations},
        {"threshold_m", threshold}, {"initial_peak_m", initialPeak},
        {"stroke_peak_m", strokePeak}, {"authored_obstruction_m", authoredObstruction},
        {"hold_penetration_m", blocked && completedSteps >= 1550 ? Json(holdPeakPenetration) : Json(nullptr)},
        {"hold_minimum_deviation_m",
            blocked && std::isfinite(holdMinimumDeviation) ? Json(holdMinimumDeviation) : Json(nullptr)},
        {"hold_speed_m_s", blocked && completedSteps >= 1550 ? Json(holdPeakSpeed) : Json(nullptr)},
        {"end_peak_m", completedSteps >= 4250 ? Json(endPeak) : Json(nullptr)},
        {"end_speed_m_s", completedSteps >= 4250 ? Json(endSpeed) : Json(nullptr)},
        {"initial_ok", finite && initialPeak <= threshold},
        {"response_ok", finite && strokePeak >= .0005},
        {"held_clear_ok", finite && heldClear},
        {"returned_ok", finite && endPeak <= threshold && endSpeed <= StopSpeed}};
}

std::vector<Vec3> MakeCurve(bool bang)
{
    std::vector<Vec3> points;
    for (unsigned point = 0; point < 8; ++point)
    {
        const double fraction = static_cast<double>(point) / 7.0;
        if (bang)
            points.emplace_back(.035 * fraction, -.095 * fraction,
                .019 * std::sin(Pi * fraction));
        else
            points.emplace_back(.013 * std::sin(.5 * Pi * fraction), -.049 * fraction,
                .004 * std::sin(Pi * fraction));
    }
    return points;
}

bool CertifiedStable(const Json& diagnosis)
{
    const auto& checks = diagnosis.at("energy_checks");
    return std::all_of(checks.begin(), checks.end(), [](const Json& check) {
        const double minimum = check.at("lambda_min_j").get<double>();
        const double maximum = check.at("lambda_max_j").get<double>();
        return maximum > 0.0 && minimum > 1e-8 * maximum &&
            check.at("max_force_component_n").get<double>() <= 1e-9 &&
            check.at("max_torque_component_nm").get<double>() <= 1e-9;
    });
}

struct StabilitySearch
{
    std::optional<Chain> selected;
    Json evidence;
};

StabilitySearch FindStableInitialization(const std::vector<Vec3>& points)
{
    constexpr std::array<double, 8> candidates{1.0, 1.25, 1.5, 2.0, 2.5, 3.0, 3.5, StabilityBendCap};
    StabilitySearch result{std::nullopt, {{"max_allowed_bend_scale", StabilityBendCap},
        {"relative_hessian_floor", 1e-8}, {"attempts", Json::array()}}};
    for (const double multiplier : candidates)
    {
        Chain trial = Prepare(points, multiplier);
        const Json diagnostic = DiagnoseStatic(trial, false);
        const bool withinBudget = trial.maximumBendScale <= StabilityBendCap;
        const bool stable = CertifiedStable(diagnostic);
        result.evidence["attempts"].push_back({{"nominal_bend_scale", multiplier},
            {"max_actual_bend_scale", trial.maximumBendScale}, {"within_budget", withinBudget},
            {"stable", stable}, {"energy_checks", diagnostic.at("energy_checks")}});
        if (withinBudget && stable)
        {
            result.evidence["selected_nominal_bend_scale"] = multiplier;
            result.selected = std::move(trial);
            break;
        }
        if (!withinBudget)
            break;
    }
    return result;
}

int RunGroomStability(const std::filesystem::path& output, const std::filesystem::path& path)
{
    if (std::filesystem::exists(output) || !std::filesystem::create_directories(output))
        throw std::runtime_error("Output must be a new directory");
    auto input = VL::Hair::LoadTfx(path);
    if (input.IsFailure())
        throw std::runtime_error("Cannot load groom input");
    const auto& groom = input.Value();
    const auto strand = [&](size_t id) {
        std::vector<Vec3> points;
        for (size_t point = 0; point < groom.pointsPerStrand; ++point)
        {
            const auto& value = groom.positions[id * groom.pointsPerStrand + point];
            points.emplace_back(.01 * value[0], .01 * value[1], .01 * value[2]);
        }
        return points;
    };
    std::vector<std::pair<double, size_t>> ranking;
    ranking.reserve(groom.guideCount);
    for (size_t id = 0; id < groom.guideCount; ++id)
    {
        const auto points = strand(id);
        double length = 0.0;
        for (size_t index = 1; index < points.size(); ++index)
            length += (points[index] - points[index - 1]).norm();
        ranking.emplace_back(length, id);
    }
    std::sort(ranking.begin(), ranking.end());
    Json summary{{"mode", "static gravity only; no body contacts"},
        {"input", path.generic_string()}, {"guide_count", groom.guideCount},
        {"points_per_strand", groom.pointsPerStrand}, {"fixtures", Json::array()}};
    bool pass = true;
    for (const double fraction : {0.0, .05, .5})
    {
        const auto order = static_cast<size_t>(std::llround(fraction * (ranking.size() - 1)));
        const auto [length, id] = ranking.at(order);
        Json fixture{{"length_quantile", fraction}, {"source_guide_id", id}, {"authored_length_m", length}};
        try
        {
            auto search = FindStableInitialization(strand(id));
            fixture["certified"] = search.selected.has_value();
            fixture["stability_search"] = std::move(search.evidence);
        }
        catch (const std::invalid_argument& error)
        {
            fixture["certified"] = false;
            fixture["error"] = error.what();
        }
        catch (const std::runtime_error& error)
        {
            fixture["certified"] = false;
            fixture["error"] = error.what();
        }
        pass = pass && fixture.at("certified").get<bool>();
        summary["fixtures"].push_back(std::move(fixture));
    }
    summary["pass"] = pass;
    std::ofstream(output / "summary.json") << std::setw(2) << summary << '\n';
    return pass ? 0 : 1;
}

struct NodalContact
{
    size_t point;
    std::string identity;
    Vec3 normal;
    double gap;
};

Json VectorJson(const Vec3& value)
{
    return {value.x(), value.y(), value.z()};
}

Eigen::VectorXd FitMomentReactions(const RestState& target, const std::vector<NodalContact>& contacts)
{
    const size_t rows = 3 * (target.positions.size() - 1);
    Eigen::VectorXd moment = Eigen::VectorXd::Zero(rows);
    Eigen::MatrixXd basis = Eigen::MatrixXd::Zero(rows, contacts.size());
    double weight = 0.0;
    for (size_t point = 2; point < target.positions.size(); ++point)
        weight += target.masses[point] * Gravity.norm();
    for (size_t cut = 0; cut + 1 < target.positions.size(); ++cut)
    {
        for (size_t point = std::max<size_t>(2, cut + 1); point < target.positions.size(); ++point)
            moment.segment<3>(3 * cut) += (target.positions[point] - target.positions[cut]).cross(
                target.masses[point] * Gravity) / (weight * target.totalLength);
        for (size_t index = 0; index < contacts.size(); ++index)
            if (contacts[index].point > cut)
                basis.col(index).segment<3>(3 * cut) =
                    (target.positions[contacts[index].point] - target.positions[cut]).cross(
                        contacts[index].normal) / target.totalLength;
    }
    Eigen::VectorXd shares = Eigen::VectorXd::Zero(contacts.size());
    double remaining = 2.0;
    for (unsigned sweep = 0; sweep < 128; ++sweep)
        for (Eigen::Index index = 0; index < shares.size(); ++index)
        {
            const auto column = basis.col(index);
            const double norm = column.squaredNorm();
            if (norm <= 1e-20)
                continue;
            const double delta = std::clamp(-column.dot(moment) / norm, -shares[index], remaining);
            shares[index] += delta;
            remaining = std::max(0.0, remaining - delta);
            moment += delta * column;
        }
    return weight * shares;
}

Json EquilibriumResidual(const Chain& chain)
{
    std::vector<Vec3> forces(chain.authored.size(), Vec3::Zero());
    std::vector<Vec3> torques(chain.balancedFrames.size(), Vec3::Zero());
    AccumulateForces(chain, InitialState(chain), std::nullopt, forces, torques);
    double force = 0.0;
    double torque = 0.0;
    for (size_t point = 2; point < forces.size(); ++point)
        force = std::max(force, forces[point].norm());
    for (size_t segment = 1; segment < torques.size(); ++segment)
        torque = std::max(torque, torques[segment].norm());
    return {{"max_force_residual_n", force}, {"max_torque_residual_nm", torque},
        {"residual_pass", force <= 1e-9 && torque <= 1e-9},
        {"max_actual_bend_scale", chain.maximumBendScale},
        {"within_bend_cap", chain.maximumBendScale <= StabilityBendCap}};
}

double AngleDegrees(const Vec3& first, const Vec3& second)
{
    return std::atan2(first.cross(second).norm(), first.dot(second)) * 180.0 / Pi;
}

double RotationDegrees(const Quat& rotation)
{
    return 2.0 * std::atan2(rotation.vec().norm(), std::abs(rotation.w())) * 180.0 / Pi;
}

double CenterlineTurn(const std::vector<Vec3>& points, size_t point)
{
    return AngleDegrees(points[point] - points[point - 1], points[point + 1] - points[point]);
}

Json CreaseProfile(const Chain& chain, const DynamicState& state, const std::vector<Vec3>& original)
{
    Json profile{{"segments", Json::array()}, {"joints", Json::array()}};
    for (size_t segment = 0; segment < chain.lengths.size(); ++segment)
    {
        const Vec3 chord = state.points[segment] - state.points[segment + 1];
        const double restLength = chain.lengths[segment];
        const Vec3 director = state.frames[segment] * Vec3::UnitZ();
        const Vec3 load = (chain.shearStiffness[segment] / restLength) * (chord / restLength - director);
        profile["segments"].push_back({{"segment", segment}, {"length_m", chord.norm()},
            {"rest_length_m", restLength}, {"axial_force_n", load.dot(chord.normalized())},
            {"director_to_chord_deg", AngleDegrees(director, chord)}});
    }
    for (size_t point = 1; point + 1 < state.points.size(); ++point)
    {
        const size_t joint = point - 1;
        const Quat initial = chain.balancedFrames[joint].conjugate() * chain.balancedFrames[point];
        const Quat current = state.frames[joint].conjugate() * state.frames[point];
        profile["joints"].push_back({{"point", point},
            {"authored_turn_deg", CenterlineTurn(original, point)},
            {"turn_deg", CenterlineTurn(state.points, point)},
            {"initial_frame_rotation_deg", RotationDegrees(initial)},
            {"rest_frame_rotation_deg", RotationDegrees(chain.restBend[joint])},
            {"initial_to_rest_deg", RotationDegrees(initial.conjugate() * chain.restBend[joint])},
            {"current_frame_rotation_deg", RotationDegrees(current)}});
    }
    return profile;
}

Json RunSupportedSettle(Chain chain, const std::vector<Vec3>& original,
    const std::vector<ContactConstraint>& constraints, const std::string& shoulder, double dt,
    double shapeGravityFraction = 0.0, const Vec3& withdrawal = Vec3::Zero(), bool diagnoseCrease = false,
    std::optional<double> friction = std::nullopt, bool iterateFriction = false)
{
    constexpr double holdDuration = 4.0;
    constexpr double withdrawalDuration = .5;
    constexpr double tailWindow = .3;
    constexpr double clearanceTolerance = .00005;
    const bool release = withdrawal.squaredNorm() > 0.0;
    const double duration = release ? 8.0 : holdDuration;
    const auto steps = static_cast<unsigned>(std::llround(duration / dt));
    const auto releaseStep = static_cast<unsigned>(std::llround(holdDuration / dt));
    const auto supportedStart = releaseStep - static_cast<unsigned>(std::llround(tailWindow / dt));
    const auto samplePeriod = static_cast<unsigned>(std::llround(.02 / dt));
    const auto tailStart = steps - static_cast<unsigned>(std::llround(tailWindow / dt));
    for (size_t point = 2; point < chain.nodalLoads.size(); ++point)
        chain.nodalLoads[point] = Gravity / chain.inverseMass[point];
    auto state = InitialState(chain);
    Json initialCrease;
    std::vector<double> authoredTurns(original.size());
    if (diagnoseCrease)
    {
        initialCrease = CreaseProfile(chain, state, original);
        for (size_t point = 2; point + 1 < original.size(); ++point)
            authoredTurns[point] = CenterlineTurn(original, point);
    }
    const WeakShape weakShape{original, shapeGravityFraction};
    Vec3 shift = Vec3::Zero();
    auto movingConstraints = constraints;
    if (release)
        for (auto& constraint : movingConstraints)
            if (constraint.identity == shoulder)
                constraint.sample = [sample = constraint.sample, &shift](const Vec3& point) {
                    return sample(point - shift);
                };
    Json trace = Json::array();
    const auto centerline = [](const std::vector<Vec3>& points) {
        Json positions = Json::array();
        for (const auto& point : points)
            positions.push_back(VectorJson(point));
        return positions;
    };
    double minGap = std::numeric_limits<double>::infinity();
    double tailPeakSpeed = 0.0;
    double tailDrift = 0.0;
    double finalRms = 0.0;
    double lastShoulderForce = 0.0;
    double peakShapeToGravity = 0.0;
    double supportedPeakSpeed = 0.0;
    double minimumTailShoulderGap = std::numeric_limits<double>::infinity();
    double peakReleaseMotion = 0.0;
    double lastContactAfterRelease = 0.0;
    double peakAddedTurn = 0.0;
    double lastAddedTurn = 0.0;
    double peakImpulseRatio = 0.0;
    double relativeDissipation = 0.0;
    unsigned frictionApplications = 0;
    std::vector<double> shoulderSlip(original.size(), 0.0);
    std::vector<Vec3> precedingPoints;
    FrictionIterationEvidence frictionIterations;
    double supportedDrift = 0.0;
    std::vector<Vec3> supportedReference;
    unsigned framesWithNewCreases = 0;
    unsigned lastNewCreases = 0;
    Json supportedShape;
    unsigned tailContactSteps = 0;
    unsigned supportedSteps = 0;
    unsigned completed = 0;
    unsigned roundoff = 0;
    std::vector<Vec3> tailReference;
    std::vector<Vec3> releaseReference;
    std::string failure;
    for (unsigned step = 0; step <= steps; ++step)
    {
        const double time = step * dt;
        const Vec3 oldShift = shift;
        if (release)
            shift = Ramp((time - holdDuration) / withdrawalDuration) * withdrawal;
        if (friction && step)
            precedingPoints = state.points;
        if (step)
        {
            const bool accepted = iterateFriction && friction.value_or(0.0) > 0.0 ?
                StepWithIteratedFriction(chain, state, movingConstraints, shoulder, shift - oldShift, dt,
                    *friction, failure, roundoff, frictionIterations) :
                StepImplicitReference(chain, state, std::nullopt, &failure, &roundoff, &movingConstraints,
                    dt, shapeGravityFraction > 0.0 ? &weakShape : nullptr);
            if (!accepted)
                break;
        }
        completed = step;
        double currentGap = std::numeric_limits<double>::infinity();
        double speed = 0.0;
        double shoulderForce = 0.0;
        double shoulderGap = std::numeric_limits<double>::infinity();
        double squared = 0.0;
        for (size_t point = 2; point < state.points.size(); ++point)
        {
            const Vec3 displacement = state.points[point] - original[point];
            squared += displacement.squaredNorm();
            if (shapeGravityFraction > 0.0)
                peakShapeToGravity = std::max(peakShapeToGravity,
                    EvaluateWeakShape(displacement, chain.length, shapeGravityFraction, false).gradient.norm());
            for (const auto& capsule : movingConstraints)
            {
                const auto geometry = capsule.sample(state.points[point]);
                if (!geometry.valid)
                    throw std::runtime_error("Invalid sampled geometry during supported settle");
                const double gap = geometry.distance - CapsuleClearance;
                currentGap = std::min(currentGap, gap);
                const double normalForce = ReferenceContactStiffness * std::max(0.0, -gap);
                const bool isShoulder = capsule.identity == shoulder;
                if (friction && step && normalForce > 0.0)
                {
                    const Vec3 surfaceDelta = isShoulder ? (shift - oldShift).eval() : Vec3::Zero().eval();
                    const Vec3 normal = geometry.gradient.normalized();
                    if (isShoulder && step <= releaseStep)
                    {
                        const Vec3 motion = state.points[point] - precedingPoints[point] - surfaceDelta;
                        shoulderSlip[point] += (motion - motion.dot(normal) * normal).norm();
                    }
                    const Vec3 relativeVelocity = state.velocity[point] - surfaceDelta / dt;
                    const Vec3 tangent = relativeVelocity - relativeVelocity.dot(normal) * normal;
                    const double slipSpeed = tangent.norm();
                    const double normalImpulse = dt * normalForce;
                    const double impulse = std::min(*friction * normalImpulse,
                        slipSpeed / chain.inverseMass[point]);
                    if (!iterateFriction && impulse > 0.0)
                    {
                        const double speedChange = impulse * chain.inverseMass[point];
                        state.velocity[point] -= (speedChange / slipSpeed) * tangent;
                        peakImpulseRatio = std::max(peakImpulseRatio, impulse / normalImpulse);
                        relativeDissipation += impulse * (slipSpeed - .5 * speedChange);
                        ++frictionApplications;
                    }
                }
                if (isShoulder)
                {
                    shoulderGap = std::min(shoulderGap, gap);
                    shoulderForce += normalForce;
                }
            }
            speed = std::max(speed, state.velocity[point].norm());
        }
        finalRms = std::sqrt(squared / (state.points.size() - 2));
        lastShoulderForce = shoulderForce;
        minGap = std::min(minGap, currentGap);
        if (diagnoseCrease)
        {
            lastAddedTurn = 0.0;
            lastNewCreases = 0;
            for (size_t point = 2; point + 1 < original.size(); ++point)
            {
                const double turn = CenterlineTurn(state.points, point);
                const double added = turn - authoredTurns[point];
                lastAddedTurn = std::max(lastAddedTurn, added);
                lastNewCreases += turn >= 30.0 && added >= 20.0;
            }
            peakAddedTurn = std::max(peakAddedTurn, lastAddedTurn);
            framesWithNewCreases += lastNewCreases > 0;
            if (step == releaseStep)
                supportedShape = {{"rms_authored_error_m", finalRms}, {"new_crease_count", lastNewCreases},
                    {"max_added_turn_deg", lastAddedTurn}};
        }
        if (release && step >= supportedStart && step <= releaseStep)
        {
            supportedPeakSpeed = std::max(supportedPeakSpeed, speed);
            supportedSteps += shoulderForce > 0.0;
            if (supportedReference.empty())
                supportedReference = state.points;
            supportedDrift = std::max(supportedDrift, Deviation(supportedReference, state.points));
        }
        if (release && step == releaseStep)
            releaseReference = state.points;
        if (release && step > releaseStep)
        {
            peakReleaseMotion = std::max(peakReleaseMotion, Deviation(releaseReference, state.points));
            if (shoulderForce > 0.0)
                lastContactAfterRelease = time - holdDuration;
        }
        if (step >= tailStart)
        {
            if (tailReference.empty())
                tailReference = state.points;
            tailDrift = std::max(tailDrift, Deviation(tailReference, state.points));
            tailPeakSpeed = std::max(tailPeakSpeed, speed);
            tailContactSteps += shoulderForce > 0.0;
            minimumTailShoulderGap = std::min(minimumTailShoulderGap, shoulderGap);
        }
        if (step % samplePeriod == 0 || step == steps)
            trace.push_back({{"time_s", time}, {"max_speed_m_s", speed},
                {"max_authored_error_m", Deviation(original, state.points)},
                {"rms_authored_error_m", finalRms}, {"shoulder_force_n", shoulderForce},
                {"minimum_gap_m", currentGap}, {"shoulder_gap_m", shoulderGap},
                {"shoulder_translation_m", VectorJson(shift)}, {"centerline_m", centerline(state.points)}});
    }
    const bool settled = completed == steps && tailPeakSpeed <= StopSpeed && tailDrift <= StopSpeed * tailWindow;
    const bool supported = completed == steps && tailContactSteps == steps - tailStart + 1;
    Json report{{"dt_s", dt}, {"planned_steps", steps}, {"completed_steps", completed},
        {"failure", failure}, {"roundoff_terminations", roundoff},
        {"max_actual_bend_scale", chain.maximumBendScale}, {"authored_length_m", chain.length},
        {"shape_gravity_fraction", shapeGravityFraction}, {"peak_shape_to_gravity", peakShapeToGravity},
        {"shape_slack_m", ShapeSlackFraction * chain.length}, {"shape_ramp_width_m", ShapeRampFraction * chain.length},
        {"contact_stiffness_n_m", ReferenceContactStiffness}, {"clearance_m", CapsuleClearance},
        {"scaled_gradient_tolerance_j", CapsuleGradientTolerance},
        {"minimum_gap_m", minGap}, {"clearance_ok", minGap >= -clearanceTolerance},
        {"tail_window_s", tailWindow}, {"tail_peak_speed_m_s", completed >= tailStart ? Json(tailPeakSpeed) : Json(nullptr)},
        {"tail_drift_m", completed >= tailStart ? Json(tailDrift) : Json(nullptr)},
        {"settled", settled}, {"shoulder_supported", supported},
        {"last_shoulder_force_n", lastShoulderForce},
        {"last_max_authored_error_m", Deviation(original, state.points)}, {"last_rms_authored_error_m", finalRms},
        {"authored_centerline_m", centerline(original)}, {"last_centerline_m", centerline(state.points)},
        {"trace", std::move(trace)}};
    if (release)
        report["release"] = {{"start_s", holdDuration}, {"withdrawal_duration_s", withdrawalDuration},
            {"withdrawal_m", VectorJson(withdrawal)},
            {"supported_window_peak_speed_m_s", completed >= releaseStep ? Json(supportedPeakSpeed) : Json(nullptr)},
            {"supported_window_drift_m", completed >= releaseStep ? Json(supportedDrift) : Json(nullptr)},
            {"settled_on_shoulder_before_release", completed >= releaseStep &&
                supportedSteps == releaseStep - supportedStart + 1 && supportedPeakSpeed <= StopSpeed},
            {"last_contact_after_release_s", lastContactAfterRelease},
            {"displaced_without_reset_m", peakReleaseMotion},
            {"tail_shoulder_gap_m", completed >= tailStart ? Json(minimumTailShoulderGap) : Json(nullptr)},
            {"detached", completed == steps && tailContactSteps == 0 && minimumTailShoulderGap >= .002}};
    if (diagnoseCrease)
        report["crease"] = {{"initial", std::move(initialCrease)}, {"last", CreaseProfile(chain, state, original)},
            {"supported_shape", std::move(supportedShape)}, {"last_new_crease_count", lastNewCreases},
            {"last_max_added_turn_deg", lastAddedTurn}, {"peak_added_turn_deg", peakAddedTurn},
            {"steps_with_new_creases", framesWithNewCreases}};
    if (friction)
        report["friction"] = {{"coefficient", *friction}, {"impulse_applications", frictionApplications},
            {"peak_tangential_to_normal_impulse", peakImpulseRatio},
            {"relative_dissipation_j", relativeDissipation},
            {"shoulder_hold_peak_node_slip_m", *std::max_element(shoulderSlip.begin(), shoulderSlip.end())}};
    if (iterateFriction)
        report["friction"]["iterated"] = {{"regularization_speed_m_s", RegularizedSlipSpeed},
            {"max_outer_iterations", frictionIterations.maxOuterIterations},
            {"max_force_mismatch_n", frictionIterations.maxForceMismatch},
            {"max_separated_force_n", frictionIterations.maxSeparatedForce},
            {"relative_dissipation_j", frictionIterations.relativeDissipation}};
    return report;
}

enum class ContactProbeMode { Static, Stability, Settle, WeakShape, Release, Crease, BendBudget, Friction, IteratedFriction };

Json ContactProbe(const std::vector<Vec3>& points, const std::vector<ContactConstraint>& constraints,
    ContactProbeMode mode = ContactProbeMode::Static)
{
    constexpr double clearance = CapsuleClearance;
    constexpr double repairLimit = .0005;
    const auto authored = BuildAuthored(points);
    const double tolerance = 1e-9 * authored.totalLength;
    auto target = MakeAuthoredState(authored);
    StepInput input;
    input.stepSeconds = Dt;
    input.root.position = points.front();
    input.root.orientation = authored.orientations.front();
    input.contactMargin = clearance;
    input.supportEnabled = false;
    const auto repair = RepairInitialContactOverlap(authored, target, input,
        BuildProgressiveSupport(authored), constraints);
    const double moved = Deviation(points, target.positions);
    Json report{{"repair_m", moved}};
    if (repair.status != Status::Success || moved > repairLimit)
    {
        report["status"] = "rejected_contact_repair";
        return report;
    }
    std::vector<NodalContact> contacts;
    NodalContact nearest{0, "", Vec3::Zero(), std::numeric_limits<double>::infinity()};
    for (size_t point = 2; point < points.size(); ++point)
        for (const auto& constraint : constraints)
        {
            const auto original = constraint.sample(points[point]);
            const auto cleaned = constraint.sample(target.positions[point]);
            if (!original.valid || !cleaned.valid || cleaned.distance < clearance - tolerance)
                throw std::runtime_error("Invalid capsule clearance after contact repair");
            const double gap = original.distance - clearance;
            if (gap < nearest.gap)
                nearest = {point, constraint.identity, original.gradient, gap};
            const double cleanedGap = cleaned.distance - clearance;
            if (std::abs(cleanedGap) <= tolerance)
                contacts.push_back({point, constraint.identity, cleaned.gradient, cleanedGap});
        }
    report["nearest_authored"] = {{"point", nearest.point}, {"capsule", nearest.identity},
        {"gap_m", nearest.gap}, {"normal", VectorJson(nearest.normal)}};
    const Chain baseline = Prepare(target.positions);
    report["gravity_only"] = EquilibriumResidual(baseline);
    Chain best = baseline;
    const auto repaired = BuildAuthored(target.positions);
    const auto fitted = FitMomentReactions(repaired, contacts);
    double selectedScale = 0.0;
    if (!contacts.empty())
        for (unsigned step = 1; step <= 32; ++step)
        {
            const double scale = step / 32.0;
            std::vector<Vec3> reactions(points.size(), Vec3::Zero());
            for (size_t index = 0; index < contacts.size(); ++index)
                reactions[contacts[index].point] += (scale * fitted[index]) * contacts[index].normal;
            Chain candidate = Prepare(target.positions, 1.0, reactions);
            if (candidate.maximumBendScale < best.maximumBendScale)
            {
                best = std::move(candidate);
                selectedScale = scale;
            }
        }
    report["contacts"] = Json::array();
    for (size_t index = 0; index < contacts.size(); ++index)
    {
        const auto& contact = contacts[index];
        report["contacts"].push_back({{"point", contact.point}, {"capsule", contact.identity},
            {"gap_m", contact.gap}, {"normal", VectorJson(contact.normal)},
            {"fitted_normal_force_n", fitted[index]},
            {"selected_normal_force_n", selectedScale * fitted[index]}});
    }
    report["contact_fit_scale"] = selectedScale;
    report["contact_fit"] = EquilibriumResidual(best);
    report["status"] = contacts.empty() ? "no_nodal_contact" : "static_comparison";
    if (mode != ContactProbeMode::Static)
    {
        if (contacts.size() != 1 || selectedScale * fitted[0] <= 0.0)
            throw std::runtime_error("Tangent probe requires one strictly active capsule");
        const auto& contact = contacts.front();
        const auto constraint = std::find_if(constraints.begin(), constraints.end(), [&](const auto& item) {
            return item.identity == contact.identity;
        });
        if (constraint == constraints.end())
            throw std::runtime_error("Cannot resolve active capsule");
        const double reaction = selectedScale * fitted[0];
        const ActiveCapsule active{contact.point, *constraint, reaction};
        const auto makeCandidate = [&](double nominal, double magnitude) {
            std::vector<Vec3> reactions(points.size(), Vec3::Zero());
            reactions[contact.point] = magnitude * contact.normal;
            return Prepare(target.positions, nominal, reactions);
        };
        if (mode == ContactProbeMode::Friction || mode == ContactProbeMode::IteratedFriction)
        {
            Chain unloaded = Prepare(points, 1.0, {}, false);
            unloaded.authored = target.positions;
            report["friction_arms"] = Json::array();
            for (const double coefficient : {0.0, .3, .6})
            {
                if (mode == ContactProbeMode::IteratedFriction && coefficient > .3)
                    break;
                for (const double dt : {.004, .002})
                    report["friction_arms"].push_back(RunSupportedSettle(unloaded, points, constraints,
                        contact.identity, dt, 0.0, -.18 * contact.normal, true, coefficient,
                        mode == ContactProbeMode::IteratedFriction));
            }
            return report;
        }
        if (mode == ContactProbeMode::BendBudget)
        {
            const Chain candidate = makeCandidate(StabilityBendCap, reaction);
            if (candidate.maximumBendScale > StabilityBendCap)
                throw std::runtime_error("Bend budget probe requires a candidate in budget");
            report["bend_budget_arms"] = Json::array();
            for (const double limit : {180.0, 20.0, 35.0, 50.0})
            {
                Chain bounded = candidate;
                size_t clipped = 0;
                for (size_t joint = 0; joint < bounded.restBend.size(); ++joint)
                {
                    const Quat initial = bounded.balancedFrames[joint].conjugate() *
                        bounded.balancedFrames[joint + 1];
                    const double change = RotationDegrees(initial.conjugate() * bounded.restBend[joint]);
                    if (change > limit)
                    {
                        bounded.restBend[joint] = initial.slerp(limit / change, bounded.restBend[joint]).normalized();
                        ++clipped;
                    }
                }
                const auto residual = EquilibriumResidual(bounded);
                for (const double dt : {.004, .002})
                {
                    Json arm = RunSupportedSettle(bounded, points, constraints, contact.identity, dt,
                        0.0, -.18 * contact.normal, true);
                    arm["bend_correction_cap_deg"] = limit;
                    arm["clipped_joint_count"] = clipped;
                    arm["initial_fitted_load_residual"] = residual;
                    report["bend_budget_arms"].push_back(std::move(arm));
                }
            }
            return report;
        }
        if (mode == ContactProbeMode::Crease)
        {
            const Chain candidate = makeCandidate(StabilityBendCap, reaction);
            if (candidate.maximumBendScale > StabilityBendCap)
                throw std::runtime_error("Crease diagnostic requires a candidate in budget");
            report["crease_arms"] = Json::array();
            for (const double retained : {1.0, .5, 0.0})
            {
                Chain control = candidate;
                if (retained < 1.0)
                    for (size_t joint = 0; joint < control.restBend.size(); ++joint)
                    {
                        const Quat initial = control.balancedFrames[joint].conjugate() *
                            control.balancedFrames[joint + 1];
                        control.restBend[joint] = initial.slerp(retained, candidate.restBend[joint]).normalized();
                    }
                for (const double dt : {.004, .002})
                {
                    Json arm = RunSupportedSettle(control, points, constraints, contact.identity, dt,
                        0.0, Vec3::Zero(), true);
                    arm["retained_inverse_bend_fraction"] = retained;
                    report["crease_arms"].push_back(std::move(arm));
                }
            }
            return report;
        }
        if (mode == ContactProbeMode::Settle || mode == ContactProbeMode::WeakShape ||
            mode == ContactProbeMode::Release)
        {
            const Chain candidate = makeCandidate(StabilityBendCap, reaction);
            if (candidate.maximumBendScale > StabilityBendCap)
                throw std::runtime_error("Supported settle requires a candidate in budget");
            report["settle_arms"] = Json::array();
            const Vec3 withdrawal = mode == ContactProbeMode::Release ? (-.18 * contact.normal).eval() :
                Vec3::Zero().eval();
            for (const double fraction : {0.0, .05, .10, .20})
            {
                if (fraction > 0.0 && mode == ContactProbeMode::Settle)
                    break;
                if (mode == ContactProbeMode::Release && fraction != 0.0 && fraction != .10)
                    continue;
                for (const double dt : {.004, .002})
                    report["settle_arms"].push_back(RunSupportedSettle(candidate, points, constraints,
                        contact.identity, dt, fraction, withdrawal));
            }
            return report;
        }
        constexpr std::array<double, 8> nominalScales{1.0, 1.25, 1.5, 2.0, 2.5, 3.0, 3.5, StabilityBendCap};
        report["tangent_checks"] = Json::array();
        for (const double nominal : nominalScales)
        {
            const auto candidate = makeCandidate(nominal, reaction);
            if (candidate.maximumBendScale > StabilityBendCap)
                break;
            const Json diagnosis = DiagnoseStatic(candidate, false, &active,
                nominal == StabilityBendCap ? &constraints : nullptr);
            const bool stable = CertifiedStable(diagnosis);
            report["tangent_checks"].push_back({{"nominal_bend_scale", nominal},
                {"actual_bend_scale", candidate.maximumBendScale},
                {"stable", stable}, {"energy_checks", diagnosis.at("energy_checks")}});
            if (nominal == StabilityBendCap)
                report["feasible_direction_samples"] = diagnosis.at("feasible_direction_samples");
            if (stable)
                break;
        }
        report["tangent_certified"] = !report["tangent_checks"].empty() &&
            report["tangent_checks"].back().at("stable").get<bool>();
        double normalForceCap = 0.0;
        for (size_t point = 2; point < repaired.positions.size(); ++point)
            normalForceCap += 2.0 * repaired.masses[point] * Gravity.norm();
        const double forceStep = fitted[0] / 32.0;
        const auto steps = static_cast<unsigned>(std::ceil(normalForceCap / forceStep));
        if (steps > 4096)
            throw std::runtime_error("Reaction grid exceeded offline sampling budget");
        report["reaction_grid_cap_n"] = normalForceCap;
        report["reaction_grid_step_n"] = forceStep;
        report["reaction_grid"] = Json::array();
        size_t certifiedCount = 0;
        for (unsigned step = 1; step <= steps; ++step)
        {
            const double magnitude = std::min(step * forceStep, normalForceCap);
            const ActiveCapsule trialContact{contact.point, *constraint, magnitude};
            Json row{{"load_scale", magnitude / fitted[0]}, {"reaction_n", magnitude},
                {"checks", Json::array()}};
            for (const double nominal : nominalScales)
            {
                const auto candidate = makeCandidate(nominal, magnitude);
                if (candidate.maximumBendScale > StabilityBendCap)
                    break;
                const Json diagnosis = DiagnoseStatic(candidate, false, &trialContact);
                const bool certified = CertifiedStable(diagnosis);
                certifiedCount += certified;
                row["checks"].push_back({{"nominal_bend_scale", nominal},
                    {"certified", certified}, {"energy_checks", diagnosis.at("energy_checks")}});
            }
            report["reaction_grid"].push_back(std::move(row));
        }
        report["reaction_grid_certified_count"] = certifiedCount;
        report["release_test"] = certifiedCount == 0 && !report.at("tangent_certified").get<bool>() ?
            "not_run_no_stable_supported_start_in_grid" : "not_run_static_probe_only";
    }
    return report;
}

int RunGroomContact(const std::filesystem::path& output, const std::filesystem::path& resources,
    ContactProbeMode mode = ContactProbeMode::Static)
{
    auto input = VL::Hair::LoadTfx(resources / "Maps/SC_tressfx_female/Source/female_guides.tfx");
    if (input.IsFailure())
        throw std::runtime_error("Cannot load Female groom");
    const auto& groom = input.Value();
    std::ifstream sceneInput(resources / "Maps/SC_tressfx_rod_validation/SC_tressfx_rod_static.json");
    const Json scene = Json::parse(sceneInput);
    std::vector<ContactConstraint> constraints;
    const auto vectorMeters = [](const Json& value) -> Vec3 {
        return .01 * Vec3(value.at(0).get<double>(), value.at(1).get<double>(), value.at(2).get<double>());
    };
    for (const auto& object : scene.at("objects"))
        if (object.value("name", "") == "Female_rod_validation")
        {
            if (object.at("position") != Json::array({0, 0, 0}) ||
                object.at("rotation") != Json::array({0, 0, 0}) ||
                object.at("scale") != Json::array({1, 1, 1}))
                throw std::runtime_error("Contact fixture requires identity bind-body TRS");
            for (const auto& value : object.at("tressfx").at("hairCollision").at("capsules"))
            {
                CollisionCapsule capsule;
                capsule.a = vectorMeters(value.at("a"));
                capsule.b = vectorMeters(value.at("b"));
                capsule.radius = .01 * value.at("radius").get<double>();
                constraints.push_back(MakeCapsuleContact("capsule-" + std::to_string(constraints.size()) +
                    "-" + value.value("bone", ""), capsule));
            }
        }
    if (constraints.size() != 4)
        throw std::runtime_error("Expected the four tracked bind-pose capsules");
    const bool release = mode == ContactProbeMode::Release;
    const bool settle = release || mode == ContactProbeMode::Settle || mode == ContactProbeMode::WeakShape;
    Json summary{{"mode", mode == ContactProbeMode::IteratedFriction ? "authored rest with iterated regularized Coulomb" :
            mode == ContactProbeMode::Friction ? "authored rest with split Coulomb impulse" :
            mode == ContactProbeMode::BendBudget ? "local inverse bend cap with shoulder withdrawal" :
            mode == ContactProbeMode::Crease ? "crease ablation: inverse rest bend only" :
            release ? "shoulder withdrawal, no strand state reset" :
            mode == ContactProbeMode::WeakShape ? "supported settle with force-capped weak shape" :
            settle ? "supported free settle, no shape target" :
            mode == ContactProbeMode::Stability ? "single active capsule constrained second variation" :
            "static nodal capsule equilibrium; no stability certificate"},
        {"max_allowed_bend_scale", StabilityBendCap}, {"fixtures", Json::array()}};
    bool pass = true;
    for (const size_t id : {584, 33486, 3034, 24725, 20962})
    {
        if (id >= groom.guideCount || groom.pointsPerStrand < 3)
            throw std::runtime_error("Contact guide fixture missing");
        std::vector<Vec3> points;
        for (size_t point = 0; point < groom.pointsPerStrand; ++point)
        {
            const auto& value = groom.positions[id * groom.pointsPerStrand + point];
            points.emplace_back(.01 * value[0], .01 * value[1], .01 * value[2]);
        }
        Json result = ContactProbe(points, constraints, id == 24725 ? mode : ContactProbeMode::Static);
        result["source_guide_id"] = id;
        const bool expectContact = id == 24725 || id == 20962;
        pass = pass && result.contains("contact_fit") &&
            result.at("contacts").empty() != expectContact &&
            result.at("contact_fit").at("residual_pass").get<bool>() &&
            result.at("gravity_only").at("residual_pass").get<bool>();
        if (settle && id == 24725)
        {
            const auto& arms = result.at("settle_arms");
            summary["settle_pass"] = std::all_of(arms.begin(), arms.end(), [release](const Json& arm) {
                if (!arm.at("settled").get<bool>() || !arm.at("clearance_ok").get<bool>())
                    return false;
                if (!release)
                    return arm.at("shoulder_supported").get<bool>();
                const auto& probe = arm.at("release");
                return probe.at("settled_on_shoulder_before_release").get<bool>() &&
                    probe.at("detached").get<bool>() && probe.at("displaced_without_reset_m").get<double>() >= .001;
            });
        }
        if (mode == ContactProbeMode::Crease && id == 24725)
        {
            const auto& arms = result.at("crease_arms");
            pass = pass && std::all_of(arms.begin(), arms.end(), [](const Json& arm) {
                return arm.at("completed_steps") == arm.at("planned_steps") && arm.at("clearance_ok").get<bool>();
            });
        }
        if (mode == ContactProbeMode::BendBudget && id == 24725)
        {
            result["qualified_bend_caps_deg"] = Json::array();
            auto& arms = result.at("bend_budget_arms");
            for (size_t index = 0; index < arms.size(); index += 2)
            {
                bool qualified = true;
                for (size_t trial = index; trial < index + 2; ++trial)
                {
                    auto& arm = arms[trial];
                    const auto& releaseProbe = arm.at("release");
                    const bool accepted = arm.at("settled").get<bool>() && arm.at("clearance_ok").get<bool>() &&
                        releaseProbe.at("settled_on_shoulder_before_release").get<bool>() &&
                        releaseProbe.at("detached").get<bool>() &&
                        releaseProbe.at("displaced_without_reset_m").get<double>() >= .001 &&
                        arm.at("crease").at("steps_with_new_creases") == 0;
                    arm["qualification_pass"] = accepted;
                    qualified = qualified && accepted;
                }
                if (qualified)
                    result["qualified_bend_caps_deg"].push_back(arms[index].at("bend_correction_cap_deg"));
            }
            pass = pass && !result.at("qualified_bend_caps_deg").empty();
        }
        if (mode == ContactProbeMode::Friction && id == 24725)
        {
            const auto& arms = result.at("friction_arms");
            pass = pass && std::all_of(arms.begin(), arms.end(), [](const Json& arm) {
                const auto& friction = arm.at("friction");
                const double coefficient = friction.at("coefficient").get<double>();
                const unsigned applications = friction.at("impulse_applications").get<unsigned>();
                return arm.at("completed_steps") == arm.at("planned_steps") && arm.at("clearance_ok").get<bool>() &&
                    friction.at("peak_tangential_to_normal_impulse").get<double>() <= coefficient + 1e-12 &&
                    friction.at("relative_dissipation_j").get<double>() >= 0.0 &&
                    ((coefficient == 0.0) == (applications == 0));
            });
        }
        if (mode == ContactProbeMode::IteratedFriction && id == 24725)
        {
            const auto& arms = result.at("friction_arms");
            pass = pass && std::all_of(arms.begin(), arms.end(), [](const Json& arm) {
                const auto& friction = arm.at("friction");
                const auto& iterated = friction.at("iterated");
                return arm.at("completed_steps") == arm.at("planned_steps") && arm.at("clearance_ok").get<bool>() &&
                    iterated.at("relative_dissipation_j").get<double>() >= 0.0 &&
                    iterated.at("max_force_mismatch_n").get<double>() <= FrictionForceTolerance &&
                    iterated.at("max_separated_force_n").get<double>() <= 1e-11 &&
                    ((friction.at("coefficient").get<double>() == 0.0) ==
                        (iterated.at("max_outer_iterations").get<unsigned>() == 0));
            });
        }
        summary["fixtures"].push_back(std::move(result));
    }
    const auto synthetic = MakeCurve(true);
    std::vector<ContactConstraint> syntheticConstraints;
    for (const size_t point : {4, 7})
    {
        const Vec3 normal = Vec3(0.0, .8, point == 4 ? .6 : -.6);
        CollisionCapsule capsule;
        capsule.a = capsule.b = synthetic[point] - .00117 * normal;
        capsule.radius = .0007;
        syntheticConstraints.push_back(MakeCapsuleContact("synthetic-" + std::to_string(point), capsule));
    }
    auto control = ContactProbe(synthetic, syntheticConstraints);
    control["name"] = "synthetic_two_contacts";
    pass = pass && control.contains("contact_fit") && control.at("contacts").size() == 2 &&
        control.at("contact_fit").at("residual_pass").get<bool>() &&
        std::all_of(control.at("contacts").begin(), control.at("contacts").end(), [](const Json& contact) {
            return contact.at("fitted_normal_force_n").get<double>() > 0.0;
        });
    summary["fixtures"].push_back(std::move(control));
    summary["protocol_checks_pass"] = pass;
    if (std::filesystem::exists(output) || !std::filesystem::create_directories(output))
        throw std::runtime_error("Output must be a new directory");
    std::ofstream report(output / "summary.json");
    if (!(report << std::setw(2) << summary << '\n'))
        throw std::runtime_error("Cannot write contact summary");
    return pass && (!settle || summary.at("settle_pass").get<bool>()) ? 0 : 1;
}

int RunValidation(const std::filesystem::path& output, bool implicitReference, bool stabilitySearch)
{
    if (std::filesystem::exists(output) || !std::filesystem::create_directories(output))
        throw std::runtime_error("Output must be a new directory");
    Json summary{{"dt_seconds", Dt}, {"sweeps", Sweeps}, {"damping_s_inv", DecayPerSecond},
        {"sphere_radius_m", SphereRadius}, {"kick_m_s", KickSpeed}, {"fixtures", Json::array()}};
    summary["solver"] = implicitReference ? "coupled-implicit-cpu-reference" : "sequential-xpbd";
    summary["initialization"] = stabilitySearch ? "bounded-stability-search" : "equation-18-only";
    if (implicitReference)
        summary["contact"] = {{"stiffness_n_m", ReferenceContactStiffness},
            {"smooth_onset_m", ReferenceContactOnset}};
    bool pass = true;
    for (const bool bang : {false, true})
    {
        const std::string name = bang ? "bang" : "short";
        const auto points = MakeCurve(bang);
        Chain chain;
        Json fixture{{"name", name}, {"cases", Json::array()}};
        if (stabilitySearch)
        {
            auto search = FindStableInitialization(points);
            fixture["stability_search"] = std::move(search.evidence);
            if (!search.selected)
            {
                fixture["status"] = "rejected_no_stable_candidate_within_budget";
                pass = false;
                summary["fixtures"].push_back(std::move(fixture));
                continue;
            }
            chain = std::move(*search.selected);
        }
        else
            chain = Prepare(points);
        fixture["length_m"] = chain.length;
        fixture["max_bend_scale"] = chain.maximumBendScale;
        fixture["max_shear_scale"] = chain.maximumShearScale;
        fixture["static"] = DiagnoseStatic(chain);
        const auto& checks = fixture.at("static").at("energy_checks");
        if (implicitReference && std::any_of(checks.begin(), checks.end(), [](const Json& check) {
                return check.at("lambda_min_j").get<double>() <= 0.0;
            }))
        {
            fixture["status"] = "rejected_unstable_initialization";
            pass = false;
            summary["fixtures"].push_back(std::move(fixture));
            continue;
        }
        for (const bool blocked : {false, true})
        {
            const std::string scenario = blocked ? "blocked-then-release" : "unobstructed";
            auto result = Run(chain, blocked, output / (name + "-" + scenario + ".csv"), implicitReference);
            result["scenario"] = scenario;
            pass = pass && result["initial_ok"].get<bool>() && result["response_ok"].get<bool>() &&
                result["held_clear_ok"].get<bool>() && result["returned_ok"].get<bool>();
            fixture["cases"].push_back(std::move(result));
        }
        summary["fixtures"].push_back(std::move(fixture));
    }
    summary["pass"] = pass;
    std::ofstream(output / "summary.json") << std::setw(2) << summary << '\n';
    return pass ? 0 : 1;
}
}

namespace
{
struct ReplayPose
{
    Quat rotation = Quat::Identity();
    Vec3 translation = Vec3::Zero();

    Vec3 Apply(const Vec3& point) const { return rotation * point + translation; }
    Vec3 InverseApply(const Vec3& point) const { return rotation.conjugate() * (point - translation); }
};

ReplayPose ReadReplayPose(const Json& values)
{
    Mat3 rotation;
    Vec3 translation;
    for (Eigen::Index row = 0; row < 3; ++row)
    {
        for (Eigen::Index column = 0; column < 3; ++column)
            rotation(row, column) = values.at(4 * row + column).get<double>();
        translation[row] = .01 * values.at(4 * row + 3).get<double>();
    }
    if ((rotation.transpose() * rotation - Mat3::Identity()).norm() > 1e-4 || rotation.determinant() <= 0)
        throw std::runtime_error("Replay requires rigid bone transforms");
    return {Quat(rotation).normalized(), translation};
}

struct ReplayFrame
{
    double time;
    ReplayPose root;
    std::array<ReplayPose, 4> bones;
};

ReplayFrame SampleReplay(const std::vector<ReplayFrame>& frames, double time)
{
    const auto right = std::lower_bound(frames.begin(), frames.end(), time,
        [](const ReplayFrame& frame, double query) { return frame.time < query; });
    if (right == frames.begin())
        return frames.front();
    if (right == frames.end())
        return frames.back();
    const auto& left = *(right - 1);
    const double fraction = (time - left.time) / (right->time - left.time);
    const auto interpolate = [fraction](const ReplayPose& from, const ReplayPose& to) -> ReplayPose {
        return {from.rotation.slerp(fraction, to.rotation),
            (1.0 - fraction) * from.translation + fraction * to.translation};
    };
    ReplayFrame result{time, interpolate(left.root, right->root), {}};
    for (size_t index = 0; index < result.bones.size(); ++index)
        result.bones[index] = interpolate(left.bones[index], right->bones[index]);
    return result;
}

std::vector<ContactConstraint> ReplayCapsules(const std::array<CollisionCapsule, 4>& bind,
    const ReplayFrame& previous, const ReplayFrame& current, double dt)
{
    std::vector<ContactConstraint> contacts;
    for (size_t index = 0; index < bind.size(); ++index)
    {
        const auto& pose = current.bones[index];
        CollisionCapsule geometry = bind[index];
        geometry.a = pose.Apply(geometry.a);
        geometry.b = pose.Apply(geometry.b);
        auto contact = MakeCapsuleContact("bone-capsule-" + std::to_string(index), geometry);
        contact.sample = [base = contact.sample, before = previous.bones[index], pose, dt](const Vec3& point) {
            auto result = base(point);
            if (result.valid)
            {
                const Vec3 surface = point - result.distance * result.gradient;
                result.surfaceVelocity = (surface - before.Apply(pose.InverseApply(surface))) / dt;
            }
            return result;
        };
        contacts.push_back(std::move(contact));
    }
    return contacts;
}

enum class ReplayInputs { Full, RootOnly, CapsulesOnly, StillNoCapsules, StillCapsules };

const char* ReplayInputsLabel(ReplayInputs mode)
{
    switch (mode)
    {
    case ReplayInputs::RootOnly: return "moving_root_no_capsules";
    case ReplayInputs::CapsulesOnly: return "fixed_root_head_relative_capsules";
    case ReplayInputs::StillNoCapsules: return "fixed_root_no_capsules";
    case ReplayInputs::StillCapsules: return "fixed_root_fixed_capsules";
    default: return "moving_root_and_capsules";
    }
}

Json RunAnimatedFriction(const std::vector<Vec3>& authored, const std::vector<ReplayFrame>& frames,
    const std::array<CollisionCapsule, 4>& capsules, double start, double end, double dt, double coefficient,
    double playbackRampSeconds, ReplayInputs inputs = ReplayInputs::Full, unsigned capsuleMask = 15,
    bool segmentShoulder = false, std::optional<double> releaseDistance = std::nullopt,
    bool useTrustRegion = false, bool auditShoulder = false, bool retryHalfSteps = false,
    bool splitSegmentFriction = false)
{
    constexpr double warmup = .5;
    constexpr double dwell = .025;
    constexpr double contactThreshold = 1e-6;
    constexpr double clearThreshold = .0001;
    constexpr double withdrawalStart = .6;
    constexpr double withdrawalDuration = .4;
    constexpr double stopWindow = .3;
    if (retryHalfSteps && (inputs != ReplayInputs::Full || !segmentShoulder || capsuleMask != 15 ||
        (coefficient != 0.0 && !splitSegmentFriction) || dt != .004 || releaseDistance))
        throw std::runtime_error("Half-step retry requires 4 ms moving segment replay without iterated friction");
    if (splitSegmentFriction && (!segmentShoulder || !auditShoulder))
        throw std::runtime_error("Split friction requires audited shoulder segment contact");
    const auto steps = static_cast<unsigned>(std::ceil(
        (warmup + end - start + .5 * playbackRampSeconds - 1e-10) / dt));
    const auto sampleStride = static_cast<unsigned>(std::llround(.02 / dt));
    auto chain = Prepare(authored, 1.0, {}, false);
    auto state = InitialState(chain);
    auto previous = SampleReplay(frames, start);
    const ReplayFrame initialFrame = previous;
    CollisionCapsule posedShoulder = capsules[2];
    const auto shoulderStart = MakeCapsuleContact("withdrawal-reference", CollisionCapsule{
        initialFrame.bones[2].Apply(posedShoulder.a), initialFrame.bones[2].Apply(posedShoulder.b),
        posedShoulder.radius});
    const ReplayPose fixedRoot = previous.root;
    const bool inspectTip = inputs == ReplayInputs::StillCapsules;
    const bool enableCapsules = inputs == ReplayInputs::Full || inputs == ReplayInputs::CapsulesOnly || inspectTip;
    const bool inspectShoulder = inspectTip || auditShoulder || segmentShoulder;
    const size_t tipJoint = authored.size() - 2;
    const double authoredTipTurn = CenterlineTurn(authored, tipJoint);
    double peakTipTurn = 0.0;
    double minimumTipSegmentGap = std::numeric_limits<double>::infinity();
    double minimumShoulderSegmentGap = std::numeric_limits<double>::infinity();
    Json firstTipFold = nullptr;
    Json firstContact = Json::object();
    for (auto& point : state.points)
        point = previous.root.Apply(point);
    for (auto& frame : state.frames)
        frame = previous.root.rotation * frame;
    Vec3 withdrawal = Vec3::Zero();
    if (releaseDistance.value_or(0.0) > 0.0)
    {
        const auto initialTipContact = shoulderStart.sample(state.points.back());
        if (!initialTipContact.valid)
            throw std::runtime_error("Cannot derive withdrawal direction from initial tip");
        withdrawal = -*releaseDistance * initialTipContact.gradient.normalized();
    }
    chain.authored = state.points;
    for (size_t point = 2; point < state.points.size(); ++point)
        chain.nodalLoads[point] = Gravity / chain.inverseMass[point];
    const Quat bindRootFrame = chain.balancedFrames.front();
    std::string failure;
    Json rejectedStep;
    FrictionIterationEvidence evidence;
    SplitSegmentFrictionEvidence splitEvidence;
    using Clock = std::chrono::steady_clock;
    Clock::duration normalSolveTime{};
    Clock::duration splitFrictionTime{};
    unsigned maxContactsPerStep = 0;
    unsigned roundoff = 0, completed = 0, creaseSteps = 0, enters = 0, exits = 0;
    double minGap = std::numeric_limits<double>::infinity();
    double startGap = 0.0, maxTurn = 0.0, peakShoulderForce = 0.0;
    double pendingSince = 0.0;
    unsigned trustLimitedIterations = 0;
    int status = 0, pending = 0;
    std::vector<double> slip(authored.size(), 0.0);
    std::vector<double> segmentSlip(authored.size() - 1, 0.0);
    std::vector<Vec3> preWithdrawal;
    std::vector<Vec3> stopReference;
    double supportedBeforeWithdrawal = 0.0, peakSpeedAfter = 0.0, lastLoadedTime = 0.0;
    double endTipDrop = 0.0, peakTipSideMotion = 0.0, finalStopPeakSpeed = 0.0, finalStopDrift = 0.0;
    double finalWindowShoulderGap = std::numeric_limits<double>::infinity();
    const unsigned startWithdrawalStep = static_cast<unsigned>(std::llround(withdrawalStart / dt));
    const unsigned stopWindowStep = steps - static_cast<unsigned>(std::llround(stopWindow / dt));
    Json events = Json::array();
    Json trace = Json::array();
    Json retryLog = Json::array();
    unsigned solvesAttempted = 0;
    unsigned recoveredSteps = 0;
    const auto clipAtElapsed = [&](double elapsed) {
        const double playback = std::max(0.0, elapsed - warmup);
        const double progress = [&] {
            if (playback >= playbackRampSeconds)
                return playback - .5 * playbackRampSeconds;
            const double fraction = playback / playbackRampSeconds;
            return playbackRampSeconds * fraction * fraction * fraction * (1.0 - .5 * fraction);
        }();
        return inspectTip ? start : std::min(start + progress, end);
    };
    const auto setRoot = [&](DynamicState& candidate, const ReplayFrame& frame) {
        candidate.points[0] = frame.root.Apply(authored[0]);
        candidate.points[1] = frame.root.Apply(authored[1]);
        candidate.frames[0] = frame.root.rotation * bindRootFrame;
    };
    const auto recordSegmentSlip = [&](DynamicState& candidate, const std::vector<Vec3>& before,
        size_t segment, double fraction, const ContactConstraint& contact, double interval, double normalForce,
        std::vector<double>& slipDistance, SplitSegmentFrictionEvidence& impulseEvidence, Clock::duration& updateTime) {
        const Vec3 point = (1.0 - fraction) * candidate.points[segment] + fraction * candidate.points[segment + 1];
        const Vec3 oldPoint = (1.0 - fraction) * before[segment] + fraction * before[segment + 1];
        const auto surface = contact.sample(point);
        if (!surface.valid)
            throw std::runtime_error("Invalid segment slip axis");
        const Vec3 relative = point - oldPoint - interval * surface.surfaceVelocity;
        slipDistance[segment] += (relative - relative.dot(surface.gradient) * surface.gradient).norm();
        if (splitSegmentFriction && coefficient > 0.0)
        {
            const auto frictionStart = Clock::now();
            ApplySplitSegmentFriction(chain, candidate, before, segment, fraction, surface, interval,
                coefficient, normalForce, impulseEvidence);
            updateTime += Clock::now() - frictionStart;
        }
    };
    for (unsigned step = 0; step <= steps; ++step)
    {
        const double elapsed = step * dt;
        const double clipTime = clipAtElapsed(elapsed);
        auto current = SampleReplay(frames, clipTime);
        if (inputs == ReplayInputs::CapsulesOnly)
        {
            const Quat alignRotation = fixedRoot.rotation * current.root.rotation.conjugate();
            for (auto& bone : current.bones)
            {
                bone.translation = fixedRoot.Apply(current.root.InverseApply(bone.translation));
                bone.rotation = alignRotation * bone.rotation;
            }
            current.root = fixedRoot;
        }
        else if (inputs == ReplayInputs::StillNoCapsules)
            current.root = fixedRoot;
        else if (inspectTip)
            current = initialFrame;
        const Vec3 shoulderShift = releaseDistance ?
            (Ramp((elapsed - withdrawalStart) / withdrawalDuration) * withdrawal).eval() : Vec3::Zero().eval();
        current.bones[2].translation += shoulderShift;
        posedShoulder.a = current.bones[2].Apply(capsules[2].a);
        posedShoulder.b = current.bones[2].Apply(capsules[2].b);
        auto contacts = enableCapsules ? ReplayCapsules(capsules, previous, current, dt) :
            std::vector<ContactConstraint>{};
        std::optional<ContactConstraint> shoulderSurface = segmentShoulder ?
            std::optional<ContactConstraint>(contacts.at(2)) : std::nullopt;
        if (inspectTip || segmentShoulder)
            for (size_t index = contacts.size(); index-- > 0;)
                if ((capsuleMask & (1u << index)) == 0 || (segmentShoulder && index == 2))
                    contacts.erase(contacts.begin() + index);
        const auto oldPoints = state.points;
        std::vector<Vec3> middlePoints;
        double frictionInterval = dt;
        std::optional<DynamicState> checkpoint;
        if (retryHalfSteps && step)
            checkpoint = state;
        setRoot(state, current);
        if (step)
        {
            ++solvesAttempted;
            const std::optional<SegmentFrictionInput> segmentFriction =
                shoulderSurface && coefficient > 0.0 && !splitSegmentFriction ?
                std::optional<SegmentFrictionInput>(SegmentFrictionInput{posedShoulder, *shoulderSurface,
                    state.points[1] - oldPoints[1]}) : std::nullopt;
            const auto solveStart = splitSegmentFriction ? Clock::now() : Clock::time_point{};
            bool accepted = coefficient == 0.0 || splitSegmentFriction ?
                StepImplicitReference(chain, state, std::nullopt, &failure, &roundoff, &contacts, dt,
                    nullptr, nullptr, &rejectedStep, segmentShoulder ? &posedShoulder : nullptr,
                    useTrustRegion ? &trustLimitedIterations : nullptr) :
                StepWithIteratedFriction(chain, state, contacts,
                    segmentFriction ? shoulderSurface->identity : contacts[2].identity, Vec3::Zero(),
                    dt, coefficient, failure, roundoff, evidence, true,
                    segmentFriction ? &*segmentFriction : nullptr, useTrustRegion ? &trustLimitedIterations : nullptr,
                    &rejectedStep);
            if (splitSegmentFriction)
                normalSolveTime += Clock::now() - solveStart;
            if (!accepted && checkpoint)
            {
                auto pair = *checkpoint;
                const double half = .5 * dt;
                const auto middle = SampleReplay(frames, clipAtElapsed(elapsed - half));
                auto middleContacts = ReplayCapsules(capsules, previous, middle, half);
                const auto middleSurface = middleContacts.at(2);
                middleContacts.erase(middleContacts.begin() + 2);
                CollisionCapsule middleShoulder = capsules[2];
                middleShoulder.a = middle.bones[2].Apply(middleShoulder.a);
                middleShoulder.b = middle.bones[2].Apply(middleShoulder.b);
                Json retry{{"nominal_step", step}, {"elapsed_s", elapsed}, {"full_step_rejection", rejectedStep}};
                Json halfRejection;
                setRoot(pair, middle);
                ++solvesAttempted;
                const auto middleSolveStart = splitSegmentFriction ? Clock::now() : Clock::time_point{};
                const bool firstHalfAccepted = StepImplicitReference(chain, pair, std::nullopt, &failure,
                        &roundoff, &middleContacts,
                        half, nullptr, nullptr, &halfRejection, &middleShoulder,
                        useTrustRegion ? &trustLimitedIterations : nullptr);
                if (splitSegmentFriction)
                    normalSolveTime += Clock::now() - middleSolveStart;
                if (firstHalfAccepted)
                {
                    double middleGap = std::numeric_limits<double>::infinity();
                    double middleTipGap = middleGap;
                    double middleNodeMargin = middleGap;
                    std::vector<double> midpointSlip(segmentSlip.size(), 0.0);
                    SplitSegmentFrictionEvidence midpointImpulse;
                    Clock::duration midpointUpdateTime{};
                    unsigned activeMidpointSegments = 0;
                    for (size_t segment = 1; segment + 1 < pair.points.size(); ++segment)
                    {
                        const auto closest = ClosestSegmentCapsule(pair.points[segment], pair.points[segment + 1],
                            middleShoulder);
                        const double gap = closest.offset.norm() - middleShoulder.radius;
                        middleGap = std::min(middleGap, gap);
                        if (segment == tipJoint)
                            middleTipGap = gap;
                        if (auditShoulder && gap < CapsuleClearance)
                        {
                            ++activeMidpointSegments;
                            recordSegmentSlip(pair, oldPoints, segment, closest.fraction, middleSurface, half,
                                ReferenceContactStiffness * (CapsuleClearance - gap), midpointSlip, midpointImpulse,
                                midpointUpdateTime);
                        }
                    }
                    for (size_t point = 2; point < pair.points.size(); ++point)
                        for (const auto& contact : middleContacts)
                        {
                            const auto geometry = contact.sample(pair.points[point]);
                            if (!geometry.valid)
                                throw std::runtime_error("Invalid contact geometry on retry midpoint");
                            middleNodeMargin = std::min(middleNodeMargin, geometry.distance - CapsuleClearance);
                        }
                    auto finalContacts = ReplayCapsules(capsules, middle, current, half);
                    splitFrictionTime += midpointUpdateTime;
                    auto finalSurface = std::move(finalContacts.at(2));
                    finalContacts.erase(finalContacts.begin() + 2);
                    middlePoints = pair.points;
                    setRoot(pair, current);
                    ++solvesAttempted;
                    const auto finalSolveStart = splitSegmentFriction ? Clock::now() : Clock::time_point{};
                    const bool secondHalfAccepted = StepImplicitReference(chain, pair, std::nullopt, &failure,
                            &roundoff, &finalContacts,
                            half, nullptr, nullptr, &halfRejection, &posedShoulder,
                            useTrustRegion ? &trustLimitedIterations : nullptr);
                    if (splitSegmentFriction)
                        normalSolveTime += Clock::now() - finalSolveStart;
                    if (secondHalfAccepted)
                    {
                        state = std::move(pair);
                        accepted = true;
                        ++recoveredSteps;
                        rejectedStep = nullptr;
                        failure.clear();
                        minimumShoulderSegmentGap = std::min(minimumShoulderSegmentGap, middleGap);
                        minimumTipSegmentGap = std::min(minimumTipSegmentGap, middleTipGap);
                        minGap = std::min({minGap, middleGap - CapsuleClearance, middleNodeMargin});
                        retry["middle_shoulder_body_gap_m"] = middleGap;
                        retry["middle_other_node_margin_m"] = middleNodeMargin;
                        frictionInterval = half;
                        shoulderSurface = std::move(finalSurface);
                        for (size_t segment = 0; segment < segmentSlip.size(); ++segment)
                            segmentSlip[segment] += midpointSlip[segment];
                        splitEvidence.impulses += midpointImpulse.impulses;
                        splitEvidence.maxImpulseRatio = std::max(splitEvidence.maxImpulseRatio,
                            midpointImpulse.maxImpulseRatio);
                        splitEvidence.dissipation += midpointImpulse.dissipation;
                        maxContactsPerStep = std::max(maxContactsPerStep, activeMidpointSegments);
                        if (splitSegmentFriction)
                            retry["middle_friction_impulses"] = midpointImpulse.impulses;
                    }
                    else
                        retry["failed_half"] = 2;
                }
                else
                    retry["failed_half"] = 1;
                retry["recovered"] = accepted;
                if (!accepted)
                {
                    retry["half_step_rejection"] = halfRejection;
                    rejectedStep = std::move(halfRejection);
                }
                retryLog.push_back(std::move(retry));
            }
            if (!accepted)
            {
                if (rejectedStep.is_null())
                    rejectedStep = {{"reason", failure}};
                rejectedStep["elapsed_s"] = elapsed;
                rejectedStep["clip_time_s"] = clipTime;
                rejectedStep["root_node_step_m"] = (state.points[1] - oldPoints[1]).norm();
                if (checkpoint)
                    state = std::move(*checkpoint);
                break;
            }
        }
        completed = step;
        const bool playing = elapsed >= warmup;
        bool crease = false;
        double smallestGap = std::numeric_limits<double>::infinity();
        double shoulderGap = smallestGap;
        double shoulderForce = 0.0;
        double squared = 0.0;
        Json contactNodes = Json::array();
        for (size_t point = 2; point < state.points.size(); ++point)
        {
            squared += (state.points[point] - current.root.Apply(authored[point])).squaredNorm();
            for (size_t index = 0; index < contacts.size(); ++index)
            {
                const auto geometry = contacts[index].sample(state.points[point]);
                if (!geometry.valid)
                    throw std::runtime_error("Invalid replay contact geometry");
                const double gap = geometry.distance - CapsuleClearance;
                smallestGap = std::min(smallestGap, gap);
                if (inspectTip && gap < 0.0)
                {
                    const auto& name = contacts[index].identity;
                    const double force = -ReferenceContactStiffness * gap;
                    if (!firstContact.contains(name))
                        firstContact[name] = {{"elapsed_s", elapsed}, {"point", point}, {"force_n", force}};
                    contactNodes.push_back({{"capsule", name}, {"point", point}, {"force_n", force}});
                }
                if (contacts[index].identity != "bone-capsule-2")
                    continue;
                shoulderGap = std::min(shoulderGap, gap);
                if (gap < 0.0)
                {
                    shoulderForce -= ReferenceContactStiffness * gap;
                    if (playing)
                    {
                        const Vec3 delta = state.points[point] - oldPoints[point] - dt * geometry.surfaceVelocity;
                        slip[point] += (delta - delta.dot(geometry.gradient) * geometry.gradient).norm();
                    }
                }
            }
            if (point + 1 < state.points.size())
            {
                const double turn = CenterlineTurn(state.points, point);
                const double added = turn - CenterlineTurn(authored, point);
                maxTurn = std::max(maxTurn, added);
                crease = crease || (turn >= 30.0 && added >= 20.0);
            }
        }
        double tipBodyGap = std::numeric_limits<double>::infinity();
        double shoulderBodyGap = std::numeric_limits<double>::infinity();
        unsigned activeSegments = 0;
        if (inspectShoulder && (capsuleMask & 4u))
        {
            for (size_t segment = 1; segment + 1 < state.points.size(); ++segment)
            {
                const auto probe = ClosestSegmentCapsule(state.points[segment], state.points[segment + 1],
                    posedShoulder);
                const double gap = probe.offset.norm() - posedShoulder.radius;
                shoulderBodyGap = std::min(shoulderBodyGap, gap);
                minimumShoulderSegmentGap = std::min(minimumShoulderSegmentGap, gap);
                if (segment == tipJoint)
                {
                    tipBodyGap = gap;
                    minimumTipSegmentGap = std::min(minimumTipSegmentGap, gap);
                }
                if (segmentShoulder)
                {
                    shoulderGap = std::min(shoulderGap, gap - CapsuleClearance);
                    smallestGap = std::min(smallestGap, gap - CapsuleClearance);
                    if (gap < CapsuleClearance)
                    {
                        const double normalForce = ReferenceContactStiffness * (CapsuleClearance - gap);
                        shoulderForce += normalForce;
                        ++activeSegments;
                        if (step && auditShoulder)
                            recordSegmentSlip(state, middlePoints.empty() ? oldPoints : middlePoints, segment,
                                probe.fraction, *shoulderSurface, frictionInterval, normalForce, segmentSlip,
                                splitEvidence, splitFrictionTime);
                    }
                }
            }
        }
        maxContactsPerStep = std::max(maxContactsPerStep, activeSegments);
        minGap = std::min(minGap, smallestGap);
        double runPeakSpeed = 0.0;
        if (releaseDistance)
        {
            for (size_t point = 2; point < state.velocity.size(); ++point)
                runPeakSpeed = std::max(runPeakSpeed, state.velocity[point].norm());
            if (step == startWithdrawalStep)
            {
                preWithdrawal = state.points;
                supportedBeforeWithdrawal = shoulderForce;
            }
            if (step >= startWithdrawalStep)
            {
                if (shoulderForce >= contactThreshold)
                    lastLoadedTime = elapsed;
                const Vec3 tipOffset = state.points.back() - preWithdrawal.back();
                endTipDrop = -tipOffset.y();
                peakTipSideMotion = std::max(peakTipSideMotion, std::hypot(tipOffset.x(), tipOffset.z()));
                peakSpeedAfter = std::max(peakSpeedAfter, runPeakSpeed);
            }
            if (step >= stopWindowStep)
            {
                if (stopReference.empty())
                    stopReference = state.points;
                finalStopDrift = std::max(finalStopDrift, Deviation(stopReference, state.points));
                finalStopPeakSpeed = std::max(finalStopPeakSpeed, runPeakSpeed);
                finalWindowShoulderGap = std::min(finalWindowShoulderGap, shoulderGap);
            }
        }
        if (step == 0 && enableCapsules)
        {
            startGap = smallestGap;
            if (startGap < 0.0)
                throw std::runtime_error("Selected replay must start clear of all capsule margins");
        }
        creaseSteps += crease;
        const double tipTurn = inspectTip ? CenterlineTurn(state.points, tipJoint) : 0.0;
        if (inspectTip)
        {
            peakTipTurn = std::max(peakTipTurn, tipTurn);
            if (firstTipFold.is_null() && tipTurn >= 30.0 && tipTurn - authoredTipTurn >= 20.0)
            {
                const Vec3 chord = state.points[tipJoint] - state.points.back();
                const double restLength = chain.lengths.back();
                const Vec3 force = (chain.shearStiffness.back() / restLength) *
                    (chord / restLength - state.frames.back() * Vec3::UnitZ());
                firstTipFold = {{"elapsed_s", elapsed}, {"turn_deg", tipTurn},
                    {"last_segment_axial_force_n", force.dot(chord.normalized())}, {"contacts", contactNodes},
                    {"tip_segment_body_gap_m", tipBodyGap}};
            }
        }
        if (playing && enableCapsules)
        {
            peakShoulderForce = std::max(peakShoulderForce, shoulderForce);
            const int sensed = shoulderForce >= contactThreshold ? 1 : (shoulderGap >= clearThreshold ? -1 : 0);
            if (sensed != pending)
            {
                pending = sensed;
                pendingSince = elapsed;
            }
            if (pending && pending != status && elapsed - pendingSince >= dwell)
            {
                if (status != 0)
                {
                    enters += pending > 0;
                    exits += pending < 0;
                }
                status = pending;
                events.push_back({{"clip_time_s", clipTime}, {"state", status > 0 ? "contact" : "clear"}});
            }
        }
        if (step % sampleStride == 0 || step == steps)
        {
            Json points = Json::array();
            for (const auto& position : state.points)
                points.push_back(VectorJson(position));
            trace.push_back({{"elapsed_s", elapsed}, {"clip_time_s", clipTime}, {"shoulder_force_n", shoulderForce},
                {"shoulder_gap_m", shoulderGap}, {"min_gap_m", smallestGap},
                {"rms_from_head_following_authored_m", std::sqrt(squared / (state.points.size() - 2))},
                {"centerline_m", std::move(points)}});
            if (inspectTip)
            {
                trace.back()["tip_turn_deg"] = tipTurn;
                trace.back()["tip_segment_body_gap_m"] = tipBodyGap;
                trace.back()["contacts"] = std::move(contactNodes);
            }
            if (auditShoulder)
            {
                trace.back()["segment_shoulder_body_gap_m"] = shoulderBodyGap;
                trace.back()["shoulder_axis_m"] = {VectorJson(posedShoulder.a), VectorJson(posedShoulder.b)};
            }
            if (releaseDistance)
            {
                trace.back()["shoulder_shift_m"] = VectorJson(shoulderShift);
                trace.back()["max_speed_m_s"] = runPeakSpeed;
            }
        }
        previous = current;
    }
    Json report{{"inputs", ReplayInputsLabel(inputs)}, {"coefficient", coefficient}, {"dt_s", dt},
        {"newton_strategy", useTrustRegion ? "spectral_trust_radius" : "minimum_shift_then_backtrack"},
        {"trust_limited_iterations", trustLimitedIterations},
        {"completed_steps", completed}, {"planned_steps", steps}, {"failure", failure},
        {"rejected_step", std::move(rejectedStep)},
        {"start_gap_m", enableCapsules ? Json(startGap) : Json(nullptr)}, {"min_gap_m", minGap},
        {"capsule_body_clear", enableCapsules ? Json(minGap >= -CapsuleClearance) : Json(nullptr)},
        {"clearance_ok", enableCapsules ? Json(minGap >= -.00005) : Json(nullptr)},
        {"shoulder_enter_count", enters}, {"shoulder_exit_count", exits}, {"shoulder_peak_force_n", peakShoulderForce},
        {"peak_shoulder_node_slip_m", *std::max_element(slip.begin(), slip.end())},
        {"steps_with_new_creases", creaseSteps}, {"max_added_turn_deg", maxTurn},
        {"max_friction_outer_iterations", evidence.maxOuterIterations},
        {"max_friction_mismatch_n", evidence.maxForceMismatch},
        {"max_separated_friction_n", evidence.maxSeparatedForce},
        {"relative_friction_dissipation_j", evidence.relativeDissipation},
        {"events", std::move(events)}, {"trace", std::move(trace)}};
    if (inspectTip)
        report["tip_contact"] = {{"capsule_mask", capsuleMask}, {"tip_joint", tipJoint},
            {"shoulder_contact_model", segmentShoulder ? "segment" : "node"},
            {"authored_turn_deg", authoredTipTurn}, {"peak_turn_deg", peakTipTurn},
            {"min_continuous_shoulder_body_gap_m", minimumShoulderSegmentGap},
            {"min_tip_segment_body_gap_m", minimumTipSegmentGap},
            {"first_fold", std::move(firstTipFold)}, {"first_contact_by_capsule", std::move(firstContact)}};
    if (auditShoulder)
        report["shoulder_geometry"] = {{"contact_model", segmentShoulder ? "segment" : "node"},
            {"minimum_segment_body_gap_m", minimumShoulderSegmentGap},
            {"minimum_tip_body_gap_m", minimumTipSegmentGap},
            {"continuous_shoulder_clear", minimumShoulderSegmentGap >= 0.0},
            {"maximum_segment_contact_slip_m", segmentShoulder ?
                Json(*std::max_element(segmentSlip.begin(), segmentSlip.end())) : Json(nullptr)}};
    if (retryHalfSteps)
        report["half_step_retry"] = {{"retry_trigger", "only after full step rejection"},
            {"recovered_nominal_steps", recoveredSteps}, {"nonlinear_solves_attempted", solvesAttempted},
            {"retry_log", std::move(retryLog)}};
    if (splitSegmentFriction)
        report["split_segment_friction"] = {{"max_sweeps_per_step", coefficient > 0.0 ? 1 : 0},
            {"normal_solves_attempted", solvesAttempted}, {"extra_friction_solves", 0},
            {"max_active_segments_per_step", maxContactsPerStep}, {"impulse_count", splitEvidence.impulses},
            {"peak_tangent_to_normal_impulse_ratio", splitEvidence.maxImpulseRatio},
            {"relative_dissipation_j", splitEvidence.dissipation},
            {"cpu_normal_solve_ms", std::chrono::duration<double, std::milli>(normalSolveTime).count()},
            {"cpu_split_update_ms", std::chrono::duration<double, std::milli>(splitFrictionTime).count()}};
    if (releaseDistance)
        report["withdrawal"] = {{"distance_m", *releaseDistance}, {"start_s", withdrawalStart},
            {"duration_s", withdrawalDuration}, {"initial_shoulder_force_n", supportedBeforeWithdrawal},
            {"last_loaded_time_s", lastLoadedTime > 0.0 ? Json(lastLoadedTime) : Json(nullptr)},
            {"max_speed_after_start_m_s", peakSpeedAfter}, {"last_tip_vertical_drop_m", endTipDrop},
            {"peak_tip_horizontal_excursion_m", peakTipSideMotion},
            {"tail_max_speed_m_s", completed >= stopWindowStep ? Json(finalStopPeakSpeed) : Json(nullptr)},
            {"tail_max_drift_m", completed >= stopWindowStep ? Json(finalStopDrift) : Json(nullptr)},
            {"tail_shoulder_gap_m", completed >= stopWindowStep ? Json(finalWindowShoulderGap) : Json(nullptr)},
            {"detached", completed == steps && supportedBeforeWithdrawal >= contactThreshold &&
                finalWindowShoulderGap >= .002 && lastLoadedTime < (steps - 1) * dt},
            {"settled", completed == steps && finalStopPeakSpeed <= StopSpeed &&
                finalStopDrift <= stopWindow * StopSpeed}};
    return report;
}

enum class ReplayProtocol
{
    Friction, Isolation, TipContact, SegmentShoulder, SegmentWithdrawal, WalkTrust, WalkSegment,
    AnimatedSegmentBatch, SegmentHalfRetry, AnimatedSegmentFriction, CheapSegmentFriction, CheapFrictionBatch
};

int ReplayAnimatedFriction(const std::filesystem::path& output, const std::filesystem::path& resources,
    const std::filesystem::path& tracks, double playbackRampSeconds, ReplayProtocol protocol = ReplayProtocol::Friction)
{
    if (std::filesystem::exists(output))
        throw std::runtime_error("Output must be a new directory");
    std::ifstream stream(tracks);
    const Json input = Json::parse(stream);
    const auto groom = VL::Hair::LoadTfx(resources / "Maps/SC_tressfx_female/Source/female_guides.tfx");
    if (groom.IsFailure())
        throw std::runtime_error("Cannot load Female groom");
    const auto& asset = groom.Value();
    const bool compareWithdrawal = protocol == ReplayProtocol::SegmentWithdrawal;
    const bool compareTrust = protocol == ReplayProtocol::WalkTrust;
    const bool compareWalkSegments = protocol == ReplayProtocol::WalkSegment;
    const bool cheapFrictionBatch = protocol == ReplayProtocol::CheapFrictionBatch;
    const bool retryHalfSteps = protocol == ReplayProtocol::SegmentHalfRetry || cheapFrictionBatch;
    const bool compareCheapFriction = protocol == ReplayProtocol::CheapSegmentFriction || cheapFrictionBatch;
    const bool compareSegmentFriction = protocol == ReplayProtocol::AnimatedSegmentFriction || compareCheapFriction;
    const bool segmentBatch = protocol == ReplayProtocol::AnimatedSegmentBatch || retryHalfSteps ||
        compareSegmentFriction;
    const bool freezeTip = compareWithdrawal || protocol == ReplayProtocol::TipContact ||
        protocol == ReplayProtocol::SegmentShoulder;
    Json summary{{"track_source", tracks.generic_string()},
        {"mode", cheapFrictionBatch ? "4 ms four-guide one-sweep friction with bounded retry" :
            compareCheapFriction ? "one sweep split segment friction vs no friction" :
            compareSegmentFriction ? "animated shoulder segments with same-step Coulomb friction A/B" :
            retryHalfSteps ? "four millisecond animated segments with bounded half-step retry" :
            segmentBatch ? "matched-parameter multi-guide animated shoulder segments, no friction" :
            compareWalkSegments ? "Walk node vs segment shoulder contact, no friction" :
            compareTrust ? "Walk Newton globalization A/B, no friction" :
            compareWithdrawal ? "nominal rod segmented shoulder withdrawal vs frozen control" :
            protocol == ReplayProtocol::SegmentShoulder ? "frozen pose shoulder node and segment A/B" :
            protocol == ReplayProtocol::TipContact ? "static tip contact capsule ablation" :
            protocol == ReplayProtocol::Isolation ? "animated root and capsule input isolation, no friction" :
            "animated shoulder friction A/B"},
        {"playback_ramp_s", playbackRampSeconds},
        {"fixtures", Json::array()}};
    struct Fixture { const char* clip; size_t guide; double start; double end; };
    constexpr const char* idle = "M_Neutral_Stand_Idle_Loop";
    constexpr const char* walk = "M_Neutral_Walk_Loop_F";
    std::vector<Fixture> replayFixtures{{idle, 16407, 1.70, 4.60}, {walk, 16279, .75, 1.85}};
    if (segmentBatch)
    {
        replayFixtures.insert(replayFixtures.begin() + 1, {idle, 16450, 1.70, 4.60});
        replayFixtures.push_back({walk, 16284, .75, 1.85});
    }
    bool complete = true;
    for (const auto fixture : replayFixtures)
    {
        if (compareSegmentFriction && !cheapFrictionBatch && fixture.guide != 16450 && fixture.guide != 16284)
            continue;
        if (freezeTip && fixture.guide != 16407)
            continue;
        if ((compareTrust || compareWalkSegments) && fixture.guide != 16279)
            continue;
        const auto& clips = input.at("clips");
        const auto clip = std::find_if(clips.begin(), clips.end(), [&](const Json& item) {
            return item.at("clip") == fixture.clip;
        });
        if (clip == clips.end() || fixture.guide >= asset.guideCount || asset.pointsPerStrand < 3)
            throw std::runtime_error("Replay fixture unavailable");
        std::vector<ReplayFrame> frames;
        std::array<CollisionCapsule, 4> capsules;
        for (const auto& frame : clip->at("pose_frames"))
        {
            ReplayFrame parsed{frame.at("time_s").get<double>(), ReadReplayPose(frame.at("root_from_bind_row_major")), {}};
            for (size_t index = 0; index < parsed.bones.size(); ++index)
            {
                const auto pose = ReadReplayPose(frame.at("capsules_from_bind_row_major").at(index));
                parsed.bones[index] = pose;
                const auto endpoint = [&](size_t side) {
                    const auto& value = frame.at("capsules_cm").at(index).at(side);
                    return pose.InverseApply(.01 * Vec3(value.at(0).get<double>(),
                        value.at(1).get<double>(), value.at(2).get<double>()));
                };
                if (frames.empty())
                {
                    capsules[index].a = endpoint(0);
                    capsules[index].b = endpoint(1);
                    capsules[index].radius = .01 * input.at("capsules").at(index).at("radius_cm").get<double>();
                }
                else if ((capsules[index].a - endpoint(0)).norm() > 1e-6 ||
                    (capsules[index].b - endpoint(1)).norm() > 1e-6)
                    throw std::runtime_error("Capsule track does not preserve bind geometry");
            }
            frames.push_back(parsed);
        }
        if (frames.empty() || frames.front().time > fixture.start || frames.back().time < fixture.end)
            throw std::runtime_error("Clip track does not cover replay window");
        std::vector<Vec3> points;
        for (size_t index = 0; index < asset.pointsPerStrand; ++index)
        {
            const auto& point = asset.positions.at(fixture.guide * asset.pointsPerStrand + index);
            points.emplace_back(.01 * point[0], .01 * point[1], .01 * point[2]);
        }
        double authoredLength = 0.0;
        for (size_t index = 1; index < points.size(); ++index)
            authoredLength += (points[index] - points[index - 1]).norm();
        Json report{{"clip", fixture.clip}, {"source_guide_id", fixture.guide}, {"clip_start_s", fixture.start},
            {"clip_end_s", freezeTip ? fixture.start : fixture.end},
            {"authored_length_m", authoredLength},
            {"arms", Json::array()}};
        const auto run = [&](double dt, double coefficient, ReplayInputs mode, unsigned mask = 15,
                             bool segmentShoulder = false, std::optional<double> releaseDistance = std::nullopt,
                             bool trustRegion = false) {
            const double end = freezeTip ? fixture.start + (compareWithdrawal ? 3.0 : .5) : fixture.end;
            Json arm = RunAnimatedFriction(points, frames, capsules, fixture.start, end, dt, coefficient,
                playbackRampSeconds, mode, mask, segmentShoulder, releaseDistance, trustRegion,
                compareWalkSegments || segmentBatch, retryHalfSteps, compareCheapFriction);
            complete = complete && arm.at("completed_steps") == arm.at("planned_steps");
            report["arms"].push_back(std::move(arm));
        };
        if (compareSegmentFriction)
            for (const double coefficient : {0.0, .3})
                run(cheapFrictionBatch ? .004 : .002, coefficient, ReplayInputs::Full, 15, true,
                    std::nullopt, true);
        else if (retryHalfSteps)
            run(.004, 0.0, ReplayInputs::Full, 15, true, std::nullopt, true);
        else if (segmentBatch)
            for (const double dt : {.004, .002})
                run(dt, 0.0, ReplayInputs::Full, 15, true, std::nullopt, true);
        else if (compareWalkSegments)
            for (const double dt : {.004, .002})
                for (const bool segment : {false, true})
                    run(dt, 0.0, ReplayInputs::Full, 15, segment, std::nullopt, true);
        else if (compareTrust)
            for (const auto mode : {ReplayInputs::RootOnly, ReplayInputs::CapsulesOnly, ReplayInputs::Full})
                for (const double dt : {.004, .002})
                    for (const bool trust : {false, true})
                        run(dt, 0.0, mode, 15, false, std::nullopt, trust);
        else if (compareWithdrawal)
            for (const double distance : {0.0, .09})
                for (const double dt : {.004, .002})
                    run(dt, 0.0, ReplayInputs::StillCapsules, 15, true, distance);
        else if (protocol == ReplayProtocol::SegmentShoulder)
            for (const unsigned mask : {15u, 4u})
                for (const double dt : {.004, .002})
                    for (const bool segment : {false, true})
                        run(dt, 0.0, ReplayInputs::StillCapsules, mask, segment);
        else if (protocol == ReplayProtocol::TipContact)
            for (const unsigned mask : {15u, 4u, 1u, 14u, 11u})
                for (const double dt : {.004, .002})
                    run(dt, 0.0, ReplayInputs::StillCapsules, mask);
        else if (protocol == ReplayProtocol::Isolation)
            for (const auto mode : {ReplayInputs::StillNoCapsules, ReplayInputs::RootOnly, ReplayInputs::CapsulesOnly})
                for (const double dt : {.004, .002})
                    run(dt, 0.0, mode);
        else
            for (const double coefficient : {0.0, .3})
                for (const double dt : {.004, .002})
                    run(dt, coefficient, ReplayInputs::Full);
        summary["fixtures"].push_back(std::move(report));
    }
    summary["all_steps_completed"] = complete;
    if (!std::filesystem::create_directories(output))
        throw std::runtime_error("Cannot create replay output");
    std::ofstream report(output / "summary.json");
    if (!(report << std::setw(2) << summary << '\n'))
        throw std::runtime_error("Cannot write replay summary");
    return complete ? 0 : 1;
}
}

int main(int argc, char** argv)
{
    try
    {
        if (argc == 5 && std::string(argv[2]) == "--groom-animated-friction")
            return ReplayAnimatedFriction(argv[1], argv[3], argv[4], 0.0);
        if (argc == 5 && std::string(argv[2]) == "--groom-animated-friction-ramp")
            return ReplayAnimatedFriction(argv[1], argv[3], argv[4], .16);
        if (argc == 5 && std::string(argv[2]) == "--groom-animated-isolate")
            return ReplayAnimatedFriction(argv[1], argv[3], argv[4], .16, ReplayProtocol::Isolation);
        if (argc == 5 && std::string(argv[2]) == "--groom-idle-tip-contact")
            return ReplayAnimatedFriction(argv[1], argv[3], argv[4], 0.0, ReplayProtocol::TipContact);
        if (argc == 5 && std::string(argv[2]) == "--groom-idle-segment-shoulder")
            return ReplayAnimatedFriction(argv[1], argv[3], argv[4], 0.0, ReplayProtocol::SegmentShoulder);
        if (argc == 5 && std::string(argv[2]) == "--groom-idle-segment-withdrawal")
            return ReplayAnimatedFriction(argv[1], argv[3], argv[4], 0.0, ReplayProtocol::SegmentWithdrawal);
        if (argc == 5 && std::string(argv[2]) == "--groom-walk-newton-trust")
            return ReplayAnimatedFriction(argv[1], argv[3], argv[4], .16, ReplayProtocol::WalkTrust);
        if (argc == 5 && std::string(argv[2]) == "--groom-walk-segment-shoulder")
            return ReplayAnimatedFriction(argv[1], argv[3], argv[4], .16, ReplayProtocol::WalkSegment);
        if (argc == 5 && std::string(argv[2]) == "--groom-animated-segment-batch")
            return ReplayAnimatedFriction(argv[1], argv[3], argv[4], .16, ReplayProtocol::AnimatedSegmentBatch);
        if (argc == 5 && std::string(argv[2]) == "--groom-animated-segment-half-retry")
            return ReplayAnimatedFriction(argv[1], argv[3], argv[4], .16, ReplayProtocol::SegmentHalfRetry);
        if (argc == 5 && std::string(argv[2]) == "--groom-animated-segment-friction")
            return ReplayAnimatedFriction(argv[1], argv[3], argv[4], .16, ReplayProtocol::AnimatedSegmentFriction);
        if (argc == 5 && std::string(argv[2]) == "--groom-animated-segment-cheap-friction")
            return ReplayAnimatedFriction(argv[1], argv[3], argv[4], .16, ReplayProtocol::CheapSegmentFriction);
        if (argc == 5 && std::string(argv[2]) == "--groom-animated-cheap-friction-batch")
            return ReplayAnimatedFriction(argv[1], argv[3], argv[4], .16, ReplayProtocol::CheapFrictionBatch);
        if (argc == 4 && std::string(argv[2]) == "--groom-stability")
            return RunGroomStability(argv[1], argv[3]);
        if (argc == 4 && std::string(argv[2]) == "--groom-contact")
            return RunGroomContact(argv[1], argv[3]);
        if (argc == 4 && std::string(argv[2]) == "--groom-contact-stability")
            return RunGroomContact(argv[1], argv[3], ContactProbeMode::Stability);
        if (argc == 4 && std::string(argv[2]) == "--groom-contact-settle")
            return RunGroomContact(argv[1], argv[3], ContactProbeMode::Settle);
        if (argc == 4 && std::string(argv[2]) == "--groom-contact-weak-shape")
            return RunGroomContact(argv[1], argv[3], ContactProbeMode::WeakShape);
        if (argc == 4 && std::string(argv[2]) == "--groom-contact-release")
            return RunGroomContact(argv[1], argv[3], ContactProbeMode::Release);
        if (argc == 4 && std::string(argv[2]) == "--groom-contact-crease")
            return RunGroomContact(argv[1], argv[3], ContactProbeMode::Crease);
        if (argc == 4 && std::string(argv[2]) == "--groom-contact-bend-budget")
            return RunGroomContact(argv[1], argv[3], ContactProbeMode::BendBudget);
        if (argc == 4 && std::string(argv[2]) == "--groom-contact-friction")
            return RunGroomContact(argv[1], argv[3], ContactProbeMode::Friction);
        if (argc == 4 && std::string(argv[2]) == "--groom-contact-iterated-friction")
            return RunGroomContact(argv[1], argv[3], ContactProbeMode::IteratedFriction);
        const std::string mode = argc == 3 ? argv[2] : "";
        if (argc != 2 && (argc != 3 || (mode != "--implicit-reference" && mode != "--stability-search")))
            throw std::runtime_error(
                "Usage: vl_hsu_hair_behavior NEW_OUTPUT_DIRECTORY "
                "[--implicit-reference|--stability-search|--groom-stability INPUT_TFX|"
                "--groom-contact RESOURCES|--groom-contact-stability RESOURCES|"
                "--groom-contact-settle RESOURCES|--groom-contact-weak-shape RESOURCES|"
                "--groom-contact-release RESOURCES|--groom-contact-crease RESOURCES|"
                "--groom-contact-bend-budget RESOURCES|--groom-contact-friction RESOURCES|"
                "--groom-contact-iterated-friction RESOURCES|"
                "--groom-animated-friction RESOURCES POSE_JSON|--groom-animated-friction-ramp RESOURCES POSE_JSON|"
                "--groom-animated-isolate RESOURCES POSE_JSON|--groom-idle-tip-contact RESOURCES POSE_JSON|"
                "--groom-idle-segment-shoulder RESOURCES POSE_JSON|--groom-idle-segment-withdrawal RESOURCES POSE_JSON|"
                "--groom-walk-newton-trust RESOURCES POSE_JSON|--groom-walk-segment-shoulder RESOURCES POSE_JSON|"
                "--groom-animated-segment-batch RESOURCES POSE_JSON|--groom-animated-segment-half-retry RESOURCES POSE_JSON|"
                "--groom-animated-segment-friction RESOURCES POSE_JSON|"
                "--groom-animated-segment-cheap-friction RESOURCES POSE_JSON|"
                "--groom-animated-cheap-friction-batch RESOURCES POSE_JSON]");
        return RunValidation(argv[1], argc == 3, mode == "--stability-search");
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 2;
    }
}
