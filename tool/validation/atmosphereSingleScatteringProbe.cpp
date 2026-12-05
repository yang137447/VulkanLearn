#include <vulkan/vulkan.hpp>

#include <array>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <vector>

std::vector<uint32_t> ReadShader(const char* path)
{
    std::ifstream shaderFile(path, std::ios::binary | std::ios::ate);
    const std::streamoff length = shaderFile.tellg();
    if (length <= 0 || length % sizeof(uint32_t) != 0)
        throw std::runtime_error("invalid SPIR-V file length");
    std::vector<uint32_t> shaderCode(static_cast<size_t>(length) / sizeof(uint32_t));
    shaderFile.seekg(0);
    if (!shaderFile.read(reinterpret_cast<char*>(shaderCode.data()), length))
        throw std::runtime_error("failed to read SPIR-V");
    return shaderCode;
}

int main(int argc, char** argv)
try
{
    const bool lut = argc == 3 && std::string_view(argv[2]) == "--lut";
    const bool multi = argc == 8 && std::string_view(argv[2]) == "--sky-view";
    const bool sky = multi || (argc == 7 && std::string_view(argv[2]) == "--sky-view");
    const bool texture = sky || (argc == 4 && std::string_view(argv[2]) == "--texture");
    if (argc != 2 && !lut && !texture)
        throw std::runtime_error("usage: probe shader.spv [--lut | --texture sample.spv | "
            "--sky-view sky.spv sample.spv altitudeKm sunElevationRadians [multi.spv]]");
    constexpr uint32_t lutWidth = 256;
    constexpr uint32_t lutHeight = 64;
    constexpr uint32_t skyWidth = 192;
    constexpr uint32_t skyHeight = 128;
    const std::array<float, 2> skyParams = sky ?
        std::array<float, 2>{std::stof(argv[5]), std::stof(argv[6])} : std::array<float, 2>{};
    using Row = std::array<float, 4>;
    std::vector<Row> rows;
    Row sample{};
    if (lut)
        rows.resize(lutWidth * lutHeight);
    while (!lut && std::cin >> sample[0] >> sample[1] >> sample[2] >> sample[3])
    {
        rows.push_back(sample);
        if (!texture)
            rows.resize(rows.size() + 2);
    }
    if (rows.empty())
        throw std::runtime_error("no probe samples");

    const vk::ApplicationInfo app("Atmosphere probe", 0, nullptr, 0, VK_API_VERSION_1_2);
    const auto instance = vk::createInstanceUnique(vk::InstanceCreateInfo({}, &app));
    vk::PhysicalDevice adapter;
    uint32_t queueFamily = 0;
    for (const auto candidate : instance->enumeratePhysicalDevices())
    {
        if (candidate.getProperties().apiVersion < VK_API_VERSION_1_2)
            continue;
        const auto families = candidate.getQueueFamilyProperties();
        for (uint32_t index = 0; index < families.size(); ++index)
        {
            if (families[index].queueFlags & vk::QueueFlagBits::eCompute)
            {
                adapter = candidate;
                queueFamily = index;
                break;
            }
        }
        if (adapter)
            break;
    }
    if (!adapter)
        throw std::runtime_error("no Vulkan 1.2 compute device");

    const float priority = 1.0f;
    const vk::DeviceQueueCreateInfo queueInfo({}, queueFamily, 1, &priority);
    const auto device = adapter.createDeviceUnique(vk::DeviceCreateInfo({}, queueInfo));
    const auto queue = device->getQueue(queueFamily, 0);
    const vk::DeviceSize bytes = rows.size() * sizeof(Row);
    vk::UniqueDeviceMemory memory;
    const auto buffer = device->createBufferUnique(
        vk::BufferCreateInfo({}, bytes, vk::BufferUsageFlagBits::eStorageBuffer));
    const auto requirements = device->getBufferMemoryRequirements(*buffer);
    const auto memoryProperties = adapter.getMemoryProperties();
    const auto required = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
    for (uint32_t index = 0; index < memoryProperties.memoryTypeCount; ++index)
    {
        if ((requirements.memoryTypeBits & (1u << index)) &&
            (memoryProperties.memoryTypes[index].propertyFlags & required) == required)
        {
            memory = device->allocateMemoryUnique(vk::MemoryAllocateInfo(requirements.size, index));
            break;
        }
    }
    if (!memory)
        throw std::runtime_error("no coherent host-visible storage-buffer memory");
    device->bindBufferMemory(*buffer, *memory, 0);
    auto* mapped = device->mapMemory(*memory, 0, bytes);
    std::memcpy(mapped, rows.data(), bytes);

    const auto storage = vk::DescriptorType::eStorageBuffer;
    const auto storageImage = vk::DescriptorType::eStorageImage;
    const auto sampledImage = vk::DescriptorType::eCombinedImageSampler;
    const auto compute = vk::ShaderStageFlagBits::eCompute;
    const std::array bindings = {
        vk::DescriptorSetLayoutBinding(0, storage, 1, compute),
        vk::DescriptorSetLayoutBinding(1, storageImage, 1, compute),
        vk::DescriptorSetLayoutBinding(2, sampledImage, 1, compute),
        vk::DescriptorSetLayoutBinding(3, storageImage, 1, compute),
        vk::DescriptorSetLayoutBinding(4, sampledImage, 1, compute),
        vk::DescriptorSetLayoutBinding(6, sampledImage, 1, compute),
        vk::DescriptorSetLayoutBinding(7, storageImage, 1, compute)};
    const auto descriptorCount = multi ? 7u : sky ? 5u : texture ? 3u : 1u;
    const auto setLayout = device->createDescriptorSetLayoutUnique(
        vk::DescriptorSetLayoutCreateInfo({}, descriptorCount, bindings.data()));
    const vk::PushConstantRange pushRange(compute, 0, sizeof(skyParams));
    const auto layout = device->createPipelineLayoutUnique(
        vk::PipelineLayoutCreateInfo({}, 1, &*setLayout, sky ? 1u : 0u, sky ? &pushRange : nullptr));
    const auto makePipeline = [&](const char* path)
    {
        const auto code = ReadShader(path);
        const auto module = device->createShaderModuleUnique(
            vk::ShaderModuleCreateInfo({}, code.size() * sizeof(uint32_t), code.data()));
        const vk::PipelineShaderStageCreateInfo stage({}, compute, *module, "main");
        return std::move(device->createComputePipelineUnique({},
            vk::ComputePipelineCreateInfo({}, stage, *layout)).value);
    };
    const auto pipeline = makePipeline(argv[1]);
    const auto skyPipeline = sky ? makePipeline(argv[3]) : vk::UniquePipeline{};
    const auto multiPipeline = multi ? makePipeline(argv[7]) : vk::UniquePipeline{};
    const auto samplePipeline = texture ? makePipeline(argv[sky ? 4 : 3]) : vk::UniquePipeline{};
    struct LutImage
    {
        vk::UniqueDeviceMemory memory;
        vk::UniqueImage image;
        vk::UniqueImageView view;
    };
    LutImage transmittanceImage, skyImage, multiImage;
    vk::UniqueSampler sampler;
    constexpr auto format = vk::Format::eR16G16B16A16Sfloat;
    const vk::ImageSubresourceRange imageRange(vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1);
    const auto makeImage = [&](uint32_t width, uint32_t height)
    {
        LutImage result;
        result.image = device->createImageUnique(vk::ImageCreateInfo({}, vk::ImageType::e2D, format,
            {width, height, 1}, 1, 1, vk::SampleCountFlagBits::e1, vk::ImageTiling::eOptimal,
            vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled));
        const auto imageRequirements = device->getImageMemoryRequirements(*result.image);
        for (uint32_t index = 0; index < memoryProperties.memoryTypeCount; ++index)
        {
            if (imageRequirements.memoryTypeBits & (1u << index))
            {
                result.memory = device->allocateMemoryUnique(vk::MemoryAllocateInfo(imageRequirements.size, index));
                break;
            }
        }
        if (!result.memory)
            throw std::runtime_error("no memory type for LUT image");
        device->bindImageMemory(*result.image, *result.memory, 0);
        result.view = device->createImageViewUnique(
            vk::ImageViewCreateInfo({}, *result.image, vk::ImageViewType::e2D, format, {}, imageRange));
        return result;
    };
    if (texture)
    {
        const auto flags = vk::FormatFeatureFlagBits::eStorageImage | vk::FormatFeatureFlagBits::eSampledImage |
            vk::FormatFeatureFlagBits::eSampledImageFilterLinear;
        if ((adapter.getFormatProperties(format).optimalTilingFeatures & flags) != flags)
            throw std::runtime_error("RGBA16F optimal tiling needs storage and linear sampling support");
        transmittanceImage = makeImage(lutWidth, lutHeight);
        if (sky)
            skyImage = makeImage(skyWidth, skyHeight);
        if (multi)
            multiImage = makeImage(64, 32);
        constexpr auto clamp = vk::SamplerAddressMode::eClampToEdge;
        sampler = device->createSamplerUnique(vk::SamplerCreateInfo({}, vk::Filter::eLinear, vk::Filter::eLinear,
            vk::SamplerMipmapMode::eNearest, clamp, clamp, clamp));
    }
    const std::array poolSizes = {vk::DescriptorPoolSize(storage, 1),
        vk::DescriptorPoolSize(storageImage, multi ? 3u : sky ? 2u : 1u),
        vk::DescriptorPoolSize(sampledImage, multi ? 3u : sky ? 2u : 1u)};
    const auto pool = device->createDescriptorPoolUnique(
        vk::DescriptorPoolCreateInfo({}, 1, texture ? 3u : 1u, poolSizes.data()));
    const auto set = device->allocateDescriptorSets(vk::DescriptorSetAllocateInfo(*pool, *setLayout)).front();
    const vk::DescriptorBufferInfo bufferInfo(*buffer, 0, bytes);
    const vk::WriteDescriptorSet write(set, 0, 0, 1, storage, nullptr, &bufferInfo);
    device->updateDescriptorSets(write, {});
    const auto writeImage = [&](vk::ImageView view, uint32_t outputBinding, uint32_t inputBinding)
    {
        const vk::DescriptorImageInfo output({}, view, vk::ImageLayout::eGeneral);
        const vk::DescriptorImageInfo input(*sampler, view, vk::ImageLayout::eShaderReadOnlyOptimal);
        const std::array writes = {vk::WriteDescriptorSet(set, outputBinding, 0, 1, storageImage, &output),
            vk::WriteDescriptorSet(set, inputBinding, 0, 1, sampledImage, &input)};
        device->updateDescriptorSets(writes, {});
    };
    if (texture)
        writeImage(*transmittanceImage.view, 1, 2);
    if (sky)
        writeImage(*skyImage.view, 3, 4);
    if (multi)
        writeImage(*multiImage.view, 7, 6);

    const auto commandPool = device->createCommandPoolUnique(vk::CommandPoolCreateInfo({}, queueFamily));
    const auto command = device->allocateCommandBuffers(
        vk::CommandBufferAllocateInfo(*commandPool, vk::CommandBufferLevel::ePrimary, 1)).front();
    command.begin(vk::CommandBufferBeginInfo(vk::CommandBufferUsageFlagBits::eOneTimeSubmit));
    command.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
    command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *layout, 0, set, {});
    const auto dispatchLut = [&](vk::Image image, uint32_t width, uint32_t height)
    {
        constexpr auto ignored = VK_QUEUE_FAMILY_IGNORED;
        constexpr auto computeStage = vk::PipelineStageFlagBits::eComputeShader;
        const vk::ImageMemoryBarrier initialize({}, vk::AccessFlagBits::eShaderWrite,
            vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral, ignored, ignored, image, imageRange);
        command.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe, computeStage, {}, {}, {}, initialize);
        command.dispatch((width + 7) / 8, (height + 7) / 8, 1);
        const vk::ImageMemoryBarrier sampled(vk::AccessFlagBits::eShaderWrite, vk::AccessFlagBits::eShaderRead,
            vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, ignored, ignored, image, imageRange);
        command.pipelineBarrier(computeStage, computeStage, {}, {}, {}, sampled);
    };
    if (texture)
    {
        dispatchLut(*transmittanceImage.image, lutWidth, lutHeight);
        if (multi)
        {
            command.bindPipeline(vk::PipelineBindPoint::eCompute, *multiPipeline);
            dispatchLut(*multiImage.image, 64, 32);
        }
        if (sky)
        {
            command.pushConstants(*layout, compute, 0, sizeof(skyParams), skyParams.data());
            command.bindPipeline(vk::PipelineBindPoint::eCompute, *skyPipeline);
            dispatchLut(*skyImage.image, skyWidth, skyHeight);
        }
        command.bindPipeline(vk::PipelineBindPoint::eCompute, *samplePipeline);
        command.dispatch(static_cast<uint32_t>(rows.size()), 1, 1);
    }
    else if (lut)
        command.dispatch(lutWidth / 8, lutHeight / 8, 1);
    else
        command.dispatch(static_cast<uint32_t>(rows.size() / 3), 1, 1);
    const vk::MemoryBarrier readback(vk::AccessFlagBits::eShaderWrite, vk::AccessFlagBits::eHostRead);
    command.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
        vk::PipelineStageFlagBits::eHost, {}, readback, {}, {});
    command.end();
    vk::SubmitInfo submit;
    submit.setCommandBuffers(command);
    queue.submit(submit);
    queue.waitIdle();
    std::memcpy(rows.data(), mapped, bytes);
    device->unmapMemory(*memory);

    std::cerr << adapter.getProperties().deviceName.data() << '\n';
    std::cout << std::setprecision(std::numeric_limits<float>::max_digits10);
    if (lut || texture)
    {
        for (const auto& texel : rows)
            std::cout << "LUT " << texel[0] << ' ' << texel[1] << ' ' << texel[2] << ' ' << texel[3] << '\n';
        return 0;
    }
    for (size_t index = 0; index < rows.size(); index += 3)
    {
        const auto& transmittance = rows[index + 1];
        const auto& radiance = rows[index + 2];
        std::cout << transmittance[0] << ' ' << transmittance[1] << ' ' << transmittance[2]
                  << ' ' << radiance[0] << ' ' << radiance[1] << ' ' << radiance[2] << '\n';
    }
    return 0;
}
catch (const std::exception& error)
{
    std::cerr << error.what() << '\n';
    return 1;
}
