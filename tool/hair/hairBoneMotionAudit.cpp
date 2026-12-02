#include "animation/animationRetarget.h"
#include "animation/animationSkeleton.h"
#include "hair/tfxLoader.h"
#include "mesh/loader/animation/assimpSkeletalImporter.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace
{
using namespace VL::Animation;
using Json = nlohmann::json;
using Point = Eigen::Vector3d;
using Matrix = Eigen::Matrix4d;

constexpr unsigned SampleRate = 120;
constexpr double ClearanceCm = .05;
constexpr double EventDeadbandCm = .01;
constexpr double MaximumStartOverlapCm = .05;

Json ReadJson(const std::filesystem::path& path)
{
    std::ifstream input(path);
    if (!input)
        throw std::runtime_error("Cannot read " + path.string());
    return Json::parse(input);
}

Point ReadPoint(const Json& value)
{
    return {value.at(0).get<double>(), value.at(1).get<double>(), value.at(2).get<double>()};
}

Json PointJson(const Point& point)
{
    return {point.x(), point.y(), point.z()};
}

Json MatrixJson(const Matrix& matrix)
{
    Json values = Json::array();
    for (Eigen::Index row = 0; row < 4; ++row)
        for (Eigen::Index column = 0; column < 4; ++column)
            values.push_back(matrix(row, column));
    return values;
}

Point Transform(const Matrix& matrix, const Point& point)
{
    return (matrix * point.homogeneous()).head<3>();
}

struct BoneAsset
{
    SkeletonAsset spec;
    SkeletonMesh mesh;
};

BoneAsset ReadBoneAsset(const std::filesystem::path& resources, const Json& descriptor)
{
    const auto meshPath = descriptor.at("modelDataPath").get<std::string>();
    const auto skeletonPath = descriptor.at("skinning").at("skeleton").get<std::string>();
    auto skeleton = ParseSkeleton(ReadJson(resources / skeletonPath), skeletonPath);
    auto mesh = AssimpSkeletalImporter::ReadMesh(resources / meshPath, skeleton.root);
    ValidateSkeletonAgainstMesh(skeleton, mesh, meshPath);
    return {std::move(skeleton), std::move(mesh)};
}

struct Capsule
{
    Point first;
    Point last;
    double radius;
    size_t joint;
    std::string bone;
};

double AxisDistance(const Point& point, const Capsule& capsule)
{
    const Point axis = capsule.last - capsule.first;
    const double squared = axis.squaredNorm();
    const double alpha = squared > 0.0 ?
        std::clamp((point - capsule.first).dot(axis) / squared, 0.0, 1.0) : 0.0;
    return (point - capsule.first - alpha * axis).norm();
}

struct ClipSample
{
    double time;
    Capsule shoulder;
};

double GuideGap(const VL::Hair::TfxAsset& groom, size_t guide, const Capsule& shoulder)
{
    double minimum = std::numeric_limits<double>::infinity();
    for (size_t point = 2; point < groom.pointsPerStrand; ++point)
    {
        const auto& position = groom.positions[guide * groom.pointsPerStrand + point];
        minimum = std::min(minimum, AxisDistance(Point(position[0], position[1], position[2]), shoulder));
    }
    return minimum - shoulder.radius - ClearanceCm;
}

Json AuditClip(const BoneAsset& source, const BoneAsset& target, const CompiledRetarget& retarget,
    const Clip& clip, size_t head, const std::vector<Capsule>& capsules, size_t shoulderIndex,
    const VL::Hair::TfxAsset& groom)
{
    const auto& restShoulder = capsules.at(shoulderIndex);
    const Matrix inverseHead = target.mesh.joints.at(head).restModel.cast<double>().inverse();
    const std::array<std::string, 6> armNames{"Shoulder_L", "Elbow_L", "Wrist_L",
        "Shoulder_R", "Elbow_R", "Wrist_R"};
    std::array<int, 6> armJoints{};
    std::array<double, 6> maximumArmMotion{};
    for (size_t index = 0; index < armNames.size(); ++index)
    {
        armJoints[index] = target.spec.JointIndex(armNames[index]);
        if (armJoints[index] < 0)
            throw std::runtime_error("Missing arm joint " + armNames[index]);
    }
    const double duration = clip.raw.duration;
    const auto count = static_cast<unsigned>(std::ceil(duration * SampleRate));
    double maximumMotion = 0.0;
    const double replayStart = duration > 5.0 ? 1.7 : .75;
    const auto replayFrame = static_cast<unsigned>(std::llround(replayStart * SampleRate));
    std::vector<Capsule> startCapsules;
    Json poseFrames = Json::array();
    std::vector<ClipSample> samples;
    for (unsigned frame = 0; frame <= count; ++frame)
    {
        const double time = frame == count ? duration : static_cast<double>(frame) / SampleRate;
        const auto models = LocalToModels(target.mesh, retarget.Apply(SampleLocals(source.mesh, clip,
            static_cast<float>(time))));
        const Matrix root = models.at(head).cast<double>() * inverseHead;
        const Eigen::Matrix3d rotation = root.topLeftCorner<3, 3>();
        if ((rotation.transpose() * rotation - Eigen::Matrix3d::Identity()).norm() > 1e-4 ||
            rotation.determinant() <= 0.0)
            throw std::runtime_error("Head-relative capsule screening requires a rigid head transform");
        const Matrix worldToHead = root.inverse();
        Json frameCapsules = Json::array();
        Json capsulePoses = Json::array();
        for (size_t index = 0; index < capsules.size(); ++index)
        {
            const auto& capsule = capsules[index];
            const Matrix transform = models.at(capsule.joint).cast<double>() *
                target.mesh.joints.at(capsule.joint).restModel.cast<double>().inverse();
            const Point first = Transform(transform, capsule.first);
            const Point last = Transform(transform, capsule.last);
            frameCapsules.push_back({PointJson(first), PointJson(last)});
            capsulePoses.push_back(MatrixJson(transform));
            if (frame == replayFrame)
                startCapsules.push_back({Transform(worldToHead, first), Transform(worldToHead, last),
                    capsule.radius, capsule.joint, capsule.bone});
            if (index == shoulderIndex)
            {
                Capsule posed = capsule;
                posed.first = Transform(worldToHead, first);
                posed.last = Transform(worldToHead, last);
                maximumMotion = std::max({maximumMotion, (posed.first - capsule.first).norm(),
                    (posed.last - capsule.last).norm()});
                samples.push_back({time, posed});
            }
        }
        Json armPositions = Json::array();
        for (size_t index = 0; index < armNames.size(); ++index)
        {
            const auto joint = static_cast<size_t>(armJoints[index]);
            const Point world = models[joint].topRightCorner<3, 1>().cast<double>();
            const Point reference = target.mesh.joints[joint].restModel.topRightCorner<3, 1>().cast<double>();
            maximumArmMotion[index] = std::max(maximumArmMotion[index],
                (Transform(worldToHead, world) - reference).norm());
            armPositions.push_back(PointJson(world));
        }
        poseFrames.push_back({{"time_s", time}, {"root_from_bind_row_major", MatrixJson(root)},
            {"capsules_cm", frameCapsules}, {"capsules_from_bind_row_major", capsulePoses},
            {"arm_joints_cm", armPositions}});
    }

    size_t screened = 0;
    size_t switches = 0;
    size_t bothDirections = 0;
    size_t fullCycles = 0;
    size_t replayCycles = 0;
    size_t replayReady = 0;
    Json control24725 = nullptr;
    Json examples = Json::array();
    Json replayExamples = Json::array();
    if (startCapsules.size() != capsules.size())
        throw std::runtime_error("Replay start lies outside the sampled clip");
    for (size_t guide = 0; guide < groom.guideCount; ++guide)
    {
        const double bindGap = GuideGap(groom, guide, restShoulder);
        if (bindGap > maximumMotion + EventDeadbandCm && guide != 24725)
            continue;
        ++screened;
        double minimum = std::numeric_limits<double>::infinity();
        double maximum = -minimum;
        unsigned enters = 0;
        unsigned exits = 0;
        unsigned replayEnters = 0;
        unsigned replayExits = 0;
        int previous = 0;
        Json changes = Json::array();
        for (const auto& sample : samples)
        {
            const double gap = GuideGap(groom, guide, sample.shoulder);
            minimum = std::min(minimum, gap);
            maximum = std::max(maximum, gap);
            const int side = gap < -EventDeadbandCm ? -1 : gap > EventDeadbandCm ? 1 : 0;
            if (side == 0)
                continue;
            if (previous != 0 && previous != side)
            {
                enters += side < 0;
                exits += side > 0;
                if (sample.time >= replayStart)
                {
                    replayEnters += side < 0;
                    replayExits += side > 0;
                }
                changes.push_back({{"time_s", sample.time}, {"state", side < 0 ? "overlap" : "clear"}});
            }
            previous = side;
        }
        switches += enters + exits > 0;
        bothDirections += enters > 0 && exits > 0;
        fullCycles += enters >= 2 && exits >= 1;
        if (replayEnters >= 2 && replayExits >= 1)
        {
            ++replayCycles;
            double gap = std::numeric_limits<double>::infinity();
            for (const auto& capsule : startCapsules)
                gap = std::min(gap, GuideGap(groom, guide, capsule));
            if (gap >= -MaximumStartOverlapCm && GuideGap(groom, guide, startCapsules[shoulderIndex]) > EventDeadbandCm)
            {
                ++replayReady;
                if (replayExamples.size() < 12)
                    replayExamples.push_back({{"guide", guide}, {"start_min_gap_cm", gap},
                        {"events", changes}});
            }
        }
        if (guide == 24725 || (enters > 0 && exits > 0 && examples.size() < 12))
        {
            Json record{{"guide", guide}, {"bind_gap_cm", bindGap},
                {"min_gap_cm", minimum}, {"max_gap_cm", maximum},
                {"enter_count", enters}, {"exit_count", exits}, {"events", std::move(changes)}};
            if (guide == 24725)
                control24725 = record;
            if (enters > 0 && exits > 0 && examples.size() < 12)
                examples.push_back(std::move(record));
        }
    }
    return {{"clip", clip.id}, {"duration_s", duration}, {"samples", samples.size()},
        {"shoulder_head_relative_max_endpoint_displacement_cm", maximumMotion},
        {"arm_joint_head_relative_max_displacement_cm", maximumArmMotion},
        {"guides_sampled_after_broadphase", screened}, {"guides_with_any_switch", switches},
        {"guides_with_enter_and_exit", bothDirections}, {"guides_with_two_enters_and_exit", fullCycles},
        {"replay_start_s", replayStart}, {"maximum_start_overlap_cm", MaximumStartOverlapCm},
        {"guides_with_cycles_after_start", replayCycles}, {"guides_with_cycles_and_usable_start", replayReady},
        {"first_replay_candidates", std::move(replayExamples)},
        {"reference_guide_24725", std::move(control24725)}, {"first_bidirectional_guides", std::move(examples)},
        {"pose_frames", std::move(poseFrames)}};
}
}

