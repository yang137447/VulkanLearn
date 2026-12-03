#include "passBarrier.h"

#include "commonFunction.h"
#include "render/rendergraph/renderGraphCompiler.h"
#include "renderGraph.h"
#include <algorithm>
#include <array>

namespace
{
bool SceneDepthEndsAsAttachment(const RenderGraph& graph)
{
    for (const auto& plan : graph.GetCompiledRenderGraph().resourceUsagePlans)
        if (plan.resource == "sceneDepth" && !plan.accesses.empty())
            return plan.accesses.back().accessType == VL::CompiledRenderGraphAccessType::Write;
    return false;
}
}

const RenderResource* PassBarrier::BeginSceneDepthRead(vk::CommandBuffer& commandBuffer,
    const RenderGraph& graph, uint32_t imageIndex)
{
    // 自定义图可以没有深度或没有 sampled 用途；这种图不显示 DepthTest 图形。
    const auto& compiled = graph.GetCompiledRenderGraph();
    bool readable = false;
    for (const auto& resource : compiled.resources)
        if (resource.name == "sceneDepth" && resource.type == "texture2D" && resource.arrayLayers == 1)
            readable = std::find(resource.usage.begin(), resource.usage.end(), "sampled") != resource.usage.end();
    if (!readable) return nullptr;
    bool hasContents = false;
    for (const auto& pass : compiled.passes)
        for (const auto& output : pass.outputResources)
            if (output.resource == "sceneDepth") hasContents = output.storeOp == "store";
    if (!hasContents) return nullptr;
    const auto found = graph.GetResourcesResolve().find("sceneDepth");
    if (found == graph.GetResourcesResolve().end()) return nullptr;
    const auto& resource = found->second.at(imageIndex);
    if (!CommonFunction::IsDepthFormat(resource.format)) return nullptr;
    if (SceneDepthEndsAsAttachment(graph))
        TransitionAttachmentToShaderRead(commandBuffer, graph, "sceneDepth", imageIndex);
    return &resource;
}

void PassBarrier::EndSceneDepthRead(vk::CommandBuffer& commandBuffer,
    const RenderGraph& graph, uint32_t imageIndex)
{
    if (SceneDepthEndsAsAttachment(graph))
        TransitionShaderReadToAttachment(commandBuffer, graph, "sceneDepth", imageIndex);
}

void PassBarrier::PrepareForPass(
    vk::CommandBuffer& commandBuffer,
    const RenderGraph& renderGraph,
    size_t passIndex,
    uint32_t swapChainImageIndex)
{
    ApplyCompiledBarrierPlan(commandBuffer, renderGraph, passIndex, swapChainImageIndex);
}

