#pragma once

#include <array>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#include <vulkan/vulkan.hpp>
#include <nlohmann/json.hpp>

#include "render/backend/rendererDescriptorWriter.h"
#include "render/resource/terrainCompositedWorldBindings.h"
#include "render/backend/rendererDescriptorPlan.h"
#include "render/rendergraph/renderGraphCompiler.h"
#include "render/rhi/rhiResourceHandles.h"
#include "pipeline/passPipelineContractKey.h"

// RenderGraph-owned image resource. MSAA resources are currently modeled as an
// explicit source image plus a resolved image when a pass needs to read the
// result in a later pass; subpass attachment-only handoff can be optimized once
// the frame graph compiler owns those dependencies end to end.
struct RenderResource
{
    vk::ImageView GetShaderDescriptorView() const;
    vk::ImageView GetFramebufferAttachmentView(uint32_t layer = 0) const;

    std::string name;
    std::string type = "texture2D";
    VL::RHIImageHandle imageHandle;
    vk::Image image;
    vk::DeviceMemory memory;
    // Full-resource view used by shader descriptors. texture2DArray resources
    // expose all layers through this view.
    vk::ImageView imageView;
    VL::RHIImageViewHandle imageViewHandle;
    // Per-layer views used by framebuffer attachments. Single-layer resources
    // still keep layer 0 here so attachment binding is uniform.
    std::vector<vk::ImageView> imageViews;
    std::vector<VL::RHIImageViewHandle> imageViewHandles;
    vk::Format format;
    VL::RHISamplerHandle samplerHandle;
    vk::Sampler sampler;
    // PCSS blocker search 使用只读、nearest、clamp-to-edge 的原始深度采样器。
    // 它与 comparison sampler 共享同一张 image，不复制资源。
    VL::RHISamplerHandle rawSamplerHandle;
    vk::Sampler rawSampler;
    uint32_t width;
    uint32_t height;
    uint32_t arrayLayers = 1;
    std::array<float, 4> clearColor = {0.2f, 0.2f, 0.2f, 1.0f};
    bool isFrameHistory = false;
};

class MaterialInstance;
class PipelineFactory;
namespace VL
{
class RendererBackendVulkan;
class AutoExposureCompute;
class SsrDepthPyramid;
class VolumetricFogRenderer;
class LightCullingRenderer;
struct RendererDescriptorContext;
namespace Hair
{
class HairSimulationPass;
}
namespace Skinning
{
class SkinDeformPass;
}

enum class RenderGraphReleaseMode
{
    // Used when the caller already waited for the GPU, such as shutdown or the
    // conservative swapchain resize path.
    Immediate,
    // Used by graph reload: old GPU objects stay alive until the submitted
    // frame epoch that may reference them has completed.
    Retire
};
}

struct Renderpass
{
    void Draw(vk::CommandBuffer& commandBuffer) const;

    void CreateUniformBuffers();
    void SetupDescriptors(
        const class RenderGraph& renderGraph,
        VL::RendererBackendVulkan& rendererBackend,
        const VL::RendererDescriptorContext& descriptorContext);
    void CreatePassDescriptorSetLayout(VL::RendererBackendVulkan& rendererBackend);
    void CreateDescriptorSets(VL::RendererBackendVulkan& rendererBackend);
    // pass 的 descriptor layout / pool / set 是不可拆分的所有权单元。
    // RenderInitialize 允许在上一轮中途失败后重跑；重跑前必须先释放旧一组，
    // 否则新 handle 覆盖旧值，Shutdown 只能释放最后一组，旧的一整批泄漏。
    void DestroyPassDescriptors(VL::RendererBackendVulkan& rendererBackend);
    void UpdateDescriptorSets(
        VL::RendererBackendVulkan& rendererBackend,
        const VL::RendererDescriptorContext& descriptorContext,
        const VL::RendererPassDescriptorPlan& descriptorPlan);

    const std::vector<std::vector<vk::DescriptorSet>>& GetDescriptorSets() const { return descriptorSets; }