int main(int argc, char** argv)
{
    try
    {
        if (argc != 3)
            throw std::runtime_error("Usage: vl_hair_bone_motion_audit RESOURCE_ROOT NEW_OUTPUT_JSON");
        const std::filesystem::path resources = argv[1];
        const std::filesystem::path output = argv[2];
        if (std::filesystem::exists(output))
            throw std::runtime_error("Output must not exist");
        const Json scene = ReadJson(resources / "Maps/SC_tressfx_rod_validation/SC_tressfx_rod_animated.json");
        Json body;
        Json hair;
        for (const auto& object : scene.at("objects"))
            if (object.value("name", "") == "FemaleCharacter" || object.value("name", "") == "Female_rod_validation")
            {
                if (ReadPoint(object.at("position")).norm() != 0.0 || ReadPoint(object.at("rotation")).norm() != 0.0 ||
                    (ReadPoint(object.at("scale")) - Point::Ones()).norm() != 0.0)
                    throw std::runtime_error("Pose audit requires identity placement transforms");
                (object.value("name", "") == "FemaleCharacter" ? body : hair) = object;
            }
        const auto targetDescriptor = ReadJson(resources / body.at("modelPath").get<std::string>());
        const auto& skinning = targetDescriptor.at("skinning");
        const auto sourceDescriptor = ReadJson(resources / skinning.at("sourceModel").get<std::string>());
        const auto target = ReadBoneAsset(resources, targetDescriptor);
        const auto source = ReadBoneAsset(resources, sourceDescriptor);
        const auto profilePath = skinning.at("retarget").get<std::string>();
        const auto profile = ParseRetargetProfile(ReadJson(resources / profilePath), profilePath);
        if (profile.sourceSkeleton != source.spec.id || profile.targetSkeleton != target.spec.id)
            throw std::runtime_error("Retarget skeleton identities do not match");
        const CompiledRetarget retarget(source.mesh, target.mesh, profile);
        const auto& placement = hair.at("tressfx");
        const int head = target.spec.JointIndex(placement.at("skinning").at("rootBone").get<std::string>());
        if (head < 0)
            throw std::runtime_error("Missing groom root joint");
        std::vector<Capsule> capsules;
        Json capsuleReport = Json::array();
        for (const auto& value : placement.at("hairCollision").at("capsules"))
        {
            const auto name = value.at("bone").get<std::string>();
            const int index = target.spec.JointIndex(name);
            if (index < 0)
                throw std::runtime_error("Missing capsule joint " + name);
            capsules.push_back({ReadPoint(value.at("a")), ReadPoint(value.at("b")),
                value.at("radius").get<double>(), static_cast<size_t>(index), name});
            capsuleReport.push_back({{"joint", name}, {"radius_cm", capsules.back().radius}});
        }
        constexpr size_t shoulderIndex = 2;
        const auto& shoulder = capsules.at(shoulderIndex);
        if (capsules.size() != 4 || shoulder.bone != "Chest_M" ||
            std::abs(shoulder.last.x() - shoulder.first.x()) <= std::abs(shoulder.last.y() - shoulder.first.y()))
            throw std::runtime_error("Unexpected tracked shoulder geometry");
        const auto groom = VL::Hair::LoadTfx(resources / "Maps/SC_tressfx_female/Source/female_guides.tfx");
        if (groom.IsFailure())
            throw std::runtime_error("Cannot load Female groom");
        Json summary{{"scope", "posed capsule geometry against rigid head-following authored nodes; not simulation"},
            {"sample_rate_hz", SampleRate}, {"clearance_cm", ClearanceCm}, {"event_deadband_cm", EventDeadbandCm},
            {"guide_count", groom.Value().guideCount}, {"capsules", std::move(capsuleReport)},
            {"arm_joint_order", {"Shoulder_L", "Elbow_L", "Wrist_L", "Shoulder_R", "Elbow_R", "Wrist_R"}},
            {"clips", Json::array()}};
        for (const auto& value : sourceDescriptor.at("skinning").at("clips"))
        {
            const auto clip = AssimpSkeletalImporter::ReadClip(resources / value.at("path").get<std::string>(),
                source.mesh, value.at("id").get<std::string>());
            summary["clips"].push_back(AuditClip(source, target, retarget, clip, static_cast<size_t>(head),
                capsules, shoulderIndex, groom.Value()));
        }
        if (summary.at("clips").empty())
            throw std::runtime_error("No source clips to audit");
        std::ofstream stream(output);
        if (!(stream << std::setw(2) << summary << '\n'))
            throw std::runtime_error("Cannot write pose audit result");
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
