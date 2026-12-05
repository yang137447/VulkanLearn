#include "render/resource/rendererEnvironmentLoader.h"

#include <memory>
#include <string>
#include <array>
#include <chrono>
#include <cstring>
#include <iostream>
#include <limits>
#include <tuple>

#include "pipeline/brdfLutGenerator.h"
#include "pipeline/computePipeline.h"
#include "pipeline/environmentCubemapGenerator.h"
#include "pipeline/environmentPrefilterGenerator.h"
#include "pipeline/pipelineFactory.h"
#include "render/backend/rendererBackendVulkan.h"
#include "render/resource/rendererResourceCache.h"
#include "render/resource/rendererResourceLoadContext.h"
#include "render/volumetricFog/volumetricFogSettings.h"
#include "texture.h"
#include "world/environmentType.h"
#include "world/skyAtmosphereSettings.h"

namespace VL
{
namespace
{
std::shared_ptr<Texture> CreateAtmosphereLut(RendererBackendVulkan& backend, uint32_t width,
    uint32_t height, const std::string& name, bool cube = false)
{
    constexpr auto format = vk::Format::eR16G16B16A16Sfloat;
    const vk::ImageCreateInfo info(cube ? vk::ImageCreateFlagBits::eCubeCompatible : vk::ImageCreateFlags{},
        vk::ImageType::e2D, format, {width, height, 1}, 1, cube ? 6u : 1u, vk::SampleCountFlagBits::e1,
        vk::ImageTiling::eOptimal, vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled);
    auto [image, memory] = backend.CreateImage(info,
        vk::MemoryPropertyFlagBits::eDeviceLocal, name);
    vk::ImageView view;
    vk::Sampler sampler;
    try
    {
        view = cube ? backend.CreateCubeImageView(image, 1, format, name + "View") :
            backend.Create2DImageView(image, 1, format, vk::ImageAspectFlagBits::eColor, name + "View");
        constexpr auto edge = vk::SamplerAddressMode::eClampToEdge;
        sampler = backend.CreateSampler(vk::SamplerCreateInfo({}, vk::Filter::eLinear, vk::Filter::eLinear,
            vk::SamplerMipmapMode::eNearest, edge, edge, edge), name + "Sampler");
        return std::make_shared<Texture>(backend, image, memory, view, sampler, 1, format);
    }
    catch (...)
    {
        backend.DestroyImageResource(image, memory, view, sampler);
        throw;
    }
}

struct AtmosphereProducts
{
    std::shared_ptr<Texture> sky;
    std::shared_ptr<Texture> cube;
    std::shared_ptr<Texture> transmittance;
    std::shared_ptr<Texture> distantSky;
    AtmosphereFrameBake frameBake;
};

struct AtmosphereBakeResources
{
    RendererBackendVulkan& backend;
    vk::DescriptorPool pool{};
    vk::ImageView cubeStorage{};
    vk::Buffer buffer{};
    vk::DeviceMemory memory{};

