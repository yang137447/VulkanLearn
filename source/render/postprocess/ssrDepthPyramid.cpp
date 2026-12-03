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
    constexpr uint32_t groupCoverage = 1u << SsrDepthMipCount;
    constexpr uint32_t mipZeroGroupSize = groupCoverage / 2;
    if (bounds.at(0).mipLevels != SsrDepthMipCount ||
        bounds.at(0).width != ((width + groupCoverage - 1) / groupCoverage) * mipZeroGroupSize ||
        bounds.at(0).height != ((height + groupCoverage - 1) / groupCoverage) * mipZeroGroupSize)
        throw std::runtime_error("SSR depth pyramid extent does not match sceneDepth");

    pipeline = factory.CreateComputePipelineCandidate("pass/ssrDepthPyramid");
    const uint32_t imageCount = renderer.GetSwapchainImageCount();
    const std::array sizes{
        vk::DescriptorPoolSize(vk::DescriptorType::eCombinedImageSampler, imageCount),
        vk::DescriptorPoolSize(vk::DescriptorType::eStorageImage, imageCount * SsrDepthMipCount)};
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
        std::array<vk::DescriptorImageInfo, SsrDepthMipCount> outputs;
        std::array<vk::WriteDescriptorSet, 1 + SsrDepthMipCount> writes;
        writes[0].setDstSet(descriptorSets[index]).setDstBinding(0).setDescriptorCount(1)
            .setDescriptorType(vk::DescriptorType::eCombinedImageSampler).setImageInfo(input);
        for (uint32_t mip = 0; mip < SsrDepthMipCount; ++mip)
        {
            outputs[mip] = vk::DescriptorImageInfo({}, bounds[index].mipStorageViews.at(mip), vk::ImageLayout::eGeneral);
            writes[mip + 1].setDstSet(descriptorSets[index]).setDstBinding(mip + 1).setDescriptorCount(1)
                .setDescriptorType(vk::DescriptorType::eStorageImage).setImageInfo(outputs[mip]);
        }
        renderer.UpdateDescriptorSets({writes.begin(), writes.end()});
    }
}

void SsrDepthPyramid::Record(vk::CommandBuffer commandBuffer, uint32_t imageIndex) const
{
    if (width < 4 || height < 4) return;
    commandBuffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline->GetPipeline());
    commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eCompute,
        pipeline->GetPipelineLayout(), 0, descriptorSets.at(imageIndex), {});
    constexpr uint32_t groupCoverage = 1u << SsrDepthMipCount;
    commandBuffer.dispatch((width + groupCoverage - 1) / groupCoverage,
        (height + groupCoverage - 1) / groupCoverage, 1);
}
}