    std::string name;
    VL::RenderGraphPassType type = VL::RenderGraphPassType::Unknown;
    uint32_t shadowCascadeIndex = 0;
    // LocalShadow pass 只写 localShadowMap 的一个数组层；该值同时是
    // RenderSystem 本帧选灯列表中的 lightIndex。
    uint32_t localShadowIndex = 0;
    VL::RHIRenderPassHandle renderPassHandle;
    vk::RenderPass renderPass;
    std::vector<vk::ClearValue> clearValues;
    std::vector<VL::RHIFramebufferHandle> framebufferHandles;
    std::vector<vk::Framebuffer> framebuffers;
    // 与游戏 render pass 管线兼容，仅替换 swapChain 附件；离屏输出最终停在
    // ColorAttachmentOptimal，RT 在 UI 采样前负责转换为 ShaderReadOnlyOptimal。
    VL::RHIRenderPassHandle sceneViewportRenderPassHandle;
    vk::RenderPass sceneViewportRenderPass;
    std::vector<VL::RHIFramebufferHandle> sceneViewportFramebufferHandles;
    std::vector<vk::Framebuffer> sceneViewportFramebuffers;
    uint32_t width;
    uint32_t height;
    PassPipelineContractKey pipelineContractKey;
    // pass 输入输出资源
    std::vector<std::string> inputResources;
    std::vector<VL::CompiledRenderGraphPassInputDescriptor> inputDescriptorPlan;
    std::vector<std::string> outputResources;
    std::unordered_map<std::string, uint32_t> outputLayers;
    std::unordered_map<std::string, vk::AttachmentLoadOp> outputLoadOps;
    std::unordered_map<std::string, vk::AttachmentStoreOp> outputStoreOps;
    // 仅带 stencil 分量的深度资源使用；颜色附件保持 dontCare。
    std::unordered_map<std::string, vk::AttachmentLoadOp> outputStencilLoadOps;
    std::unordered_map<std::string, vk::AttachmentStoreOp> outputStencilStoreOps;
    // pass 输入描述符集, 统一使用Set3。inputDescriptorImageInfos 按 binding 下标保存，
    // binding 关系来自 CompiledRenderGraph，而不是运行时的输入数组顺序推断。
    vk::DescriptorPool descriptorPool;
    VL::RHIDescriptorPoolHandle descriptorPoolHandle;
    std::vector<std::vector<vk::DescriptorImageInfo>> inputDescriptorImageInfos;
    std::shared_ptr<const VL::WorldBindingRegistryLease> worldBindingRegistryLease;
    std::vector<VL::WorldBindingImageOwner> worldBindingImageOwners;
    std::vector<std::vector<vk::WriteDescriptorSet>> worldBindingWrites;
    VL::RHIDescriptorSetLayoutHandle emptyDescriptorSetLayoutHandle;
    vk::DescriptorSetLayout emptyDescriptorSetLayout;
    VL::RHIDescriptorSetLayoutHandle descriptorSetLayoutHandle;
    vk::DescriptorSetLayout descriptorSetLayout;
    std::vector<std::vector<VL::RHIDescriptorSetHandle>> descriptorSetHandles;
    std::vector<std::vector<vk::DescriptorSet>> descriptorSets;
    std::vector<std::vector<vk::WriteDescriptorSet>> writeDescriptorSets;

    // materialInstance 相关
    bool needsMaterial = false;
    std::string materialInstancePath;
    std::weak_ptr<MaterialInstance> materialInstance;
};

/**
 * @class RenderGraph
 * @brief 管理渲染管线的相关资源的创建、销毁和管理
 */
class RenderGraph
{
public:
    struct TestFaultInjection
    {
        // Zero disables numbered creation failures. These faults are only
        // configured on isolated candidate graphs by runtime validation tests.
        size_t failResourceCreationAt = 0;
        size_t failRenderPassCreationAt = 0;
        size_t failFramebufferCreationAt = 0;
        size_t failDescriptorCreationAt = 0;
        bool failPassMaterialContract = false;
    };

    static RenderGraph& GetInstance()
    {
        static RenderGraph instance;
        return instance;
    }
    ~RenderGraph();
    RenderGraph() = default;
    RenderGraph(const RenderGraph&) = delete;
    RenderGraph& operator=(const RenderGraph&) = delete;
    RenderGraph(RenderGraph&&) = delete;
    RenderGraph& operator=(RenderGraph&&) = delete;