    ~AtmosphereBakeResources()
    {
        if (pool)
            backend.DestroyDescriptorPool(pool);
        if (cubeStorage)
            backend.DestroyImageView(cubeStorage);
        if (buffer)
            backend.DestroyBuffer(buffer, memory);
    }
};

AtmosphereProducts GenerateSkyView(
    PipelineFactory& factory, RendererBackendVulkan& backend,
    const SkyAtmosphereSettings& settings, bool needsDistantSky, float cameraAltitudeKm)
{
    const auto transmittancePipeline = factory.CreateComputePipeline("atmosphere/transmittanceLut");
    const auto skyPipeline = factory.CreateComputePipeline("atmosphere/skyViewLut");
    const auto multiPipeline = settings.multiScattering
        ? factory.CreateComputePipeline("atmosphere/multiScatteringLut") : nullptr;
    const auto cubePipeline = settings.lighting
        ? factory.CreateComputePipeline("atmosphere/skyViewToCubemap") : nullptr;
    const auto distantPipeline = needsDistantSky
        ? factory.CreateComputePipeline("atmosphere/distantSkyLightLut") : nullptr;
    const auto transmittance = CreateAtmosphereLut(backend, 256, 64, "AtmosphereTransmittance");
    auto sky = CreateAtmosphereLut(backend, 192, 128, "AtmosphereSkyView");
    const auto multi = multiPipeline ? CreateAtmosphereLut(backend, 64, 32, "AtmosphereMultiScattering") : nullptr;
    const auto cube = cubePipeline ? CreateAtmosphereLut(backend, 128, 128, "AtmosphereCube", true) : nullptr;
    const auto seaLevelSky = cube && cameraAltitudeKm > 0.0f
        ? CreateAtmosphereLut(backend, 192, 128, "AtmosphereSeaLevelSkyView") : nullptr;
    const auto distantSky = distantPipeline ? CreateAtmosphereLut(backend, 1, 1, "AtmosphereDistantSky") : nullptr;
    const std::array<float, 4> parameters{cameraAltitudeKm, settings.elevation, multi ? 1.0f : 0.0f, settings.azimuth};
    auto seaLevelParameters = parameters;
    seaLevelParameters.front() = 0.0f;
    const vk::DeviceSize seaLevelOffset = seaLevelSky
        ? std::max<vk::DeviceSize>(sizeof(parameters), backend.GetSelectedDeviceLimits().minUniformBufferOffsetAlignment)
        : 0;
    const vk::DeviceSize parameterBytes = seaLevelOffset + sizeof(parameters);
    const uint32_t setCount = 2u + !!multi + !!cube + !!distantSky + !!seaLevelSky;
    const uint32_t queryCount = multi ? 6u : 4u;
    const std::array poolSizes{vk::DescriptorPoolSize(vk::DescriptorType::eStorageImage, setCount),
        vk::DescriptorPoolSize(vk::DescriptorType::eCombinedImageSampler,
            2u + !!multi + !!cube + 2u * !!distantSky + 2u * !!seaLevelSky),
        vk::DescriptorPoolSize(vk::DescriptorType::eUniformBuffer, 1u + !!cube + !!distantSky + !!seaLevelSky)};
    auto pool = backend.CreateDescriptorPool(
        vk::DescriptorPoolCreateInfo({}, setCount, poolSizes), "AtmosphereLutDescriptors");
    vk::Buffer buffer;
    vk::DeviceMemory memory;
    vk::QueryPool timestamps;
    vk::ImageView cubeStorageView;
    AtmosphereFrameBake frameBake;
    try
    {
        std::tie(buffer, memory) = backend.CreateBuffer(parameterBytes, vk::BufferUsageFlagBits::eUniformBuffer |
            vk::BufferUsageFlagBits::eTransferDst,
            vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent, "SkyViewParams");
        auto* mapped = static_cast<char*>(backend.MapMemory(memory, parameterBytes));
        std::memcpy(mapped, parameters.data(), sizeof(parameters));
        if (seaLevelSky)
            std::memcpy(mapped + seaLevelOffset, seaLevelParameters.data(), sizeof(seaLevelParameters));
        backend.UnmapMemory(memory);
        std::vector layouts{transmittancePipeline->GetDescriptorSetLayouts()[0],
            skyPipeline->GetDescriptorSetLayouts()[0]};
        if (multi)
            layouts.push_back(multiPipeline->GetDescriptorSetLayouts()[0]);
        const auto distantSetIndex = layouts.size();
        if (distantSky)
            layouts.push_back(distantPipeline->GetDescriptorSetLayouts()[0]);
        const auto seaLevelSetIndex = layouts.size();
        if (seaLevelSky)
            layouts.push_back(skyPipeline->GetDescriptorSetLayouts()[0]);
        if (cube)
            layouts.push_back(cubePipeline->GetDescriptorSetLayouts()[0]);
        std::vector<vk::DescriptorSet> sets(setCount);
        backend.AllocateDescriptorSets(vk::DescriptorSetAllocateInfo(pool, layouts), sets);
        const vk::DescriptorImageInfo transmittanceStorage({}, transmittance->getImageView(), vk::ImageLayout::eGeneral);
        const vk::DescriptorBufferInfo parameterInfo(buffer, 0, sizeof(parameters));
        const vk::DescriptorBufferInfo seaLevelInfo(buffer, seaLevelOffset, sizeof(parameters));
        backend.UpdateDescriptorSets({
            vk::WriteDescriptorSet(sets[0], 1, 0, 1, vk::DescriptorType::eStorageImage, &transmittanceStorage)});
        const auto writeSkyDescriptors = [&](vk::DescriptorSet set, const Texture& output,
            const vk::DescriptorBufferInfo& info)
        {
            const vk::DescriptorImageInfo storage({}, output.getImageView(), vk::ImageLayout::eGeneral);
            backend.UpdateDescriptorSets({
                vk::WriteDescriptorSet(set, 2, 0, 1, vk::DescriptorType::eCombinedImageSampler,
                    &transmittance->GetDescriptorInfo()),
                vk::WriteDescriptorSet(set, 3, 0, 1, vk::DescriptorType::eStorageImage, &storage),
                vk::WriteDescriptorSet(set, 5, 0, 1, vk::DescriptorType::eUniformBuffer, nullptr, &info),
                vk::WriteDescriptorSet(set, 6, 0, 1, vk::DescriptorType::eCombinedImageSampler,
                    &(multi ? multi : transmittance)->GetDescriptorInfo())});
        };
        writeSkyDescriptors(sets[1], *sky, parameterInfo);
        if (seaLevelSky)
            writeSkyDescriptors(sets[seaLevelSetIndex], *seaLevelSky, seaLevelInfo);
        if (multi)
        {
            const vk::DescriptorImageInfo multiStorage({}, multi->getImageView(), vk::ImageLayout::eGeneral);
            backend.UpdateDescriptorSets({
                vk::WriteDescriptorSet(sets[2], 2, 0, 1, vk::DescriptorType::eCombinedImageSampler,
                    &transmittance->GetDescriptorInfo()),
                vk::WriteDescriptorSet(sets[2], 7, 0, 1, vk::DescriptorType::eStorageImage, &multiStorage)});
        }
        if (cube)
        {
            cubeStorageView = backend.CreateCubeStorageImageView(
                cube->getImage(), cube->GetFormat(), "AtmosphereCubeStorage");
            const vk::DescriptorImageInfo storage({}, cubeStorageView, vk::ImageLayout::eGeneral);
            backend.UpdateDescriptorSets({
                vk::WriteDescriptorSet(sets.back(), 2, 0, 1, vk::DescriptorType::eCombinedImageSampler,
                    &(seaLevelSky ? seaLevelSky : sky)->GetDescriptorInfo()),
                vk::WriteDescriptorSet(sets.back(), 3, 0, 1, vk::DescriptorType::eStorageImage, &storage),
                vk::WriteDescriptorSet(sets.back(), 5, 0, 1, vk::DescriptorType::eUniformBuffer, nullptr, &parameterInfo)});
        }
        if (distantSky)
        {
            const auto set = sets[distantSetIndex];
            const vk::DescriptorImageInfo storage({}, distantSky->getImageView(), vk::ImageLayout::eGeneral);
            backend.UpdateDescriptorSets({
                vk::WriteDescriptorSet(set, 2, 0, 1, vk::DescriptorType::eCombinedImageSampler,
                    &transmittance->GetDescriptorInfo()),
                vk::WriteDescriptorSet(set, 3, 0, 1, vk::DescriptorType::eStorageImage, &storage),
                vk::WriteDescriptorSet(set, 5, 0, 1, vk::DescriptorType::eUniformBuffer, nullptr, &parameterInfo),
                vk::WriteDescriptorSet(set, 6, 0, 1, vk::DescriptorType::eCombinedImageSampler,
                    &(multi ? multi : transmittance)->GetDescriptorInfo())});
        }
        if (backend.SupportsTimestampQueries())
            timestamps = backend.CreateTimestampQueryPool(queryCount, "AtmosphereLutTimestamps");
        const auto start = std::chrono::steady_clock::now();
        auto command = backend.BeginSingleTimeCommands();
        if (timestamps)
            command.resetQueryPool(timestamps, 0, queryCount);
        const auto dispatch = [&](ComputePipeline& pipeline, vk::DescriptorSet set, const Texture& texture,
            uint32_t groupsX, uint32_t groupsY, vk::PipelineStageFlags consumer, uint32_t query,
            uint32_t layers = 1)
        {
            constexpr auto compute = vk::PipelineStageFlagBits::eComputeShader;
            const vk::ImageSubresourceRange range(vk::ImageAspectFlagBits::eColor, 0, 1, 0, layers);
            const vk::ImageMemoryBarrier write({}, vk::AccessFlagBits::eShaderWrite, vk::ImageLayout::eUndefined,
                vk::ImageLayout::eGeneral, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, texture.getImage(), range);
            command.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe, compute, {}, {}, {}, write);
            pipeline.Bind(command);
            command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipeline.GetPipelineLayout(), 0, set, {});
            if (timestamps && query < queryCount)
                command.writeTimestamp(vk::PipelineStageFlagBits::eTopOfPipe, timestamps, query);
            pipeline.Dispatch(command, groupsX, groupsY, layers);
            if (timestamps && query < queryCount)
                command.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, timestamps, query + 1);
            const vk::ImageMemoryBarrier read(vk::AccessFlagBits::eShaderWrite, vk::AccessFlagBits::eShaderRead,
                vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, VK_QUEUE_FAMILY_IGNORED,
                VK_QUEUE_FAMILY_IGNORED, texture.getImage(), range);
            command.pipelineBarrier(compute, consumer, {}, {}, {}, read);
        };
        const auto sampled = vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader;
        dispatch(*transmittancePipeline, sets[0], *transmittance, 32, 8, sampled, 0);
        if (multi)
            dispatch(*multiPipeline, sets[2], *multi, 8, 4, vk::PipelineStageFlagBits::eComputeShader, 2);
        if (distantSky)
            dispatch(*distantPipeline, sets[distantSetIndex], *distantSky, 1, 1, sampled, queryCount);
        dispatch(*skyPipeline, sets[1], *sky, 24, 16, sampled, queryCount - 2);
        if (seaLevelSky)
            dispatch(*skyPipeline, sets[seaLevelSetIndex], *seaLevelSky, 24, 16, sampled, queryCount);
        if (cube)
            dispatch(*cubePipeline, sets.back(), *cube, 16, 16, sampled, queryCount, 6);
        backend.EndSingleTimeCommands(command);
        std::cout << "SkyAtmosphere LUT submit/wait ms="
            << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (timestamps)
        {
            const auto bits = backend.GetGraphicsTimestampValidBits();
            const uint64_t mask = bits < 64 ? (uint64_t{1} << bits) - 1 : std::numeric_limits<uint64_t>::max();
            const auto milliseconds = [&](uint32_t query)
            {
                std::array<uint64_t, 2> values{};
                backend.ReadTimestampQueryPair(timestamps, query, values);
                return static_cast<double>((values[1] - values[0]) & mask) *
                    backend.GetTimestampPeriodNanoseconds() / 1e6;
            };
            std::cout << ", transmittance GPU ms=" << milliseconds(0);
            if (multi)
                std::cout << ", multi scattering GPU ms=" << milliseconds(2);
            std::cout << ", sky view GPU ms=" << milliseconds(queryCount - 2);
            backend.DestroyQueryPool(timestamps);
        }
        std::cout << '\n';
        if (settings.timeOfDayHours)
        {
            auto resources = std::shared_ptr<AtmosphereBakeResources>(
                new AtmosphereBakeResources{backend});
            frameBake = [resources, sets, skyPipeline, cubePipeline, distantPipeline, sky, cube, seaLevelSky,
                            distantSky, transmittance, multi, parameters, seaLevelOffset, parameterBytes,
                            seaLevelSetIndex, distantSetIndex, sampled](
                            vk::CommandBuffer frame, float elevation, float azimuth, bool updateSky, bool updateCube)
            {
                constexpr auto compute = vk::PipelineStageFlagBits::eComputeShader;
                constexpr auto transfer = vk::PipelineStageFlagBits::eTransfer;
                constexpr auto family = VK_QUEUE_FAMILY_IGNORED;
                auto input = parameters;
                input[1] = elevation;
                input[3] = azimuth;
                const vk::BufferMemoryBarrier store(vk::AccessFlagBits::eUniformRead |
                    vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eTransferWrite,
                    family, family, resources->buffer, 0, parameterBytes);
                frame.pipelineBarrier(compute | transfer, transfer, {}, {}, store, {});
                frame.updateBuffer(resources->buffer, 0, sizeof(input), input.data());
                if (seaLevelSky && updateCube)
                {
                    input.front() = 0.0f;
                    frame.updateBuffer(resources->buffer, seaLevelOffset, sizeof(input), input.data());
                }
                const vk::BufferMemoryBarrier uploaded(vk::AccessFlagBits::eTransferWrite,
                    vk::AccessFlagBits::eUniformRead, family, family, resources->buffer, 0, parameterBytes);
                frame.pipelineBarrier(transfer, compute, {}, {}, uploaded, {});
                const auto record = [&](const ComputePipeline& pipeline, vk::DescriptorSet set,
                    const Texture& texture, uint32_t width, uint32_t height, uint32_t layers)
                {
                    const vk::ImageSubresourceRange range(vk::ImageAspectFlagBits::eColor, 0, 1, 0, layers);
                    constexpr auto readable = vk::ImageLayout::eShaderReadOnlyOptimal;
                    constexpr auto writable = vk::ImageLayout::eGeneral;
                    const vk::ImageMemoryBarrier write(vk::AccessFlagBits::eShaderRead,
                        vk::AccessFlagBits::eShaderWrite, readable, writable, family, family, texture.getImage(), range);
                    frame.pipelineBarrier(sampled, compute, {}, {}, {}, write);
                    pipeline.Bind(frame);
                    frame.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipeline.GetPipelineLayout(), 0, set, {});
                    pipeline.Dispatch(frame, width, height, layers);
                    const vk::ImageMemoryBarrier read(vk::AccessFlagBits::eShaderWrite,
                        vk::AccessFlagBits::eShaderRead, writable, readable, family, family, texture.getImage(), range);
                    frame.pipelineBarrier(compute, sampled, {}, {}, {}, read);
                };
                if (updateSky)
                {
                    if (distantSky)
                        record(*distantPipeline, sets[distantSetIndex], *distantSky, 1, 1, 1);
                    record(*skyPipeline, sets[1], *sky, 24, 16, 1);
                }
                if (updateCube && cube)
                {
                    if (seaLevelSky)
                        record(*skyPipeline, sets[seaLevelSetIndex], *seaLevelSky, 24, 16, 1);
                    record(*cubePipeline, sets.back(), *cube, 16, 16, 6);
                }
            };
            resources->pool = pool;
            resources->cubeStorage = cubeStorageView;
            resources->buffer = buffer;
            resources->memory = memory;
        }
    }
    catch (...)
    {
        if (timestamps)
            backend.DestroyQueryPool(timestamps);
        backend.DestroyDescriptorPool(pool);
        if (cubeStorageView)
            backend.DestroyImageView(cubeStorageView);
        if (buffer)
            backend.DestroyBuffer(buffer, memory);
        throw;
    }
    if (!frameBake)
    {
        backend.DestroyDescriptorPool(pool);
        if (cubeStorageView)
            backend.DestroyImageView(cubeStorageView);
        backend.DestroyBuffer(buffer, memory);
    }
    return {sky, cube, settings.aerialPerspective || settings.celestialSite ||
        (settings.clouds.coverage > 0.0f && settings.clouds.extinctionPerKm > 0.0f) ? transmittance : nullptr,
        distantSky, std::move(frameBake)};
}
}

