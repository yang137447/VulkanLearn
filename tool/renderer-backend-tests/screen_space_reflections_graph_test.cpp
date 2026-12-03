#include <algorithm>
#include <fstream>
#include <stdexcept>

#include <gtest/gtest.h>

#include "render/rendergraph/renderGraphCompiler.h"

namespace
{
nlohmann::json LoadGraph()
{
    std::ifstream input(std::string(VL_TEST_SOURCE_ROOT) + "/config/renderGraphConfig.json");
    return nlohmann::json::parse(input);
}

nlohmann::json& RequireNode(nlohmann::json& nodes, const std::string& name)
{
    for (auto& node : nodes)
        if (node.at("name") == name) return node;
    throw std::runtime_error("Missing render graph node: " + name);
}

void ExpectHistoryError(const nlohmann::json& config)
{
    const auto result = VL::RenderGraphCompiler{}.Compile(config);
    ASSERT_TRUE(result.IsFailure());
    EXPECT_EQ(result.Error().code, "RenderGraphCompiler.InvalidFrameHistory");
}
}

TEST(ScreenSpaceReflectionsGraph, ReadsThenCapturesOpaqueInputsBeforeGlass)
{
    const auto result = VL::RenderGraphCompiler{}.Compile(LoadGraph());
    ASSERT_TRUE(result.IsSuccess()) << result.Error().message;
    const auto& graph = result.Value();
    const auto findPass = [&graph](const std::string& name)
    {
        return std::find_if(graph.passes.begin(), graph.passes.end(),
            [&name](const auto& pass) { return pass.name == name; });
    };
    const auto copy = findPass("ssrOpaqueColorPass");
    const auto ssr = findPass("screenSpaceReflections");
    const auto resolve = findPass("screenSpaceReflectionsResolve");
    const auto glassCopy = findPass("sceneColorCopyPass");
    ASSERT_NE(copy, graph.passes.end());
    ASSERT_NE(ssr, graph.passes.end());
    ASSERT_NE(resolve, graph.passes.end());
    ASSERT_NE(glassCopy, graph.passes.end());
    EXPECT_LT(findPass("forwardOpaque"), copy);
    EXPECT_LT(copy, ssr);
    EXPECT_LT(ssr, resolve);
    EXPECT_LT(resolve, glassCopy);
    EXPECT_LT(glassCopy, findPass("forwardTransparent"));
    ASSERT_EQ(ssr->historyCopies.size(), 2u);
    EXPECT_EQ(ssr->historyCopies[0].source, "ssrOpaqueColor");
    EXPECT_EQ(ssr->historyCopies[0].destination, "ssrHistoryColor");
    EXPECT_EQ(ssr->historyCopies[1].source, "sceneDepth");
    EXPECT_EQ(ssr->historyCopies[1].destination, "ssrHistoryDepth");
    EXPECT_FALSE(ssr->historyCopies[0].sourceIsAttachment);
    EXPECT_FALSE(ssr->historyCopies[1].sourceIsAttachment);
    ASSERT_EQ(resolve->historyCopies.size(), 2u);
    EXPECT_EQ(resolve->historyCopies[0].source, "ssrResolved");
    EXPECT_EQ(resolve->historyCopies[0].destination, "ssrHistoryReflection");
    EXPECT_TRUE(resolve->historyCopies[0].sourceIsAttachment);
    EXPECT_EQ(resolve->historyCopies[1].source, "ssrReceiver");
    EXPECT_EQ(resolve->historyCopies[1].destination, "ssrHistoryReceiver");
    EXPECT_FALSE(resolve->historyCopies[1].sourceIsAttachment);
    EXPECT_TRUE(std::any_of(resolve->barriersBeforePass.begin(), resolve->barriersBeforePass.end(),
        [](const auto& barrier)
        {
            return barrier.resource == "sceneColor" &&
                barrier.type == VL::CompiledRenderGraphBarrierType::ShaderReadToAttachment;
        }));
}

TEST(ScreenSpaceReflectionsGraph, RejectsHistoryWithIncompatibleExtentOrUsage)
{
    auto config = LoadGraph();
    RequireNode(config.at("resources"), "ssrHistoryColor")["widthScale"] = 0.5;
    ExpectHistoryError(config);

    config = LoadGraph();
    RequireNode(config.at("resources"), "ssrOpaqueColor")["usage"] = {"sampled", "colorAttachment"};
    ExpectHistoryError(config);
}

