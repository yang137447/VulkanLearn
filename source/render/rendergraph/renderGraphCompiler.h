#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/runtimeResult.h"
#include "render/rendergraph/renderGraphPassType.h"

namespace VL
{

inline constexpr uint32_t SsrDepthMipCount = 4;

enum class CompiledRenderGraphAccessType
{
    Read,
    Write
};

enum class CompiledRenderGraphBarrierType
{
    AttachmentToShaderRead,
    ShaderReadToAttachment,
    // 同一 color attachment 被两个 pass 连续 LOAD/WRITE；需要 WAW + RAW
    // 可见性，layout 本身保持 ColorAttachmentOptimal。
    AttachmentToAttachment,
    // 资源第一次写入但 loadOp=LOAD；必须先从不存在的布局显式转入
    // depth/color attachment，否则 render pass 的 initialLayout 与真实布局不符。
    UndefinedToAttachment,
    ShaderReadToStorage,
    StorageToShaderRead
};

struct CompiledRenderGraphBarrier
{
    std::string resource;
    CompiledRenderGraphBarrierType type = CompiledRenderGraphBarrierType::AttachmentToShaderRead;
};

struct CompiledRenderGraphResourceAccess
{
    std::string passName;
    uint32_t passIndex = 0;
    CompiledRenderGraphAccessType accessType = CompiledRenderGraphAccessType::Read;
};

struct CompiledRenderGraphResource
{
    uint32_t ResolveWidth(uint32_t windowWidth) const;
    uint32_t ResolveHeight(uint32_t windowHeight) const;

    std::string name;
    std::string type = "texture2D";
    std::string format;
    std::vector<std::string> usage;
    // Fixed values come from widthSize/heightSize; scaled values come from
    // widthScale/heightScale and are resolved against the current window size
    // when RenderGraph creates swapchain-sized resources.
    bool hasFixedWidth = false;
    float widthValue = 1.0f;
    bool hasFixedHeight = false;
    float heightValue = 1.0f;
    uint32_t arrayLayers = 1;
    uint32_t mipLevels = 1;
    uint32_t extentAlignment = 1;
    // 颜色资源的清除值；默认保持旧的灰底 (0.2,0.2,0.2,1)。
    std::array<float, 4> clearColor = {0.2f, 0.2f, 0.2f, 1.0f};
    bool initializeShaderRead = false;
    bool isSwapchain = false;
    bool roundUpExtent = false;
    std::string historySource;
};

struct CompiledRenderGraphResourceUsagePlan
{
    std::string resource;
    std::vector<CompiledRenderGraphResourceAccess> accesses;
    int firstPassIndex = -1;
    int lastPassIndex = -1;
};

struct CompiledRenderGraphPassOutput
{
    std::string resource;
    uint32_t layer = 0;
    std::string loadOp = "clear";
    std::string storeOp = "store";
    // 只有带 stencil 分量的深度格式会使用这两个操作；颜色附件与
    // D32/D16 深度附件保持 dontCare。
    std::string stencilLoadOp = "dontCare";
    std::string stencilStoreOp = "dontCare";
};

struct CompiledRenderGraphPassInputDescriptor
{
    std::string resource;
    // renderGraph 读取图内 attachment；worldTexture 读取 candidate World-local texture。
    std::string source = "renderGraph";
    uint32_t binding = 0;
};

enum class CompiledDepthCompareOp
{
    Less,
    LessOrEqual,
    Equal,
    Greater,
    GreaterOrEqual,
    Always
};

enum class CompiledStencilCompareOp
{
    Never,
    Less,
    Equal,
    LessOrEqual,
    Greater,
    NotEqual,
    GreaterOrEqual,
    Always
};

enum class CompiledStencilOp
{
    Keep,
    Zero,
    Replace,
    IncrementAndClamp,
    DecrementAndClamp,
    Invert,
    IncrementAndWrap,
    DecrementAndWrap
};

struct CompiledGraphicsPipelineState
{
    bool useVertexInput = true;
    bool depthTestEnable = true;
    bool depthWriteEnable = true;
    CompiledDepthCompareOp depthCompareOp = CompiledDepthCompareOp::Less;
    // 旧 pass 默认关闭 stencil；只有显式声明 stencil 的 pass 才改变状态。
    bool stencilTestEnable = false;
    uint8_t stencilWriteMask = 0xFF;
    uint8_t stencilCompareMask = 0xFF;
    uint8_t stencilReference = 0;
    CompiledStencilCompareOp stencilCompareOp =
        CompiledStencilCompareOp::Always;
    CompiledStencilOp stencilFailOp = CompiledStencilOp::Keep;
    CompiledStencilOp stencilPassOp = CompiledStencilOp::Keep;
    CompiledStencilOp stencilDepthFailOp = CompiledStencilOp::Keep;
};

struct CompiledRenderGraphHistoryCopy
{
    std::string source;
    std::string destination;
    bool sourceIsAttachment = false;
};

struct CompiledRenderGraphPass
{
    std::string name;
    RenderGraphPassType type = RenderGraphPassType::Unknown;
    bool needMsaa = false;
    bool needCreateMaterial = false;
    bool outputsSwapchain = false;
    bool outputsDepth = false;
    uint32_t colorOutputCount = 0;
    std::string materialInstancePath;
    CompiledGraphicsPipelineState pipelineState;
    std::vector<std::string> inputResources;
    std::vector<CompiledRenderGraphPassInputDescriptor> inputDescriptors;
    std::vector<CompiledRenderGraphPassOutput> outputResources;
    std::vector<CompiledRenderGraphBarrier> barriersBeforePass;
    std::vector<CompiledRenderGraphHistoryCopy> historyCopies;
};

struct CompiledRenderGraph
{
    std::vector<CompiledRenderGraphResource> resources;
    std::vector<CompiledRenderGraphPass> passes;
    std::vector<std::string> passOrder;
    std::vector<CompiledRenderGraphResourceUsagePlan> resourceUsagePlans;
};

// Validates renderGraphConfig and produces a self-contained renderer-owned
// execution plan. V1 still allocates Vulkan objects in RenderGraph, but pass
// order, input/output resources, descriptor bindings, sizes, and attachment
// counts now come from this compiled view instead of ad hoc raw JSON reads.
class RenderGraphCompiler
{
public:
    RuntimeResult<CompiledRenderGraph> Compile(const nlohmann::json& renderGraphJson) const;
};

} // namespace VL