RendererEnvironmentLoader::RendererEnvironmentLoader(
    PipelineFactory& pipelineFactory,
    RendererBackendVulkan& rendererBackend,
    RendererResourceLoadContext& loadContext)
    : pipelineFactory(pipelineFactory)
    , rendererBackend(rendererBackend)
    , loadContext(loadContext)
{
}

void RendererEnvironmentLoader::LoadGlobalResources() const
{
    if (loadContext.resourceCache.HasGlobalTexture("brdfLut"))
    {
        return;
    }

    loadContext.resourceCache.BindGlobalTexture(
        "brdfLut",
        BrdfLutGenerator::Generate(pipelineFactory, rendererBackend));
}

void RendererEnvironmentLoader::LoadEnvironmentObject(const nlohmann::basic_json<>& node, float cameraHeightCm) const
{
    const nlohmann::json& config = node["environment"];
    EnvironmentType type = ParseEnvironmentType(config["type"].get<std::string>());

    if (type == EnvironmentType::None)
    {
        // None 不产生 IBL；实时 descriptor 仍绑定既有资源，但照明强度为零且跳过 sky。
        return;
    }
    if (type == EnvironmentType::ProceduralSky)
    {
        return;
    }
    if (type == EnvironmentType::SkyAtmosphere)
    {
        const auto fog = config.contains("fog") ? ParseFogSettingsJson(config.at("fog")) : FogSettings{};
        auto settings = ReadSkyAtmosphereSettings(config);
        if (settings.celestialSite)
        {
            const auto state = ResolveCelestialState(*settings.celestialSite, *settings.timeOfDayHours, 0);
            settings.elevation = state.sunElevation;
            settings.azimuth = state.sunAzimuth;
        }
        auto [sky, cube, transmittance, distantSky, frameBake] =
            GenerateSkyView(pipelineFactory, rendererBackend, settings,
                IsFogEnabled(fog) && fog.skyAtmosphereContribution > 0.0f, SkyAtmosphereAltitudeKm(cameraHeightCm));
        loadContext.resourceCache.BindWorldTexture("atmosphereSkyView", std::move(sky));
        if (cube)
            loadContext.resourceCache.BindWorldTexture("environmentCube", std::move(cube));
        if (transmittance)
            loadContext.resourceCache.BindWorldTexture("atmosphereTransmittance", std::move(transmittance));
        if (distantSky)
            loadContext.resourceCache.BindWorldTexture("atmosphereDistantSky", std::move(distantSky));
        loadContext.resourceCache.BindAtmosphereFrameBake(std::move(frameBake));
        return;
    }

    const std::string environmentHdrPath = config["hdrPath"].get<std::string>();
    const uint32_t environmentCubeSize = config.value("cubeSize", 512u);

    RendererResourceCache& resourceCache =
        loadContext.resourceCache;
    std::shared_ptr<Texture> environmentCube =
        EnvironmentCubemapGenerator::Generate(
            environmentHdrPath,
            environmentCubeSize,
            pipelineFactory,
            rendererBackend);
    resourceCache.BindWorldTexture("environmentCube", environmentCube);
}

} // namespace VL
