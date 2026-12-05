#include <algorithm>
#include <fstream>

#include <gtest/gtest.h>

#include "render/postprocess/surfelGiUploadProgress.h"
#include "render/rendergraph/renderGraphCompiler.h"

namespace
{

nlohmann::json LoadGraph()
{
    std::ifstream input(std::string(VL_TEST_SOURCE_ROOT) + "/config/renderGraphConfig.json");
    return nlohmann::json::parse(input);
}

TEST(SurfelGiGraph, WorldBasisUsesAnExistingSamePassFallback)
{
    const auto result = VL::RenderGraphCompiler{}.Compile(LoadGraph());
    ASSERT_TRUE(result.IsSuccess()) << result.Error().message;
    const auto& passes = result.Value().passes;
    const auto deferred = std::find_if(passes.begin(), passes.end(),
        [](const auto& pass) { return pass.name == "deferredLighting"; });
    ASSERT_NE(deferred, passes.end());
    const auto& inputs = deferred->inputDescriptors;
    uint32_t binding = 17;
    for (const char* resource : {"surfelGiBasis", "surfelGiBasisUpper", "surfelGiBasisThird", "surfelGiBasisFourth"})
    {
        const auto basis = std::find_if(inputs.begin(), inputs.end(),
            [&](const auto& input) { return input.resource == resource; });
        ASSERT_NE(basis, inputs.end());
        EXPECT_EQ(basis->source, "worldTexture");
        EXPECT_EQ(basis->binding, binding++);
        EXPECT_EQ(basis->fallbackBinding, 2u);
    }
}

TEST(SurfelGiGraph, RejectsFallbackThatIsNotAnInputOfThePass)
{
    auto graph = LoadGraph();
    auto& passes = graph.at("passes");
    const auto deferred = std::find_if(passes.begin(), passes.end(),
        [](const auto& pass) { return pass.at("name") == "deferredLighting"; });
    ASSERT_NE(deferred, passes.end());
    auto& inputs = deferred->at("input");
    const auto basis = std::find_if(inputs.begin(), inputs.end(),
        [](const auto& input) { return input.at("resource") == "surfelGiBasis"; });
    ASSERT_NE(basis, inputs.end());
    (*basis)["fallbackResource"] = "gbufferMissing";
    const auto result = VL::RenderGraphCompiler{}.Compile(graph);
    ASSERT_TRUE(result.IsFailure());
    EXPECT_EQ(result.Error().code, "RenderGraphCompiler.InvalidInputFallback");
}

TEST(SurfelGiUpload, LimitsRowsAndOnlyPublishesAfterTheFinalFence)
{
    VL::SurfelGiUploadProgress progress{40};
    constexpr uint32_t rowBytes = 4096;

    EXPECT_EQ(progress.NextRows(0, rowBytes), 16u);
    EXPECT_EQ(progress.NextRows(1, rowBytes), 16u);
    progress.Confirm(16, 3);
    EXPECT_EQ(progress.NextRows(2, rowBytes), 0u);
    EXPECT_EQ(progress.NextRows(3, rowBytes), 16u);
    EXPECT_FALSE(progress.Ready(3));
    progress.Confirm(16, 5);
    EXPECT_EQ(progress.NextRows(5, rowBytes), 8u);
    progress.Confirm(8, 9);
    EXPECT_FALSE(progress.Ready(8));
    EXPECT_TRUE(progress.Ready(9));
    EXPECT_EQ(progress.NextRows(9, rowBytes), 0u);
}

}
