#pragma once

#include <cstdint>
#include <memory>
#include <vector>
#include <vulkan/vulkan.hpp>

class ComputePipeline;
class PipelineFactory;
class RenderGraph;

namespace VL
{
class RendererBackendVulkan;

// 由候选 RenderGraph 创建并持有：把当前深度归约到图的 Hi-Z atlas，不保留跨帧数据。
class SsrDepthPyramid
{
public:
    ~SsrDepthPyramid();
    void Initialize(PipelineFactory& factory, RendererBackendVulkan& renderer, const RenderGraph& graph);
    void Record(vk::CommandBuffer commandBuffer, uint32_t imageIndex) const;

private:
    RendererBackendVulkan* backend = nullptr;
    std::shared_ptr<ComputePipeline> pipeline;
    vk::DescriptorPool pool;
    std::vector<vk::DescriptorSet> descriptorSets;
    uint32_t width = 0;
    uint32_t height = 0;
};
}