bool PassBarrier::CaptureFrameHistory(
    vk::CommandBuffer& commandBuffer, const RenderGraph& renderGraph,
    size_t passIndex, uint32_t imageIndex)
{
    const auto& copies = renderGraph.GetCompiledRenderGraph().passes.at(passIndex).historyCopies;
    const auto& resources = renderGraph.GetResourcesResolve();
    for (const auto& copy : copies)
    {
        const auto& source = resources.at(copy.source).at(imageIndex);
        const auto& history = resources.at(copy.destination).front();
        const bool depth = CommonFunction::IsDepthFormat(source.format);
        const auto aspect = depth ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor;
        const auto sampledLayout = depth
            ? vk::ImageLayout::eDepthStencilReadOnlyOptimal : vk::ImageLayout::eShaderReadOnlyOptimal;
        const auto attachmentLayout = depth
            ? vk::ImageLayout::eDepthStencilAttachmentOptimal : vk::ImageLayout::eColorAttachmentOptimal;
        const auto sourceLayout = copy.sourceIsAttachment ? attachmentLayout : sampledLayout;
        constexpr auto historyLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
        constexpr auto transferSource = vk::ImageLayout::eTransferSrcOptimal;
        constexpr auto transferTarget = vk::ImageLayout::eTransferDstOptimal;
        constexpr auto shaderRead = vk::AccessFlagBits::eShaderRead;
        constexpr auto transferRead = vk::AccessFlagBits::eTransferRead;
        constexpr auto transferWrite = vk::AccessFlagBits::eTransferWrite;
        const auto makeBarrier = [aspect](vk::Image image, vk::ImageLayout before,
            vk::ImageLayout after, vk::AccessFlags sourceAccess, vk::AccessFlags destinationAccess)
        {
            return vk::ImageMemoryBarrier(sourceAccess, destinationAccess, before, after,
                VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, image, {aspect, 0, 1, 0, 1});
        };
        const auto attachmentStages = depth
            ? vk::PipelineStageFlagBits::eEarlyFragmentTests | vk::PipelineStageFlagBits::eLateFragmentTests
            : vk::PipelineStageFlags(vk::PipelineStageFlagBits::eColorAttachmentOutput);
        const auto attachmentWrite = depth
            ? vk::AccessFlagBits::eDepthStencilAttachmentWrite : vk::AccessFlagBits::eColorAttachmentWrite;
        const auto attachmentRead = depth
            ? vk::AccessFlagBits::eDepthStencilAttachmentRead : vk::AccessFlagBits::eColorAttachmentRead;
        const auto shaderStages = vk::PipelineStageFlagBits::eFragmentShader |
            vk::PipelineStageFlagBits::eComputeShader;
        const auto transferStage = vk::PipelineStageFlagBits::eTransfer;
        // 同一 graphics queue：先完成 history 的读取再覆盖；acquired image 不决定历史槽。
        const std::array before{
            makeBarrier(source.image, sourceLayout, transferSource, shaderRead | attachmentWrite, transferRead),
            makeBarrier(history.image, historyLayout, transferTarget, shaderRead | transferWrite, transferWrite)};
        commandBuffer.pipelineBarrier(shaderStages | attachmentStages | transferStage,
            transferStage, {}, {}, {}, before);
        const vk::ImageSubresourceLayers layers(aspect, 0, 0, 1);
        commandBuffer.copyImage(source.image, transferSource, history.image, transferTarget,
            vk::ImageCopy(layers, {}, layers, {}, {source.width, source.height, 1}));
        const std::array after{
            makeBarrier(source.image, transferSource, sourceLayout, transferRead,
                copy.sourceIsAttachment ? attachmentRead | attachmentWrite : vk::AccessFlags(shaderRead)),
            makeBarrier(history.image, transferTarget, historyLayout, transferWrite, shaderRead)};
        commandBuffer.pipelineBarrier(transferStage, shaderStages | attachmentStages, {}, {}, {}, after);
    }
    return !copies.empty();
}

void PassBarrier::ApplyCompiledBarrierPlan(
    vk::CommandBuffer& commandBuffer,
    const RenderGraph& renderGraph,
    size_t passIndex,
    uint32_t swapChainImageIndex)
{
    const VL::CompiledRenderGraph& compiledGraph = renderGraph.GetCompiledRenderGraph();
    if (passIndex >= compiledGraph.passes.size())
    {
        return;
    }

    const VL::CompiledRenderGraphPass& compiledPass = compiledGraph.passes[passIndex];
    for (const VL::CompiledRenderGraphBarrier& barrier : compiledPass.barriersBeforePass)
    {
        if (barrier.type == VL::CompiledRenderGraphBarrierType::AttachmentToShaderRead)
        {
            // 当前 pass 会把这个资源当 texture 采样，因此需要在 beginRenderPass 前保证它处于 shader-read layout。
            // 这里转换的是 Vulkan image layout，不是 R16G16B16A16 / D32 这类像素 format。
            TransitionAttachmentToShaderRead(commandBuffer, renderGraph, barrier.resource, swapChainImageIndex);
        }
        else if (barrier.type == VL::CompiledRenderGraphBarrierType::ShaderReadToAttachment)
        {
            // Render pass 的 attachment initialLayout 不能凭空从 shader-read 变回 attachment layout。
            // 如果资源刚被某个 pass 采样过，并且当前 pass 又要 load 它继续写/测，就需要在 beginRenderPass 前显式转回。
            TransitionShaderReadToAttachment(commandBuffer, renderGraph, barrier.resource, swapChainImageIndex);
        }
        else if (barrier.type == VL::CompiledRenderGraphBarrierType::AttachmentToAttachment)
        {
            // 两个连续 pass 都 LOAD 同一个 color attachment；layout 不变，
            // 但仍需要把前一 pass 的 color write 变成后一 pass 的 read/write。
            TransitionAttachmentToAttachment(
                commandBuffer,
                renderGraph,
                barrier.resource,
                swapChainImageIndex);
        }
        else if (barrier.type ==
            VL::CompiledRenderGraphBarrierType::UndefinedToAttachment)
        {
            TransitionUndefinedToAttachment(
                commandBuffer,
                renderGraph,
                barrier.resource,
                swapChainImageIndex);
        }
        else if (barrier.type == VL::CompiledRenderGraphBarrierType::ShaderReadToStorage ||
            barrier.type == VL::CompiledRenderGraphBarrierType::StorageToShaderRead)
        {
            TransitionStorage(commandBuffer, renderGraph, barrier.resource, swapChainImageIndex,
                barrier.type == VL::CompiledRenderGraphBarrierType::ShaderReadToStorage);
        }
    }
}

