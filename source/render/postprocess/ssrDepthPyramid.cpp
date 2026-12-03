#include "render/postprocess/ssrDepthPyramid.h"

#include <array>
#include <stdexcept>

#include "pipeline/computePipeline.h"
#include "pipeline/pipelineFactory.h"
#include "render/backend/rendererBackendVulkan.h"
#include "renderGraph.h"

namespace VL
{
SsrDepthPyramid::~SsrDepthPyramid()
{
    if (pool) backend->DestroyDescriptorPool(pool);
}

void SsrDepthPyramid::Initialize(PipelineFactory& factory, RendererBackendVulkan& renderer, const RenderGraph& graph)
{
    backend = &renderer;
    const auto& pass = graph.RequireUniquePass(RenderGraphPassType::SsrDepthPyramid);
    const auto& resources = graph.GetResourcesResolve();
    const auto& depth = resources.at(pass.inputResources.at(0));
    const auto& bounds = resources.at(pass.outputResources.at(0));
    width = depth.at(0).width;
    height = depth.at(0).height;
    if (bounds.at(0).width != width || bounds.at(0).height != (height + 1) / 2)
        throw std::runtime_error("SSR depth pyramid extent does not match sceneDepth");

    pipeline = factory.CreateComputePipelineCandidate("pass/ssrDepthPyramid");
    const uint32_t imageCount = renderer.GetSwapchainImageCount();
    const std::array sizes{
        vk::DescriptorPoolSize(vk::DescriptorType::eCombinedImageSampler, imageCount),
        vk::DescriptorPoolSize(vk::DescriptorType::eStorageImage, imageCount)};
    vk::DescriptorPoolCreateInfo poolInfo;
    poolInfo.setMaxSets(imageCount).setPoolSizes(sizes);
    pool = renderer.CreateDescriptorPool(poolInfo, "SsrDepthPyramid.Descriptors");
    const std::vector layouts(imageCount, pipeline->GetDescriptorSetLayouts().at(0));
    vk::DescriptorSetAllocateInfo allocate;
    allocate.setDescriptorPool(pool).setSetLayouts(layouts);
    descriptorSets.resize(imageCount);
    renderer.AllocateDescriptorSets(allocate, descriptorSets);

    for (uint32_t index = 0; index < imageCount; ++index)
    {
        const vk::DescriptorImageInfo input(depth[index].sampler,
            depth[index].GetShaderDescriptorView(), vk::ImageLayout::eDepthStencilReadOnlyOptimal);
        const vk::DescriptorImageInfo output({}, bounds[index].GetShaderDescriptorView(), vk::ImageLayout::eGeneral);
        std::array<vk::WriteDescriptorSet, 2> writes;
        writes[0].setDstSet(descriptorSets[index]).setDstBinding(0).setDescriptorCount(1)
            .setDescriptorType(vk::DescriptorType::eCombinedImageSampler).setImageInfo(input);
        writes[1].setDstSet(descriptorSets[index]).setDstBinding(1).setDescriptorCount(1)
            .setDescriptorType(vk::DescriptorType::eStorageImage).setImageInfo(output);
        renderer.UpdateDescriptorSets({writes[0], writes[1]});
    }
}

void SsrDepthPyramid::Record(vk::CommandBuffer commandBuffer, uint32_t imageIndex) const
{
    if (width < 4 || height < 4) return;
    commandBuffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->GetPipeline());
    commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eCompute,
        pipeline->GetPipelineLayout(), 0, descriptorSets.at(imageIndex), {});
    commandBuffer.dispatch((width + 15) / 16, (height + 15) / 16, 1);
}
}