    // Candidate graphs are built in an isolated instance. The final runtime
    // transaction swaps only already-created state at the render-thread safe
    // point, so no Vulkan creation or validation can fail after publication.
    void SwapState(RenderGraph& other) noexcept;
    bool HasState() const noexcept;
    void SetTestFaultInjection(
        TestFaultInjection injection) noexcept;
    void SetOwnerGeneration(uint64_t generation) noexcept
    {
        ownerGeneration = generation;
    }
    uint64_t GetOwnerGeneration() const noexcept
    {
        return ownerGeneration;
    }
    void LoadRenderGraph(
        const nlohmann::json& renderGraphJson,
        VL::RendererBackendVulkan& rendererBackend);
    void Shutdown(
        VL::RendererBackendVulkan& rendererBackend,
        VL::RenderGraphReleaseMode releaseMode = VL::RenderGraphReleaseMode::Immediate);
    const std::vector<std::string>& GetRenderpassesOrdered() const { return renderpassesOrdered; }
    std::unordered_map<std::string, Renderpass>& GetRenderpasses() { return renderpasses; }
    const std::unordered_map<std::string, Renderpass>& GetRenderpasses() const { return renderpasses; }
    // Geometry/ForwardTransparent 等单例行为按 type 查询，调用方不依赖
    // config 中可变的 pass name。若图违反唯一性合同则立即失败。
    Renderpass& RequireUniquePass(VL::RenderGraphPassType type);
    const Renderpass& RequireUniquePass(VL::RenderGraphPassType type) const;
    // 返回构图阶段已经校验过的第一条 Shadow pass；当前图没有 Shadow pass
    // 时返回 nullptr。调用方不得跨 RenderGraph shutdown/reload 保存该指针。
    Renderpass* FindCanonicalShadowPass();
    // 返回第一条 LocalShadow pass，作为材质 LocalShadow pipeline 的创建模板；
    // 当前图没有局部阴影时不返回错误，调用方按“无局部阴影”处理。
    Renderpass* FindCanonicalLocalShadowPass();
    const VL::CompiledRenderGraph& GetCompiledRenderGraph() const { return compiledFrameGraph; }
    bool HasFrameHistory() const noexcept { return frameHistoryAvailable; }
    void SetFrameHistoryAvailable(bool available) noexcept { frameHistoryAvailable = available; }
    const nlohmann::json& GetSourceJson() const noexcept { return sourceJson; }
    void InitializeAutoExposure(PipelineFactory& factory, VL::RendererBackendVulkan& backend);
    const std::shared_ptr<VL::AutoExposureCompute>& GetAutoExposure() const noexcept { return autoExposure; }
    void InitializeSsrDepthPyramid(PipelineFactory& factory, VL::RendererBackendVulkan& backend);
    const std::shared_ptr<VL::SsrDepthPyramid>& GetSsrDepthPyramid() const noexcept { return ssrDepthPyramid; }
    // 体积雾注入/合成 owner。没有 volumetricFog/fogComposite pass 的自定义图
    // 不会创建它；调用方必须按空指针处理。
    void InitializeVolumetricFog(
        PipelineFactory& factory,
        VL::RendererBackendVulkan& backend,
        const VL::RendererDescriptorContext& descriptorContext);
    const std::shared_ptr<VL::VolumetricFogRenderer>& GetVolumetricFog() const noexcept
    {
        return volumetricFog;
    }
    // 屏幕空间 tile 光照聚类 owner。自定义图可能没有 lightCulling pass，
    // 此时返回空指针，光照 shader 走 UBOLight 的连续回退分支。
    void InitializeLightCulling(
        PipelineFactory& factory,
        VL::RendererBackendVulkan& backend,
        const VL::RendererDescriptorContext& descriptorContext);
    const std::shared_ptr<VL::LightCullingRenderer>& GetLightCulling() const noexcept
    {
        return lightCulling;
    }
    // 主颜色目标（sceneColor）的解析尺寸。tile 聚类与帧资源缓冲都以它为准，
    // 避免把编辑器视口矩形或 swapchain 尺寸混用。
    vk::Extent2D GetSceneColorExtent() const noexcept;
    // TressFX GPU guide 模拟 pass 与 AutoExposure 同生命周期：候选图创建，SwapState 移交，
    // Shutdown 按 GPU epoch 退休，避免旧模型 pipeline 悬空。
    void InitializeHairSimulation(PipelineFactory& factory, VL::RendererBackendVulkan& backend);
    const std::shared_ptr<VL::Hair::HairSimulationPass>& GetHairSimulation() const noexcept
    {
        return hairSimulation;
    }
    // GPU 预蒙皮 pass 与 HairSimulation 同生命周期；只在 --prerender-skin 打开时创建，
    // 关闭时成员为空，帧录制路径没有额外分支。
    void InitializeSkinDeform(PipelineFactory& factory, VL::RendererBackendVulkan& backend);
    const std::shared_ptr<VL::Skinning::SkinDeformPass>& GetSkinDeform() const noexcept
    {
        return skinDeform;
    }
    const std::unordered_map<std::string, std::vector<RenderResource>>& GetResourcesMsaa() const { return resourcesMsaa; }
    const std::unordered_map<std::string, std::vector<RenderResource>>& GetResourcesResolve() const { return resourcesResolve; }
    // 每个 acquired image 独占一张完整 backing extent 的单采样输出，生命周期
    // 与 graph state 相同；不得跨 shutdown/reload 缓存返回指针。
    const RenderResource* GetSceneViewportOutput(uint32_t imageIndex) const noexcept;
    // Initial render-graph setup creates pass-owned descriptors. Runtime
    // refreshes reuse the compiled graph but update descriptors after a world
    // reload changes scene resources, lights, or pass material instances.
    void RenderInitialize(
        VL::RendererBackendVulkan& rendererBackend,
        const VL::RendererDescriptorContext& descriptorContext);
    void RefreshRuntimeDescriptors(
        VL::RendererBackendVulkan& rendererBackend,
        const VL::RendererDescriptorContext& descriptorContext);
    void SafeUpdateCurrentImageWorldBindings(
        VL::RendererBackendVulkan& rendererBackend,
        VL::RendererResourceCache& resourceCache, uint32_t imageIndex) const;
    void SafeUpdateCurrentImageWorldBindings(
        VL::RendererResourceCache& resourceCache, uint32_t imageIndex,
        void (*writer)(void*, const std::vector<vk::WriteDescriptorSet>&),
        void* writerContext) const;
    // Pass materials are world-local in the current bridge. Capture/restore is
    // used to roll back a failed world load without leaving passes bound to the
    // partially loaded world's material instances.
    std::unordered_map<std::string, std::shared_ptr<MaterialInstance>> CapturePassMaterialInstances() const;
    void RestorePassMaterialInstances(const std::unordered_map<std::string, std::shared_ptr<MaterialInstance>>& passMaterials);
    
private:
    RenderResource CreateRenderResource(
        const VL::CompiledRenderGraphResource& resourceDesc,
        VL::RendererBackendVulkan& rendererBackend,
        bool bIsMsaaSource = false,
        vk::Format formatOverride = vk::Format::eUndefined);
    void CreateSceneViewportOutputs(VL::RendererBackendVulkan& rendererBackend);
    void DestroyRenderResource(
        RenderResource& resource,
        VL::RendererBackendVulkan& rendererBackend,
        VL::RenderGraphReleaseMode releaseMode);
    
