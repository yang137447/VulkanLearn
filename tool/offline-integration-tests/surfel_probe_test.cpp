#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <stdexcept>

#include "commonFunction.h"
#include "core/surfelGiLookup.h"
#include "mesh/loader/mesh/assimpSourceAdapter.h"
#include "render/offline/offlineMeshAdapter.h"
#include "render/offline/offlineSceneAdapter.h"

namespace
{
using namespace VL::Offline;
using Json = nlohmann::json;

Json ReadJson(const std::filesystem::path& path)
{
    std::ifstream input(path);
    if (!input)
        throw std::runtime_error("Probe fixture is missing: " + path.string());
    return Json::parse(input);
}

const Json& Find(const Json& nodes, const char* key, const std::string& value)
{
    const auto found = std::find_if(nodes.begin(), nodes.end(), [&](const Json& node) {
        return node.at(key) == value;
    });
    if (found == nodes.end())
        throw std::runtime_error("Missing probe fixture node: " + value);
    return *found;
}

Vec3 ToVector(const Json& array)
{
    return {array.at(0).get<double>(), array.at(1).get<double>(), array.at(2).get<double>()};
}

std::size_t FindSample(const SurfelGiCache& cache, std::size_t instance, Vec3 point)
{
    std::size_t result = cache.Samples().size();
    double nearest = std::numeric_limits<double>::infinity();
    for (std::size_t index = 0; index < cache.Samples().size(); ++index)
    {
        const auto& sample = cache.Samples()[index];
        if (sample.instanceIndex != instance)
            continue;
        const Vec3 delta = sample.positionCm - point;
        const double distance = dot(delta, delta);
        if (distance < nearest)
        {
            nearest = distance;
            result = index;
        }
    }
    return result;
}

bool InsideFrustum(Vec3 point, Vec3 position, Vec3 forward, double fovDegrees)
{
    const Vec3 right{1, 0, 0};
    const Vec3 up = normalize(cross(right, forward));
    const Vec3 delta = point - position;
    const double halfWidth = dot(delta, forward) * std::tan(fovDegrees * kPi / 360.0);
    return halfWidth > 0 && std::abs(dot(delta, up)) <= halfWidth * (9.0 / 16.0) &&
        std::abs(dot(delta, right)) <= halfWidth;
}

void ExpectBlocksMatchFullLookup(const SurfelGiScene& scene, const SurfelGiLookup& full,
                                  std::optional<SurfelGiZonePlanes> zones = {})
{
    const auto grid = SplitSurfelGiLookupGrid(scene, zones);
    ASSERT_EQ(grid.BlockCount(), zones ? 4u : 2u);
    EXPECT_EQ(grid.FirstBlock(grid.origin), 0u);
    EXPECT_EQ(grid.FirstBlock(grid.origin + Vec3{1e6, 1e6, 1e6}), zones ? 3u : 1u);
    EXPECT_FLOAT_EQ(full.texels[3][1], 0);
    const auto header = zones ? SurfelGiLookup::ZonedHeaderSize : SurfelGiLookup::HeaderSize;
    std::array<SurfelGiLookup, SurfelGiLookup::MaxBlocks> blocks;
    for (uint32_t index = 0; index < grid.BlockCount(); ++index)
    {
        auto& block = blocks[index];
        block = PackSurfelGiLookupBlock(scene, grid, index);
        EXPECT_FLOAT_EQ(block.texels[0][3], zones ? SurfelGiLookup::ZonedSignature : SurfelGiLookup::Signature);
        EXPECT_FLOAT_EQ(block.texels[3][0], static_cast<float>(grid.axis));
        EXPECT_FLOAT_EQ(block.texels[3][1], static_cast<float>(grid.split));
        const auto [first, end] = grid.Block(index);
        const auto blockCells = (end[0] - first[0]) * (end[1] - first[1]) * (end[2] - first[2]);
        const auto sampleEnd = static_cast<std::size_t>(block.texels[header][0]) -
            scene.Occluders().size() * 3;
        EXPECT_LT((sampleEnd - header - blockCells) / SurfelGiLookup::SampleStride,
            scene.Samples().size());
    }
    const auto flatten = [](const auto& cell, const auto& dimensions, std::size_t start) {
        return start + cell[0] +
            dimensions[0] * (cell[1] + dimensions[1] * cell[2]);
    };
    const auto compareRecords = [](const auto& reference, std::size_t referenceBegin,
                                   const auto& block, std::size_t blockBegin,
                                   std::size_t count, std::size_t stride) {
        for (std::size_t record = 0; record < count; ++record)
        {
            const auto expected = static_cast<std::size_t>(reference.at(referenceBegin + record)[0]);
            const auto actual = static_cast<std::size_t>(block.at(blockBegin + record)[0]);
            for (std::size_t field = 0; field < stride; ++field)
                EXPECT_EQ(block.at(actual + field), reference.at(expected + field));
        }
    };
    std::array<bool, SurfelGiLookup::MaxBlocks> hasCrossSeamSample{};
    const auto& dimensions = grid.dimensions;
    for (std::size_t depth = 0; depth < dimensions[2]; ++depth)
        for (std::size_t row = 0; row < dimensions[1]; ++row)
            for (std::size_t column = 0; column < dimensions[0]; ++column)
            {
                const std::array<std::size_t, 3> cell{column, row, depth};
                const auto blockId = grid.BlockForCell(cell);
                const auto [first, end] = grid.Block(blockId);
                auto localCell = cell;
                auto localDimensions = dimensions;
                for (std::size_t axis = 0; axis < cell.size(); ++axis)
                {
                    ASSERT_GE(cell[axis], first[axis]);
                    ASSERT_LT(cell[axis], end[axis]);
                    localCell[axis] -= first[axis];
                    localDimensions[axis] = end[axis] - first[axis];
                }
                const auto& block = blocks[blockId].texels;
                const auto reference = full.texels.at(flatten(cell, dimensions, SurfelGiLookup::HeaderSize));
                const auto actual = block.at(flatten(localCell, localDimensions, header));
                ASSERT_EQ(actual[1], reference[1]);
                ASSERT_EQ(actual[3], reference[3]);
                compareRecords(full.texels, reference[0], block, actual[0], actual[1], SurfelGiLookup::SampleStride);
                compareRecords(full.texels, reference[2], block, actual[2], actual[3], 3);
                for (std::size_t candidate = 0; candidate < static_cast<std::size_t>(actual[1]); ++candidate)
                {
                    const auto& sample = block.at(static_cast<std::size_t>(
                        block.at(static_cast<std::size_t>(actual[0]) + candidate)[0]));
                    hasCrossSeamSample[blockId] |= grid.FirstBlock({sample[0], sample[1], sample[2]}) != blockId;
                }
            }
    EXPECT_TRUE(hasCrossSeamSample[0]);
    EXPECT_TRUE(hasCrossSeamSample[1]);
}

TEST(SurfelGiProbe, AuthoredRoomKeepsOffscreenBounceAndBlocksTransfer)
{
    const std::filesystem::path resourceRoot = ReadJson("config/config.json")
        .at("resourcePath").get<std::string>();
    const auto scenePath = resourceRoot / "Maps/SC_surfel_gi_probe/SC_surfel_gi_probe.json";
    if (!std::filesystem::exists(scenePath))
        GTEST_SKIP() << "Surfel GI probe requires the paired resources checkout";
    const Json scene = ReadJson(scenePath);
    const auto& objects = scene.at("objects");
    const auto& room = Find(objects, "name", "ProbeRoom");
    ASSERT_EQ(room.at("position"), Json::array({0, 0, 0}));
    ASSERT_EQ(room.at("rotation"), Json::array({0, 0, 0}));
    ASSERT_EQ(room.at("scale"), Json::array({1, 1, 1}));
    const Json meshAsset = ReadJson(resourceRoot / room.at("modelPath").get<std::string>());
    const std::string meshSource = meshAsset.at("modelDataPath");
    const auto imported = AssimpSourceAdapter{}.ReadSource(
        (resourceRoot / meshSource).string(), meshSource, {});
    std::vector<std::shared_ptr<const Mesh>> meshes;
    std::vector<MeshInstance> instances;
    std::vector<MeshInstance> unoccludedInstances;
    std::size_t floorInstance = imported.sections.size();
    std::size_t redInstance = imported.sections.size();
    for (const auto& section : imported.sections)
    {
        const auto& slot = Find(meshAsset.at("materialSlots"), "name", section.materialSlotName);
        const Json material = ReadJson(resourceRoot / slot.at("materialInstancePath").get<std::string>());
        ASSERT_EQ(material.at("material"), "shader/glsl/M_sharedLambert.json");
        meshes.push_back(VL::BuildOfflineMesh(section));
        auto instance = VL::BuildOfflineInstance(*meshes.back(), Eigen::Matrix4f::Identity(), SurfaceModel::Lambert);
        instance.baseColor = ToVector(material.at("parameters").at("u_baseColor"));
        if (section.materialSlotName == "WhiteFloor")
            floorInstance = instances.size();
        if (section.materialSlotName == "RedWall")
            redInstance = instances.size();
        instances.push_back(instance);
        if (section.materialSlotName != "BlackOccluder")
            unoccludedInstances.push_back(instance);
    }
    ASSERT_LT(floorInstance, instances.size());
    ASSERT_LT(redInstance, instances.size());

    const auto& light = Find(objects, "name", "ProbeLight");
    const Vec3 rotation = ToVector(light.at("rotation"));
    const Eigen::Vector3f direction = CommonFunction::RotationToQuat(
        Eigen::Vector3f(rotation.x, rotation.y, rotation.z)) * Eigen::Vector3f::UnitZ();
    const Vec3 toLight{direction.x(), direction.y(), direction.z()};
    const Vec3 irradiance = ToVector(light.at("color")) * light.at("intensity").get<double>();
    const auto cache = BakeSurfelGi(instances, toLight);
    const auto lookup = PackSurfelGiLookup(cache);
    ASSERT_EQ(lookup.texels.size() % SurfelGiLookup::Width, 0u);
    ASSERT_GT(lookup.texels.size(), cache.Samples().size() * SurfelGiLookup::SampleStride);
    EXPECT_FLOAT_EQ(lookup.texels[0][3], SurfelGiLookup::Signature);
    const auto prepared = PrepareSurfelGiScene(instances, toLight);
    ExpectBlocksMatchFullLookup(prepared, lookup);
    ExpectBlocksMatchFullLookup(prepared, lookup, SurfelGiZonePlanes{55, 149, 60});
    const auto zonedGrid = SplitSurfelGiLookupGrid(prepared, SurfelGiZonePlanes{55, 149, 60});
    SurfelGiReceiverCache receiverCache(prepared.Samples().size());
    std::size_t coarseCount = 0;
    std::size_t fullCount = 0;
    for (const bool coarse : {true, false})
        for (uint32_t block = 0; block < zonedGrid.BlockCount(); ++block)
        {
            const auto receivers = SelectSurfelGiReceivers(prepared, zonedGrid, block, coarse);
            (coarse ? coarseCount : fullCount) += receivers.size();
            for (const auto index : receivers)
            {
                if (!receiverCache[index])
                    receiverCache[index] = prepared.BakeReceiver(index, {});
            }
            const auto packed = PackSurfelGiLookupBlock(prepared, zonedGrid, block, {},
                SurfelGiVisibilityPayload::DirectionalClearance, true, coarse, &receiverCache);
            const auto reference = PackSurfelGiLookupBlock(prepared, zonedGrid, block, {},
                SurfelGiVisibilityPayload::DirectionalClearance, true, coarse);
            EXPECT_EQ(packed.texels, reference.texels);
        }
    EXPECT_GT(coarseCount, 0u);
    EXPECT_LT(coarseCount, fullCount);
    EXPECT_THROW(SplitSurfelGiLookupGrid(prepared, SurfelGiZonePlanes{90, 92, 60}), std::invalid_argument);
    const auto lighting = cache.Relight(irradiance);
    const auto nearIndex = FindSample(cache, floorInstance, {0, 0, 65});
    const auto farIndex = FindSample(cache, floorInstance, {0, 0, 260});
    ASSERT_LT(nearIndex, cache.Samples().size());
    ASSERT_LT(farIndex, cache.Samples().size());
    const auto& nearSample = cache.Samples()[nearIndex];
    const auto& farSample = cache.Samples()[farIndex];
    ASSERT_LT(length(nearSample.positionCm - Vec3{0, 0, 65}), 30);
    ASSERT_LT(length(farSample.positionCm - Vec3{0, 0, 260}), 30);
    const Vec3 nearIndirect = lighting.indirectIrradiance[nearIndex];
    const auto cellsX = static_cast<std::size_t>(lookup.texels[2][0]);
    const auto cellsY = static_cast<std::size_t>(lookup.texels[2][1]);
    const auto cellsZ = static_cast<std::size_t>(lookup.texels[2][2]);
    const auto unitIndex = SurfelGiLookup::HeaderSize + cellsX * cellsY * cellsZ +
        nearIndex * SurfelGiLookup::SampleStride + 2;
    ASSERT_LT(unitIndex, lookup.texels.size());
    EXPECT_NEAR(lookup.texels[unitIndex][0] * irradiance.x, nearIndirect.x, 1e-5);
    EXPECT_GT(nearIndirect.x, 10);
    EXPECT_GT(nearIndirect.x, 10 * nearIndirect.y);
    EXPECT_NEAR(lighting.indirectIrradiance[farIndex].x, 0, 1e-9);
    EXPECT_GT(lighting.directRadiance[farIndex].x, 0);

    const auto unoccluded = BakeSurfelGi(unoccludedInstances, toLight);
    const auto control = unoccluded.Relight(irradiance);
    const auto samePosition = std::find_if(unoccluded.Samples().begin(), unoccluded.Samples().end(),
        [&](const SurfelGiSample& sample) {
            return length(sample.positionCm - farSample.positionCm) < 1e-9;
        });
    ASSERT_NE(samePosition, unoccluded.Samples().end());
    const double farWithoutWall = control.indirectIrradiance[static_cast<std::size_t>(
        samePosition - unoccluded.Samples().begin())].x;
    EXPECT_GT(farWithoutWall, 1);

    const auto& camera = Find(objects, "name", "ProbeCamera");
    const Vec3 originalPosition = ToVector(camera.at("position"));
    const Vec3 originalForward = normalize(ToVector(camera.at("look_at")) - originalPosition);
    const double originalFov = camera.at("fov");
    const Vec3 movedPosition = nearSample.positionCm + Vec3{0, 65, 0};
    const Vec3 movedForward{0, -1, 0};
    EXPECT_TRUE(InsideFrustum(nearSample.positionCm, originalPosition, originalForward, originalFov));
    EXPECT_TRUE(InsideFrustum(nearSample.positionCm, movedPosition, movedForward, 48));
    bool sawRedWall = false;
    for (const auto& sample : cache.Samples())
        if (sample.instanceIndex == redInstance)
        {
            sawRedWall |= InsideFrustum(sample.positionCm, originalPosition, originalForward, originalFov);
            EXPECT_FALSE(InsideFrustum(sample.positionCm, movedPosition, movedForward, 48));
        }
    EXPECT_TRUE(sawRedWall);
    EXPECT_DOUBLE_EQ(cache.Relight(irradiance).indirectIrradiance[nearIndex].x, nearIndirect.x);
    EXPECT_DOUBLE_EQ(cache.Relight(irradiance * 0.5).indirectIrradiance[nearIndex].x, nearIndirect.x * 0.5);
    EXPECT_DOUBLE_EQ(cache.Relight({}).indirectIrradiance[nearIndex].x, 0);
    EXPECT_DOUBLE_EQ(cache.Relight({0, irradiance.y, irradiance.z}).indirectIrradiance[nearIndex].x, 0);
    RecordProperty("surfels", std::to_string(cache.Samples().size()));
    RecordProperty("links", std::to_string(cache.Links().size()));
    RecordProperty("gpu_lookup_texels", std::to_string(lookup.texels.size()));
    RecordProperty("near_red_irradiance", std::to_string(nearIndirect.x));
    RecordProperty("far_red_irradiance", std::to_string(lighting.indirectIrradiance[farIndex].x));
    RecordProperty("far_red_without_wall", std::to_string(farWithoutWall));
}

TEST(SurfelGiProbe, EmissiveOnlyRoomLightsThroughDoorButNotThroughWall)
{
    const std::filesystem::path resourceRoot = ReadJson("config/config.json")
        .at("resourcePath").get<std::string>();
    constexpr auto scenePath = "Maps/SC_surfel_emissive_probe/SC_surfel_emissive_probe.json";
    if (!std::filesystem::exists(resourceRoot / scenePath))
        GTEST_SKIP() << "Emissive probe requires the paired resources checkout";

    const Json scene = ReadJson(resourceRoot / scenePath);
    const auto& room = Find(scene.at("objects"), "name", "ProbeRoom");
    ASSERT_EQ(room.at("position"), Json::array({0, 0, 0}));
    ASSERT_EQ(room.at("rotation"), Json::array({0, 0, 0}));
    ASSERT_EQ(room.at("scale"), Json::array({1, 1, 1}));
    ASSERT_TRUE(std::none_of(scene.at("objects").begin(), scene.at("objects").end(),
        [](const Json& node) { return node.at("type") == "directionalLight"; }));

    const Json meshAsset = ReadJson(resourceRoot / room.at("modelPath").get<std::string>());
    const std::string meshSource = meshAsset.at("modelDataPath");
    auto imported = std::make_shared<MeshAssetImportResult>();
    imported->buildPlan.assetType = "mesh";
    imported->modelResource = AssimpSourceAdapter{}.ReadSource(
        (resourceRoot / meshSource).string(), meshSource, {});
    const auto& slots = meshAsset.at("materialSlots");
    const auto& sourceSlots = imported->modelResource.sourceMaterialSlotNames;
    ASSERT_EQ(slots.size(), sourceSlots.size());
    for (std::size_t slotIndex = 0; slotIndex < sourceSlots.size(); ++slotIndex)
        ASSERT_EQ(slots.at(slotIndex).at("name"), sourceSlots[slotIndex]);
    VL::OfflineWorldAssets assets;
    assets.worldGeneration = 1;
    assets.scenePath = scenePath;
    VL::WorldSnapshot snapshot;
    snapshot.worldGeneration = 1;
    snapshot.environment.type = VL::EnvironmentType::None;
    std::size_t floorInstance = imported->modelResource.sections.size();
    for (std::size_t index = 0; index < imported->modelResource.sections.size(); ++index)
    {
        const auto& section = imported->modelResource.sections[index];
        const auto& slot = Find(slots, "name", section.materialSlotName);
        const std::string materialPath = slot.at("materialInstancePath");
        Json material = ReadJson(resourceRoot / materialPath);
        const Json definition = ReadJson(material.at("material").get<std::string>());
        for (const char* field : {"renderStates", "macros", "textures", "offlineModel"})
            if (definition.contains(field))
                material[field] = definition.at(field);
        assets.effectiveMaterialInstances.insert_or_assign(materialPath, std::move(material));
        const std::string sectionKey = std::to_string(index);
        assets.sections.emplace(sectionKey, VL::OfflineWorldAssets::Section{imported, index});
        auto& draw = snapshot.meshDraws.emplace_back();
        draw.mesh.key = sectionKey;
        draw.materialInstance.key = materialPath;
        if (section.materialSlotName == "Floor")
            floorInstance = index;
    }

    const auto input = VL::BuildSurfelGiSceneInput(snapshot, assets);
    ASSERT_TRUE(input.IsSuccess()) << input.Error().message;
    EXPECT_TRUE(VL::PreflightOfflineRenderInput(snapshot, assets, {1, 1, 1, 0, 1, 1}).IsFailure());
    const auto& geometry = input.Value().geometry.scene;
    const auto& emissions = input.Value().emissiveRadianceByInstance;
    ASSERT_LT(floorInstance, geometry.instances.size());
    ASSERT_FALSE(geometry.directionalLight);
    const auto cache = BakeSurfelGi(geometry.instances, {}, {}, emissions);
    const auto lighting = cache.Relight({});
    const auto dark = BakeSurfelGi(geometry.instances, {}).Relight({});
    const auto nearIndex = FindSample(cache, floorInstance, {0, 0, 65});
    const auto doorIndex = FindSample(cache, floorInstance, {0, 0, 230});
    const auto wallIndex = FindSample(cache, floorInstance, {115, 0, 230});
    ASSERT_LT(nearIndex, cache.Samples().size());
    ASSERT_LT(doorIndex, cache.Samples().size());
    ASSERT_LT(wallIndex, cache.Samples().size());
    EXPECT_GT(lighting.emissiveIrradiance[nearIndex].x, 40);
    EXPECT_GT(lighting.emissiveIrradiance[doorIndex].x, 5);
    EXPECT_DOUBLE_EQ(lighting.emissiveIrradiance[wallIndex].x, 0);
    EXPECT_DOUBLE_EQ(lighting.indirectIrradiance[doorIndex].x, 0);
    EXPECT_DOUBLE_EQ(dark.emissiveIrradiance[doorIndex].x, 0);

    const auto lookup = PackSurfelGiLookup(cache);
    ExpectBlocksMatchFullLookup(PrepareSurfelGiScene(geometry.instances, {}, {}, emissions), lookup);
    EXPECT_FLOAT_EQ(lookup.texels[0][0], 0);
    EXPECT_FLOAT_EQ(lookup.texels[2][3], 1);
    const auto sampleBase = SurfelGiLookup::HeaderSize +
        static_cast<std::size_t>(lookup.texels[2][0]) *
        static_cast<std::size_t>(lookup.texels[2][1]) *
        static_cast<std::size_t>(lookup.texels[2][2]);
    const auto emissionTexel = sampleBase + doorIndex * SurfelGiLookup::SampleStride + 3;
    ASSERT_LT(emissionTexel, lookup.texels.size());
    EXPECT_NEAR(lookup.texels[emissionTexel][0], lighting.emissiveIrradiance[doorIndex].x, 1e-5);
    const Vec3 movedPosition = cache.Samples()[nearIndex].positionCm + Vec3{0, 90, 0};
    for (const auto& sample : cache.Samples())
        if (sample.emissiveRadiance.x > 0)
            EXPECT_FALSE(InsideFrustum(sample.positionCm, movedPosition, {0, -1, 0}, 55));
    RecordProperty("door_emissive_irradiance", std::to_string(lighting.emissiveIrradiance[doorIndex].x));
    RecordProperty("wall_emissive_irradiance", std::to_string(lighting.emissiveIrradiance[wallIndex].x));
}

} // namespace