TEST(ScreenSpaceReflectionsGraph, RejectsMissingProducerAndSharedAttachment)
{
    auto config = LoadGraph();
    RequireNode(config.at("passes"), "ssrOpaqueColorPass").at("output").at(0)["storeOp"] = "dontCare";
    ExpectHistoryError(config);

    config = LoadGraph();
    RequireNode(config.at("passes"), "ssrOpaqueColorPass").at("output").at(0)["resource"] = "ssrHistoryColor";
    ExpectHistoryError(config);
}

TEST(ScreenSpaceReflectionsGraph, RejectsDiscardedTemporalReflectionSource)
{
    auto config = LoadGraph();
    auto& resolve = RequireNode(config.at("passes"), "screenSpaceReflectionsResolve");
    resolve.at("output").at(1)["storeOp"] = "dontCare";
    ExpectHistoryError(config);
}

TEST(ScreenSpaceReflectionsGraph, BuildsCurrentDepthBoundsBeforeTracing)
{
    const auto result = VL::RenderGraphCompiler{}.Compile(LoadGraph());
    ASSERT_TRUE(result.IsSuccess()) << result.Error().message;
    const auto& graph = result.Value();
    const auto pass = [&graph](const std::string& name)
    {
        return std::find_if(graph.passes.begin(), graph.passes.end(),
            [&name](const auto& entry) { return entry.name == name; });
    };
    const auto pyramid = pass("ssrDepthPyramid");
    const auto trace = pass("screenSpaceReflections");
    ASSERT_NE(pyramid, graph.passes.end());
    ASSERT_NE(trace, graph.passes.end());
    EXPECT_LT(pass("sky"), pyramid);
    EXPECT_LT(pyramid, trace);
    const auto hasBarrier = [](const auto& entry, const char* resource, auto type)
    {
        return std::any_of(entry.barriersBeforePass.begin(), entry.barriersBeforePass.end(),
            [resource, type](const auto& barrier) { return barrier.resource == resource && barrier.type == type; });
    };
    EXPECT_TRUE(hasBarrier(*pyramid, "sceneDepth", VL::CompiledRenderGraphBarrierType::AttachmentToShaderRead));
    EXPECT_TRUE(hasBarrier(*pyramid, "ssrDepthBounds", VL::CompiledRenderGraphBarrierType::ShaderReadToStorage));
    EXPECT_TRUE(hasBarrier(*trace, "ssrDepthBounds", VL::CompiledRenderGraphBarrierType::StorageToShaderRead));
}

TEST(ScreenSpaceReflectionsGraph, RejectsUnroundedOrStaleDepthPyramid)
{
    auto config = LoadGraph();
    RequireNode(config.at("resources"), "ssrDepthBounds")["roundUpExtent"] = false;
    const auto unrounded = VL::RenderGraphCompiler{}.Compile(config);
    ASSERT_TRUE(unrounded.IsFailure());
    EXPECT_EQ(unrounded.Error().code, "RenderGraphCompiler.InvalidSsrDepthPyramid");

    config = LoadGraph();
    auto& passes = config.at("passes");
    auto sky = std::find_if(passes.begin(), passes.end(),
        [](const auto& entry) { return entry.at("name") == "sky"; });
    auto pyramid = std::find_if(passes.begin(), passes.end(),
        [](const auto& entry) { return entry.at("name") == "ssrDepthPyramid"; });
    ASSERT_NE(sky, passes.end());
    ASSERT_NE(pyramid, passes.end());
    std::rotate(sky, sky + 1, pyramid + 1);
    const auto stale = VL::RenderGraphCompiler{}.Compile(config);
    ASSERT_TRUE(stale.IsFailure());
    EXPECT_EQ(stale.Error().code, "RenderGraphCompiler.InvalidSsrDepthPyramid");
}

TEST(ScreenSpaceReflectionsGraph, RequiresDepthAtlasConsumer)
{
    auto config = LoadGraph();
    auto& trace = RequireNode(config.at("passes"), "screenSpaceReflections");
    auto& inputs = trace.at("input");
    inputs.erase(std::find_if(inputs.begin(), inputs.end(),
        [](const auto& input) { return input.at("resource") == "ssrDepthBounds"; }));
    const auto result = VL::RenderGraphCompiler{}.Compile(config);
    ASSERT_TRUE(result.IsFailure());
    EXPECT_EQ(result.Error().code, "RenderGraphCompiler.InvalidSsrDepthPyramid");
}
