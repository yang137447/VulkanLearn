#include <gtest/gtest.h>

#include <stdexcept>

#include "core/surfelGiLookup.h"

namespace
{
using namespace VL::Offline;

Mesh MakeTriangle(double height, Vec3 authoredNormal)
{
    Mesh mesh;
    Triangle triangle{};
    triangle.vertices = {{{-1, -1, height}, {1, -1, height}, {0, 2, height}}};
    triangle.normals.fill(authoredNormal);
    mesh.triangles.push_back(triangle);
    return mesh;
}

TEST(SurfelGi, MatchesLambertAndSingleBounceTransport)
{
    const Mesh lower = MakeTriangle(0, {0, 0, 1});
    const Mesh upper = MakeTriangle(10, {0, 0, -1});
    const SurfelGiCache cache = BakeSurfelGi({{&lower}, {&upper}}, {1, 0, -1});
    ASSERT_EQ(cache.Samples().size(), 2u);
    ASSERT_EQ(cache.Links().size(), 2u);
    EXPECT_EQ(cache.Links()[0].emitter, 1u);
    EXPECT_EQ(cache.Links()[1].emitter, 0u);
    const auto lighting = cache.Relight({4, 2, 1});
    const double expectedRadiance = 2 / (std::sqrt(2.0) * kPi);
    const double expectedWeight = 3 / (100 + 3 / kPi);
    EXPECT_NEAR(lighting.directRadiance[0].x, 0, 1e-12);
    EXPECT_NEAR(lighting.directRadiance[1].x, expectedRadiance, 1e-12);
    EXPECT_NEAR(lighting.indirectIrradiance[0].x, expectedWeight * expectedRadiance, 1e-12);
    EXPECT_NEAR(lighting.indirectIrradiance[0].y, expectedWeight * expectedRadiance / 2, 1e-12);
    EXPECT_DOUBLE_EQ(lighting.indirectIrradiance[1].x, 0);
}

TEST(SurfelGi, ConservesTransformedAreaAndPreservesMirroredSurfaceSide)
{
    const Mesh mesh = MakeTriangle(0, {0, 0, 1});
    MeshInstance instance{&mesh};
    instance.localToWorld = {{{-2, 0, 0}, {0, 3, 0}, {0, 0, 1}}};
    instance.worldToLocal = {{{-0.5, 0, 0}, {0, 1.0 / 3.0, 0}, {0, 0, 1}}};
    const auto cache = BakeSurfelGi({instance}, {0, 0, 1}, {1, 100, 25, 4});
    ASSERT_EQ(cache.Samples().size(), 25u);
    double totalArea = 0;
    for (const auto& sample : cache.Samples())
    {
        totalArea += sample.areaCm2;
        EXPECT_DOUBLE_EQ(sample.normal.z, 1);
        EXPECT_DOUBLE_EQ(sample.visibleLightCosine, 1);
    }
    EXPECT_NEAR(totalArea, 18, 1e-12);
}

TEST(SurfelGi, SecondBounceUsesFirstBounceAtSourceWithoutFeedingBack)
{
    const Mesh intermediate = MakeTriangle(0, {0, 0, 1});
    const Mesh receiver = MakeTriangle(10, {0, 0, -1});
    const Mesh blocker = MakeTriangle(5, {0, 0, 1});
    const std::vector<Vec3> emission{{}, {200, 10, 0}};
    const auto scene = PrepareSurfelGiScene({{&intermediate}, {&receiver}}, {1, 0, -1},
        {}, emission, {}, {SurfelGiRole::Source, SurfelGiRole::Receiver});
    const auto firstOnly = scene.BakeReceiver(1, {});
    const auto intermediateLight = scene.BakeReceiver(0, {});
    const auto second = scene.BakeWithSecondBounce();
    ASSERT_EQ(second.size(), 2u);
    const double transfer = 3 / (100 + 3 / kPi);
    const double reflection = scene.Samples()[0].reflectance.x / kPi;
    EXPECT_DOUBLE_EQ(firstOnly.directionalBasis.x, 0);
    EXPECT_DOUBLE_EQ(firstOnly.emissiveIrradiance.x, 0);
    EXPECT_GT(second[1].directionalBasis.x, 0);
    EXPECT_GT(second[1].emissiveIrradiance.x, 0);
    EXPECT_NEAR(second[1].directionalBasis.x, transfer * reflection * intermediateLight.directionalBasis.x, 1e-12);
    EXPECT_NEAR(second[1].emissiveIrradiance.x, transfer * reflection * intermediateLight.emissiveIrradiance.x, 1e-12);
    const auto closed = PrepareSurfelGiScene({{&intermediate}, {&receiver}, {&blocker}}, {1, 0, -1},
        {}, {{}, {200, 10, 0}, {}}, {}, {SurfelGiRole::Source, SurfelGiRole::Receiver, SurfelGiRole::Occluder});
    EXPECT_DOUBLE_EQ(closed.BakeWithSecondBounce()[1].emissiveIrradiance.x, 0);
}

TEST(SurfelGi, OccludesTheDirectionalLightEvenWithABlackBackFacingBlocker)
{
    const Mesh lower = MakeTriangle(0, {0, 0, 1});
    const Mesh blocker = MakeTriangle(1, {0, 0, 1});
    MeshInstance black{&blocker};
    black.baseColor = {};
    const auto open = BakeSurfelGi({{&lower}}, {0, 0, 1});
    const auto blocked = BakeSurfelGi({{&lower}, black}, {0, 0, 1});
    ASSERT_EQ(blocked.Samples().size(), 2u);
    EXPECT_DOUBLE_EQ(blocked.Samples()[0].visibleLightCosine, 0);
    EXPECT_DOUBLE_EQ(open.Samples()[0].visibleLightCosine, 1);
}

TEST(SurfelGi, RejectsOutOfBudgetAndInvalidInputs)
{
    const Mesh mesh = MakeTriangle(0, {0, 0, 1});
    EXPECT_THROW(BakeSurfelGi({{&mesh}}, {0, 0, 1}, {1, 100, 1, 4}), std::length_error);
    EXPECT_THROW(BakeSurfelGi({{&mesh}}, {}, {}, {{-1, 0, 0}}), std::invalid_argument);
    EXPECT_THROW(BakeSurfelGi({{&mesh}}, {}, {}, {{}, {}}), std::invalid_argument);
    const auto cache = BakeSurfelGi({{&mesh}}, {0, 0, 1});
    EXPECT_THROW(cache.Relight({-1, 0, 0}), std::invalid_argument);
}

TEST(SurfelGi, LongestEdgeRefinementCoversSkinnyReceiversAndPreservesArea)
{
    Mesh needle = MakeTriangle(0, {0, 0, 1});
    needle.triangles[0].vertices = {{{0, 0, 0}, {300, 0, 0}, {0, 1, 0}}};
    const Mesh source = MakeTriangle(1, {0, 0, -1});
    const std::vector<MeshInstance> instances{{&needle}, {&source}};
    const std::vector<SurfelGiRole> roles{SurfelGiRole::Receiver, SurfelGiRole::Source};
    SurfelGiSettings settings;
    const auto baseline = PrepareSurfelGiScene(instances, {}, settings, {}, {}, roles);
    settings.maxReceiverEdgeCm = 54;
    const auto refined = PrepareSurfelGiScene(instances, {}, settings, {}, {}, roles);
    ASSERT_EQ(baseline.Samples().size(), 2u);
    ASSERT_GT(refined.Samples().size(), 2u);
    EXPECT_GT(length(baseline.Samples().front().positionCm - Vec3{300, 0, 0}), SurfelGiLookup::RadiusCm);
    double area = 0.0;
    std::size_t sourceCount = 0;
    for (const auto& sample : refined.Samples())
        if (sample.receivesLookup)
            area += sample.areaCm2;
        else
        {
            ++sourceCount;
            EXPECT_DOUBLE_EQ(length(sample.positionCm - baseline.Samples().back().positionCm), 0);
        }
    EXPECT_EQ(sourceCount, 1u);
    EXPECT_NEAR(area, 150, 1e-12);
    for (uint32_t cm = 0; cm <= 300; ++cm)
        EXPECT_TRUE(std::any_of(refined.Samples().begin(), refined.Samples().end(), [&](const auto& sample) {
            return sample.receivesLookup && length(sample.positionCm - Vec3{double(cm), 0, 0}) <= 36.0;
        })) << cm;
    settings.maxSurfels = 2;
    EXPECT_THROW(PrepareSurfelGiScene(instances, {}, settings, {}, {}, roles), std::length_error);
}

TEST(SurfelGi, ProxyRolesKeepSourceAndBlockerOutOfTheReceiverLookup)
{
    const Mesh floor = MakeTriangle(0, {0, 0, 1});
    const Mesh source = MakeTriangle(10, {0, 0, -1});
    const Mesh blocker = MakeTriangle(5, {0, 0, 1});
    const auto open = PrepareSurfelGiScene({{&floor}, {&source}}, {1, 0, -1}, {}, {}, {},
        {SurfelGiRole::Receiver, SurfelGiRole::Source});
    const auto closed = PrepareSurfelGiScene({{&floor}, {&source}, {&blocker}}, {1, 0, -1}, {}, {}, {},
        {SurfelGiRole::Receiver, SurfelGiRole::Source, SurfelGiRole::Occluder});
    ASSERT_EQ(closed.Samples().size(), 2u);
    EXPECT_TRUE(closed.Samples()[0].receivesLookup);
    EXPECT_FALSE(closed.Samples()[1].receivesLookup);
    EXPECT_EQ(closed.Occluders().size(), 3u);
    EXPECT_GT(open.BakeReceiver(0, {}).directionalBasis.x, 0);
    EXPECT_DOUBLE_EQ(closed.BakeReceiver(0, {}).directionalBasis.x, 0);
    EXPECT_GT(closed.BakeReceiver(0, {}, SurfelGiTransport::IgnoreLinkOcclusion).directionalBasis.x, 0);
    EXPECT_THROW(PrepareSurfelGiScene({{&floor}, {&source}}, {}, {}, {}, {},
        {SurfelGiRole::Receiver}), std::invalid_argument);
    const auto grid = SplitSurfelGiLookupGrid(open);
    ASSERT_EQ(grid.BlockCount(), 1u);
    const auto lookup = PackSurfelGiLookupBlock(open, grid, 0);
    EXPECT_FLOAT_EQ(lookup.texels.at(SurfelGiLookup::HeaderSize)[1], 1);
    const auto sampleRef = static_cast<std::size_t>(lookup.texels.at(SurfelGiLookup::HeaderSize)[0]);
    const auto sample = static_cast<std::size_t>(lookup.texels.at(sampleRef)[0]);
    EXPECT_FLOAT_EQ(lookup.texels.at(sample)[2], 0);
}

TEST(SurfelGi, ReservedReceiverActivatesOnceWithoutChangingFrozenTransport)
{
    const Mesh floor = MakeTriangle(0, {0, 0, 1});
    const Mesh source = MakeTriangle(10, {0, 0, -1});
    auto scene = PrepareSurfelGiScene({{&floor}, {&source}}, {1, 0, -1}, {}, {}, {},
        {SurfelGiRole::Receiver, SurfelGiRole::ReservedReceiver});
    const auto grid = SplitSurfelGiLookupGrid(scene);
    EXPECT_EQ(SelectSurfelGiReceivers(scene, grid, 0, false).size(), 1u);
    const auto before = scene.BakeReceiver(0, {});
    EXPECT_GT(before.directionalBasis.x, 0);
    EXPECT_FALSE(scene.ActivateReservedReceiver(0));
    EXPECT_TRUE(scene.ActivateReservedReceiver(1));
    EXPECT_FALSE(scene.ActivateReservedReceiver(1));
    EXPECT_EQ(SelectSurfelGiReceivers(scene, grid, 0, false).size(), 2u);
    EXPECT_DOUBLE_EQ(scene.BakeReceiver(0, {}).directionalBasis.x, before.directionalBasis.x);
}

TEST(SurfelGi, GeneratedReceiverUsesFrozenTransportAndIsNotASource)
{
    const Mesh floor = MakeTriangle(0, {0, 0, 1});
    const Mesh source = MakeTriangle(10, {0, 0, -1});
    auto scene = PrepareSurfelGiScene({{&floor}, {&source}}, {1, 0, -1});
    const auto before = scene.BakeReceiver(0, {});
    const auto position = scene.Samples()[0].positionCm;
    EXPECT_FALSE(scene.AppendGeneratedReceiver(position, {}));
    ASSERT_TRUE(scene.AppendGeneratedReceiver(position, {0, 0, 1}));
    EXPECT_EQ(scene.Occluders().size(), 2u);
    EXPECT_TRUE(scene.Samples().back().generatedReceiver);
    EXPECT_FALSE(scene.Samples().back().reservedReceiver);
    EXPECT_DOUBLE_EQ(scene.BakeReceiver(2, {}).directionalBasis.x, before.directionalBasis.x);
    EXPECT_DOUBLE_EQ(scene.BakeReceiver(0, {}).directionalBasis.x, before.directionalBasis.x);
    EXPECT_FALSE(scene.RetireGeneratedReceiver(0));
    EXPECT_TRUE(scene.RetireGeneratedReceiver(2));
    EXPECT_FALSE(scene.RetireGeneratedReceiver(2));
    EXPECT_FALSE(scene.Samples()[2].receivesLookup);
    ASSERT_TRUE(scene.ReuseGeneratedReceiver(2, position, {0, 0, 1}));
    EXPECT_FALSE(scene.ReuseGeneratedReceiver(2, position, {0, 0, 1}));
    EXPECT_EQ(scene.Samples().size(), 3u);
    EXPECT_DOUBLE_EQ(scene.BakeReceiver(2, {}).directionalBasis.x, before.directionalBasis.x);
    EXPECT_DOUBLE_EQ(scene.BakeReceiver(0, {}).directionalBasis.x, before.directionalBasis.x);
}

TEST(SurfelGi, SunOcclusionControlRetainsTransportButUnshadowsSources)
{
    const Mesh source = MakeTriangle(0, {0, 0, 1});
    const Mesh receiver = MakeTriangle(10, {0, 0, -1});
    const auto scene = PrepareSurfelGiScene({{&source}, {&receiver}}, {0, 0, 1});
    EXPECT_DOUBLE_EQ(scene.BakeReceiver(1, {}).directionalBasis.x, 0);
    EXPECT_DOUBLE_EQ(scene.BakeReceiver(1, {}, SurfelGiTransport::IgnoreLinkOcclusion).directionalBasis.x, 0);
    EXPECT_GT(scene.BakeReceiver(1, {}, SurfelGiTransport::IgnoreSunOcclusion).directionalBasis.x, 0);
}

TEST(SurfelGi, EmissiveTransportIsOneSidedAndIndependentOfDirectionalIntensity)
{
    const Mesh lower = MakeTriangle(0, {0, 0, 1});
    const Mesh lamp = MakeTriangle(10, {0, 0, -1});
    const std::vector<Vec3> emission{{}, {200, 10, 0}};
    const auto sourceOnly = BakeSurfelGi({{&lower}, {&lamp}}, {}, {}, emission);
    const auto mixed = BakeSurfelGi({{&lower}, {&lamp}}, {1, 0, -1}, {}, emission);
    const auto off = mixed.Relight({});
    const auto on = mixed.Relight({800, 400, 100});
    const double expected = 200 * 3 / (100 + 3 / kPi);
    EXPECT_NEAR(sourceOnly.Relight({}).emissiveIrradiance[0].x, expected, 1e-12);
    EXPECT_DOUBLE_EQ(off.emissiveIrradiance[0].x, on.emissiveIrradiance[0].x);
    EXPECT_DOUBLE_EQ(off.indirectIrradiance[0].x, 0);
    EXPECT_GT(on.indirectIrradiance[0].x, 0);
    EXPECT_DOUBLE_EQ(off.emissiveIrradiance[1].x, 0);
    const Mesh away = MakeTriangle(10, {0, 0, 1});
    const auto backFacing = BakeSurfelGi({{&lower}, {&away}}, {}, {}, emission);
    EXPECT_DOUBLE_EQ(backFacing.Relight({}).emissiveIrradiance[0].x, 0);
}

TEST(SurfelGi, SupersededRevisionCancelsBakeAndPacking)
{
    const Mesh mesh = MakeTriangle(0, {0, 0, 1});
    std::atomic<uint64_t> revision{1};
    const SurfelGiBakeCancellation token{&revision, 1};
    const auto cache = BakeSurfelGi({{&mesh}}, {0, 0, 1}, {}, {}, token);
    EXPECT_NO_THROW(PackSurfelGiLookup(cache, token));
    revision.store(2);
    EXPECT_THROW(BakeSurfelGi({{&mesh}}, {0, 0, 1}, {}, {}, token), std::runtime_error);
    EXPECT_THROW(PackSurfelGiLookup(cache, token), std::runtime_error);
}

TEST(SurfelGi, DirectionalDepthStoresNormalizedMomentsAndKeepsTheExactPayload)
{
    const Mesh floor = MakeTriangle(0, {0, 0, 1});
    Mesh ceiling;
    Triangle opaque{};
    opaque.vertices = {{{-70, -70, 10}, {70, -70, 10}, {0, 70, 10}}};
    ceiling.triangles.push_back(opaque);
    constexpr double extent = 2 * SurfelGiLookup::RadiusCm;
    const auto open = PrepareSurfelGiScene({{&floor}}, {});
    const auto covered = PrepareSurfelGiScene({{&floor}, {&ceiling}}, {}, {}, {}, {},
        {SurfelGiRole::Receiver, SurfelGiRole::Occluder});
    const auto openDepth = open.BakeReceiverDepth(0, extent, {});
    const auto coveredDepth = covered.BakeReceiverDepth(0, extent, {});
    for (const auto& bin : openDepth.bins)
        EXPECT_EQ(bin, (std::array<float, 2>{1, 1}));
    for (const auto& bin : coveredDepth.bins)
    {
        EXPECT_GT(bin[0], 0);
        EXPECT_LE(bin[0], 1);
        EXPECT_GE(bin[1] + 1e-6f, bin[0] * bin[0]);
        EXPECT_LE(bin[1], bin[0]);
    }
    EXPECT_LT(coveredDepth.bins.back()[0], 0.2f);
    EXPECT_GT(coveredDepth.bins.back()[1], coveredDepth.bins.back()[0] * coveredDepth.bins.back()[0]);

    const auto grid = SplitSurfelGiLookupGrid(open);
    ASSERT_EQ(grid.BlockCount(), 1u);
    const auto exact = PackSurfelGiLookupBlock(open, grid, 0);
    const auto packed = PackSurfelGiLookupBlock(open, grid, 0, {}, SurfelGiVisibilityPayload::DepthMoments);
    const auto sample = SurfelGiLookup::HeaderSize + 1;
    EXPECT_EQ(exact.texels[sample], packed.texels[sample]);
    EXPECT_EQ(exact.texels[sample + 2], packed.texels[sample + 2]);
    EXPECT_EQ(exact.texels[sample + 3], packed.texels[sample + 3]);
    EXPECT_FLOAT_EQ(exact.texels[sample + 1][3], 0);
    const auto offset = static_cast<std::size_t>(packed.texels[sample + 1][3]);
    ASSERT_EQ(offset, sample + SurfelGiLookup::SampleStride);
    for (std::size_t texel = 0; texel < SurfelGiLookup::DepthMomentTexels; ++texel)
        EXPECT_EQ(packed.texels.at(offset + texel), (SurfelGiLookup::Texel{1, 1, 1, 1}));
}

TEST(SurfelGi, DirectionalClearanceStopsBeforePossibleBlockersAndRespectsTheQuerySlab)
{
    const Mesh floor = MakeTriangle(0, {0, 0, 1});
    Mesh wall;
    Triangle opaque{};
    opaque.vertices = {{{8, -4, -4}, {8, 4, -4}, {8, 0, 4}}};
    wall.triangles.push_back(opaque);
    const auto scene = PrepareSurfelGiScene({{&floor}, {&wall}}, {}, {}, {}, {},
        {SurfelGiRole::Receiver, SurfelGiRole::Occluder});
    const auto grid = SplitSurfelGiLookupGrid(scene);
    ASSERT_EQ(grid.BlockCount(), 1u);
    const auto lookup = PackSurfelGiLookupBlock(scene, grid, 0, {}, SurfelGiVisibilityPayload::DirectionalClearance);
    const auto sample = SurfelGiLookup::HeaderSize + 1;
    ASSERT_LT(lookup.texels.at(sample + 1)[3], 0);
    const auto depth = static_cast<std::size_t>(-lookup.texels.at(sample + 1)[3]);
    ASSERT_EQ(depth, sample + SurfelGiLookup::SampleStride);
    const auto occluderReference = static_cast<std::size_t>(lookup.texels.at(SurfelGiLookup::HeaderSize)[2]);
    EXPECT_FLOAT_EQ(lookup.texels.at(occluderReference)[0], static_cast<float>(depth + 1));
    const auto& clearance = lookup.texels.at(depth);
    constexpr float radiusSquared = SurfelGiLookup::RadiusCm * SurfelGiLookup::RadiusCm;
    EXPECT_GT(clearance[0], 60);
    EXPECT_LT(clearance[0], 64);
    EXPECT_FLOAT_EQ(clearance[0], clearance[3]);
    EXPECT_FLOAT_EQ(clearance[1], radiusSquared);
    EXPECT_FLOAT_EQ(clearance[2], radiusSquared);

    const auto optedIn = PackSurfelGiLookupBlock(
        scene, grid, 0, {}, SurfelGiVisibilityPayload::DirectionalClearance, true);
    const auto exact = PackSurfelGiLookupBlock(scene, grid, 0, {}, SurfelGiVisibilityPayload::Exact, true);
    const auto moments = PackSurfelGiLookupBlock(scene, grid, 0, {}, SurfelGiVisibilityPayload::DepthMoments, true);
    EXPECT_FLOAT_EQ(lookup.texels.at(3)[2], 0);
    EXPECT_FLOAT_EQ(optedIn.texels.at(3)[2], 1);
    EXPECT_FLOAT_EQ(exact.texels.at(3)[2], 0);
    EXPECT_FLOAT_EQ(moments.texels.at(3)[2], 0);
}

} // namespace