void PassBarrier::TransitionUndefinedToAttachment(
    vk::CommandBuffer& commandBuffer,
    const RenderGraph& renderGraph,
    const std::string& resourceName,
    uint32_t swapChainImageIndex)
{
    const auto& resolveMap = renderGraph.GetResourcesResolve();
    auto resourceIt = resolveMap.find(resourceName);
    if (resourceIt == resolveMap.end())
    {
        return;
    }

    const auto& resource = resourceIt->second[swapChainImageIndex];
    const bool bIsDepth = CommonFunction::IsDepthFormat(resource.format);
    vk::ImageAspectFlags aspectMask =
        bIsDepth ? vk::ImageAspectFlagBits::eDepth
                 : vk::ImageAspectFlagBits::eColor;
    if (bIsDepth && CommonFunction::HasStencilComponent(resource.format))
    {
        aspectMask |= vk::ImageAspectFlagBits::eStencil;
    }

    vk::ImageMemoryBarrier imageBarrier;
    imageBarrier
        .setImage(resource.image)
        .setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
        .setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
        .setOldLayout(vk::ImageLayout::eUndefined)
        .setNewLayout(
            bIsDepth
            ? vk::ImageLayout::eDepthStencilAttachmentOptimal
            : vk::ImageLayout::eColorAttachmentOptimal)
        .setSrcAccessMask({})
        .setDstAccessMask(
            bIsDepth
            ? (vk::AccessFlagBits::eDepthStencilAttachmentRead |
               vk::AccessFlagBits::eDepthStencilAttachmentWrite)
            : (vk::AccessFlagBits::eColorAttachmentRead |
               vk::AccessFlagBits::eColorAttachmentWrite))
        .setSubresourceRange(vk::ImageSubresourceRange(
            aspectMask,
            0,
            1,
            0,
            resource.arrayLayers));
    commandBuffer.pipelineBarrier(
        vk::PipelineStageFlagBits::eTopOfPipe,
        bIsDepth
            ? (vk::PipelineStageFlagBits::eEarlyFragmentTests |
               vk::PipelineStageFlagBits::eLateFragmentTests)
            : vk::PipelineStageFlagBits::eColorAttachmentOutput,
        vk::DependencyFlags(),
        nullptr,
        nullptr,
        imageBarrier);
}

