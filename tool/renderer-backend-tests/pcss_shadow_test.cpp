#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>

#include <nlohmann/json.hpp>

#include "render/shadow/csmSettings.h"

namespace
{

std::string ReadSource(const std::string& relativePath)
{
    std::ifstream input(
        std::string(VL_TEST_SOURCE_ROOT) + "/" + relativePath);
    std::ostringstream stream;
    stream << input.rdbuf();
    return stream.str();
}

bool Contains(
    const std::string& source,
    const std::string& needle)
{
    return source.find(needle) != std::string::npos;
}

// 与 shader FilterShadowMapPcss 的 penumbra 半径公式逐项对应。
// 这个 CPU 镜像只验证“blocker 距离越远，过滤半径越大”的合同，
// 不替代 GLSL 编译或 Vulkan 采样验证。
float PcssPenumbraTexels(
    float receiverDepth,
    float blockerDepth,
    float worldPerNdcDepth,
    float tanHalfSourceAngle,
    float worldPerTexel,
    float searchRadiusTexels)
{
    const float penumbraWorld =
        std::max(receiverDepth - blockerDepth, 0.0f) *
        worldPerNdcDepth *
        tanHalfSourceAngle;
    return std::clamp(
        penumbraWorld / worldPerTexel,
        0.75f,
        searchRadiusTexels);
}

} // namespace

TEST(CsmPcssSettings, AcceptsSourceAngle)
{
    nlohmann::json light = nlohmann::json::object();
    light["shadow"] = {
        {"shadowSourceAngle", 2.5},
    };

    const auto result =
        VL::BuildDirectionalLightCsmSettings(
            light,
            4,
            "SC_pcss_test.json");
    ASSERT_TRUE(result.IsSuccess());
    EXPECT_FLOAT_EQ(result.Value().shadowSourceAngle, 2.5f);
}

TEST(CsmPcssSettings, RejectsOutOfRangeOrNonFiniteSourceAngle)
{
    const auto compile = [](const nlohmann::json& value) {
        nlohmann::json light = nlohmann::json::object();
        light["shadow"] = {
            {"shadowSourceAngle", value},
        };
        return VL::BuildDirectionalLightCsmSettings(
            light,
            4,
            "SC_pcss_test.json");
    };

    EXPECT_TRUE(compile(-0.1).IsFailure());
    EXPECT_TRUE(compile(8.1).IsFailure());
    EXPECT_TRUE(compile(
        std::numeric_limits<double>::quiet_NaN()).IsFailure());
    EXPECT_TRUE(compile(0.0).IsSuccess());
    EXPECT_TRUE(compile(8.0).IsSuccess());
}

TEST(CsmPcssSettings, FilteringDefaultsToPcssAndParsesPcf)
{
    EXPECT_EQ(
        VL::CsmSettings{}.shadowFiltering,
        VL::CsmShadowFiltering::Pcss);

    const auto compile = [](const nlohmann::json& value) {
        nlohmann::json light = nlohmann::json::object();
        light["shadow"] = {
            {"filtering", value},
        };
        return VL::BuildDirectionalLightCsmSettings(
            light,
            4,
            "SC_pcss_test.json");
    };

    const auto pcf = compile("pcf");
    ASSERT_TRUE(pcf.IsSuccess());
    EXPECT_EQ(
        pcf.Value().shadowFiltering,
        VL::CsmShadowFiltering::Pcf);

    const auto pcss = compile("pcss");
    ASSERT_TRUE(pcss.IsSuccess());
    EXPECT_EQ(
        pcss.Value().shadowFiltering,
        VL::CsmShadowFiltering::Pcss);

    EXPECT_TRUE(compile("soft").IsFailure());
    EXPECT_TRUE(compile(1).IsFailure());
}

TEST(CsmPcssMath, PenumbraGrowsAsBlockerMovesAwayFromReceiver)
{
    constexpr float pi = 3.14159265358979323846f;
    const float tanHalfSourceAngle =
        std::tan(2.0f * pi / 180.0f * 0.5f);
    const float contact = PcssPenumbraTexels(
        0.8f, 0.8f, 3000.0f, tanHalfSourceAngle, 1.5f, 24.0f);
    const float nearBlocker = PcssPenumbraTexels(
        0.8f, 0.7f, 3000.0f, tanHalfSourceAngle, 1.5f, 24.0f);
    const float farBlocker = PcssPenumbraTexels(
        0.8f, 0.3f, 3000.0f, tanHalfSourceAngle, 1.5f, 24.0f);

    EXPECT_FLOAT_EQ(contact, 0.75f);
    EXPECT_LT(contact, nearBlocker);
    EXPECT_LT(nearBlocker, farBlocker);
}

TEST(CsmPcssMath, PenumbraIsClampedToSearchRadius)
{
    constexpr float pi = 3.14159265358979323846f;
    const float tanHalfSourceAngle =
        std::tan(8.0f * pi / 180.0f * 0.5f);
    const float radius = PcssPenumbraTexels(
        1.0f, 0.1f, 30000.0f, tanHalfSourceAngle, 1.0f, 24.0f);

    EXPECT_FLOAT_EQ(radius, 24.0f);
}

TEST(CsmPcssShader, BlockerSearchReadsRawDepthAndUsesVariableRadius)
{
    const std::string filtering = ReadSource(
        "shader/glsl/common/shadowFiltering.glsl");
    ASSERT_FALSE(filtering.empty());
    EXPECT_TRUE(Contains(filtering, "sampler2DArray rawShadowMap"));
    EXPECT_TRUE(Contains(filtering, "SearchAverageBlockerDepth"));
    EXPECT_TRUE(Contains(filtering, "kPcssPoissonDisk"));
    EXPECT_TRUE(Contains(filtering, "penumbraTexels"));
    EXPECT_TRUE(Contains(filtering, "FilterShadowMapPcss"));

    const std::string csm = ReadSource(
        "shader/glsl/common/csmShadowSampling.glsl");
    ASSERT_FALSE(csm.empty());
    EXPECT_TRUE(Contains(csm, "shadowFilteringParameters.w"));
    EXPECT_TRUE(Contains(csm, "biasParameters.z"));
    EXPECT_TRUE(Contains(csm, "biasParameters.w"));
    EXPECT_TRUE(Contains(csm, "FilterShadowMapPcss"));

    const std::string deferredPass = ReadSource(
        "shader/glsl/pass/deferredLighting.frag");
    ASSERT_FALSE(deferredPass.empty());
    EXPECT_TRUE(Contains(deferredPass, "shadowMapRaw"));
}