    Renderpass CreateRenderpass(
        const VL::CompiledRenderGraphPass& passDesc,
        VL::RendererBackendVulkan& rendererBackend);
    void ValidateAndResolveCanonicalShadowPass();
    void ValidateAndResolveCanonicalLocalShadowPass();
    void DestroyRenderpass(
        Renderpass& renderpass,
        VL::RendererBackendVulkan& rendererBackend,
        VL::RenderGraphReleaseMode releaseMode);

    vk::RenderPass CreateVkRenderPass(
        Renderpass& renderpass,
        VL::RendererBackendVulkan& rendererBackend,
        bool bUseMsaa,
        bool renderToViewport = false);

    std::vector<vk::Framebuffer> CreateVkFrameBuffers(
        const Renderpass& renderpass,
        const std::vector<std::string>& outputResources,
        VL::RendererBackendVulkan& rendererBackend,
        bool bUseMsaa,
        bool renderToViewport = false);

    vk::Format GetFormat(const std::string& formatStr);
    vk::ImageUsageFlags GetImageUsage(const std::vector<std::string>& usageStr);

    vk::AttachmentLoadOp GetAttachmentLoadOp(const std::string& loadOpStr);
    vk::AttachmentStoreOp GetAttachmentStoreOp(const std::string& storeOpStr);
    bool IsDepthResource(const std::string& resourceName) const;
    
    std::vector<vk::ClearValue> GetClearValues(const std::vector<std::string>& outputResources, bool bUseMsaa);
    void MaybeFailResourceCreation();
    void MaybeFailRenderPassCreation();
    void MaybeFailFramebufferCreation();
    void MaybeFailDescriptorCreation();
private:
    std::unordered_map<std::string, std::vector<RenderResource>> resourcesMsaa;
    std::shared_ptr<VL::AutoExposureCompute> autoExposure;
    std::shared_ptr<VL::SsrDepthPyramid> ssrDepthPyramid;
    std::shared_ptr<VL::VolumetricFogRenderer> volumetricFog;
    std::shared_ptr<VL::LightCullingRenderer> lightCulling;
    std::shared_ptr<VL::Hair::HairSimulationPass> hairSimulation;
    std::shared_ptr<VL::Skinning::SkinDeformPass> skinDeform;
    std::unordered_map<std::string, std::vector<RenderResource>> resourcesResolve;
    std::vector<RenderResource> sceneViewportOutputs;

    std::vector<std::string> renderpassesOrdered;
    std::unordered_map<std::string, Renderpass> renderpasses;
    std::string canonicalShadowPassName;
    std::string canonicalLocalShadowPassName;
    VL::CompiledRenderGraph compiledFrameGraph;
    nlohmann::json sourceJson;
    VL::RendererDescriptorPlanCache descriptorPlanCache;
    uint64_t ownerGeneration = 0;
    bool frameHistoryAvailable = false;
    TestFaultInjection testFaultInjection;
    size_t testResourceCreationCount = 0;
    size_t testRenderPassCreationCount = 0;
    size_t testFramebufferCreationCount = 0;
    size_t testDescriptorCreationCount = 0;
};