void PassBarrier::TransitionAttachmentToAttachment(
    vk::CommandBuffer& commandBuffer,
    const RenderGraph& renderGraph,
    const std::string& resourceName,
    uint32_t swapChainImageIndex)
{
    const auto& resolveMap = renderGraph.GetResourcesResolve();
    auto resourceIt = resolveMap.find(resourceName);
    if (resourceIt == resolveMap.end())
        return;
    const auto& resource = resourceIt->second.at(swapChainImageIndex);
    const bool isDepth = CommonFunction::IsDepthFormat(resource.format);
    vk::ImageAspectFlags aspectMask =
        isDepth ? vk::ImageAspectFlagBits::eDepth
                : vk::ImageAspectFlagBits::eColor;
    if (isDepth && CommonFunction::HasStencilComponent(resource.format))
        aspectMask |= vk::ImageAspectFlagBits::eStencil;
    const vk::ImageLayout attachmentLayout =
        isDepth
        ? vk::ImageLayout::eDepthStencilAttachmentOptimal
        : vk::ImageLayout::eColorAttachmentOptimal;
    const vk::AccessFlags srcAccess =
        isDepth
        ? (vk::AccessFlagBits::eDepthStencilAttachmentWrite)
        : (vk::AccessFlagBits::eColorAttachmentWrite);
    const vk::AccessFlags dstAccess =
        isDepth
        ? (vk::AccessFlagBits::eDepthStencilAttachmentRead |
            vk::AccessFlagBits::eDepthStencilAttachmentWrite)
        : (vk::AccessFlagBits::eColorAttachmentRead |
            vk::AccessFlagBits::eColorAttachmentWrite);
    const vk::PipelineStageFlags stage =
        isDepth
        ? vk::PipelineStageFlagBits::eEarlyFragmentTests
        : vk::PipelineStageFlagBits::eColorAttachmentOutput;

    vk::ImageMemoryBarrier barrier;
    barrier
        .setImage(resource.image)
        .setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
        .setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
        .setOldLayout(attachmentLayout)
        .setNewLayout(attachmentLayout)
        .setSrcAccessMask(srcAccess)
        .setDstAccessMask(dstAccess)
        .setSubresourceRange(vk::ImageSubresourceRange(
            aspectMask,
            0,
            1,
            0,
            resource.arrayLayers));
    commandBuffer.pipelineBarrier(
        stage,
        stage,
        {},
        nullptr,
        nullptr,
        barrier);
}

void PassBarrier::TransitionAttachmentToShaderRead(
    vk::CommandBuffer& commandBuffer,
    const RenderGraph& renderGraph,
    const std::string& resourceName,
    uint32_t swapChainImageIndex)
{
    const auto& resolveMap = renderGraph.GetResourcesResolve();
    auto resourceIt = resolveMap.find(resourceName);
    if(resourceIt == resolveMap.end())
    {
        return;
    }

    const auto& resource = resourceIt->second[swapChainImageIndex];
    const bool bIsDepth = CommonFunction::IsDepthFormat(resource.format);

    vk::ImageAspectFlags aspectMask = bIsDepth ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor;
    if(bIsDepth && CommonFunction::HasStencilComponent(resource.format))
    {
        aspectMask |= vk::ImageAspectFlagBits::eStencil;
    }

    vk::ImageMemoryBarrier imageBarrier;
    imageBarrier
        .setImage(resource.image)
        .setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
        .setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
        .setSubresourceRange(vk::ImageSubresourceRange(aspectMask, 0, 1, 0, resource.arrayLayers));

    vk::PipelineStageFlags srcStage;
    // 图内 sceneColor 既可供 fragment 后处理，也可供 histogram compute 采样。
    vk::PipelineStageFlags dstStage = vk::PipelineStageFlagBits::eFragmentShader |
        vk::PipelineStageFlagBits::eComputeShader;

    if(bIsDepth)
    {
        imageBarrier
            .setSrcAccessMask(vk::AccessFlagBits::eDepthStencilAttachmentWrite)
            .setDstAccessMask(vk::AccessFlagBits::eShaderRead)
            .setOldLayout(vk::ImageLayout::eDepthStencilAttachmentOptimal)
            .setNewLayout(vk::ImageLayout::eDepthStencilReadOnlyOptimal);

        srcStage = vk::PipelineStageFlagBits::eEarlyFragmentTests | vk::PipelineStageFlagBits::eLateFragmentTests;
    }
    else
    {
        imageBarrier
            .setSrcAccessMask(vk::AccessFlagBits::eColorAttachmentWrite)
            .setDstAccessMask(vk::AccessFlagBits::eShaderRead)
            .setOldLayout(vk::ImageLayout::eColorAttachmentOptimal)
            .setNewLayout(vk::ImageLayout::eShaderReadOnlyOptimal);

        srcStage = vk::PipelineStageFlagBits::eColorAttachmentOutput;
    }

    commandBuffer.pipelineBarrier(
        srcStage,
        dstStage,
        vk::DependencyFlags(),
        0, nullptr,
        0, nullptr,
        1, &imageBarrier);
}

void PassBarrier::TransitionShaderReadToAttachment(
    vk::CommandBuffer& commandBuffer,
    const RenderGraph& renderGraph,
    const std::string& resourceName,
    uint32_t swapChainImageIndex)
{
    const auto& resolveMap = renderGraph.GetResourcesResolve();
    auto resourceIt = resolveMap.find(resourceName);
    if(resourceIt == resolveMap.end())
    {
        return;
    }

    const auto& resource = resourceIt->second[swapChainImageIndex];
    const bool bIsDepth = CommonFunction::IsDepthFormat(resource.format);

    vk::ImageAspectFlags aspectMask = bIsDepth ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor;
    if(bIsDepth && CommonFunction::HasStencilComponent(resource.format))
    {
        aspectMask |= vk::ImageAspectFlagBits::eStencil;
    }

    vk::ImageMemoryBarrier imageBarrier;
    imageBarrier
        .setImage(resource.image)
        .setSubresourceRange(vk::ImageSubresourceRange(aspectMask, 0, 1, 0, resource.arrayLayers))
        .setSrcAccessMask(vk::AccessFlagBits::eShaderRead)
        .setOldLayout(bIsDepth ? vk::ImageLayout::eDepthStencilReadOnlyOptimal : vk::ImageLayout::eShaderReadOnlyOptimal)
        .setNewLayout(bIsDepth ? vk::ImageLayout::eDepthStencilAttachmentOptimal : vk::ImageLayout::eColorAttachmentOptimal);

    vk::PipelineStageFlags dstStage;
    if(bIsDepth)
    {
        imageBarrier.setDstAccessMask(vk::AccessFlagBits::eDepthStencilAttachmentRead | vk::AccessFlagBits::eDepthStencilAttachmentWrite);
        dstStage = vk::PipelineStageFlagBits::eEarlyFragmentTests | vk::PipelineStageFlagBits::eLateFragmentTests;
    }
    else
    {
        imageBarrier.setDstAccessMask(vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite);
        dstStage = vk::PipelineStageFlagBits::eColorAttachmentOutput;
    }

    commandBuffer.pipelineBarrier(
        vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader,
        dstStage,
        vk::DependencyFlagBits::eByRegion,
        0, nullptr,
        0, nullptr,
        1, &imageBarrier);
}

void PassBarrier::TransitionStorage(vk::CommandBuffer& commandBuffer,
    const RenderGraph& graph, const std::string& resourceName, uint32_t imageIndex, bool toStorage)
{
    const auto& resource = graph.GetResourcesResolve().at(resourceName).at(imageIndex);
    vk::ImageMemoryBarrier barrier;
    barrier.setImage(resource.image)
        // 体积雾把 texture2DArray 的每个数组层都当独立深度层写入/采样；
        // 只转换 layer 0 会让其余层停留在 GENERAL，触发 imageLayout-00344。
        .setSubresourceRange(vk::ImageSubresourceRange(
            vk::ImageAspectFlagBits::eColor, 0, resource.mipLevels, 0, resource.arrayLayers))
        .setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED).setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
        .setOldLayout(toStorage ? vk::ImageLayout::eShaderReadOnlyOptimal : vk::ImageLayout::eGeneral)
        .setNewLayout(toStorage ? vk::ImageLayout::eGeneral : vk::ImageLayout::eShaderReadOnlyOptimal)
        .setSrcAccessMask(toStorage ? vk::AccessFlagBits::eShaderRead : vk::AccessFlagBits::eShaderWrite)
        .setDstAccessMask(toStorage ? vk::AccessFlagBits::eShaderWrite : vk::AccessFlagBits::eShaderRead);
    // 输出每 image 独立，但前次 Bloom/ToneMapping 读取仍须排在再次覆盖前。
    // 归约后全图可读，禁止以 framebuffer-local/byRegion 依赖替代 compute -> fragment 可见性。
    commandBuffer.pipelineBarrier(
        toStorage ? vk::PipelineStageFlagBits::eFragmentShader : vk::PipelineStageFlagBits::eComputeShader,
        toStorage ? vk::PipelineStageFlagBits::eComputeShader : vk::PipelineStageFlagBits::eFragmentShader,
        {}, nullptr, nullptr, barrier);
}
