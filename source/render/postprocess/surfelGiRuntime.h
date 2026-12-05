#pragma once

#include <cstdint>
#include <memory>
#include <vulkan/vulkan.hpp>

struct RenderResource;
class PipelineFactory;

namespace VL
{
struct OfflineWorldAssets;
struct WorldSnapshot;
struct CameraSnapshot;
struct SurfelGiBakeRequest;
class RendererBackendVulkan;
class RendererResourceCache;
class GpuPassTimer;

std::shared_ptr<const SurfelGiBakeRequest> PrepareSurfelGiRequest(
    WorldSnapshot&& snapshot, std::shared_ptr<const OfflineWorldAssets> assets);

class SurfelGiRuntime
{
public:
    SurfelGiRuntime();
    ~SurfelGiRuntime();

    void Activate(std::shared_ptr<const SurfelGiBakeRequest> request) noexcept;
    uint32_t RecordFrame(vk::CommandBuffer command, RendererBackendVulkan& backend,
                         RendererResourceCache& cache, GpuPassTimer& timer,
                         uint64_t worldGeneration, uint64_t completedEpoch,
                         const CameraSnapshot& camera);
    void ConfirmUpload(uint32_t rows, uint64_t submittedEpoch) noexcept;
    bool RecordReceiverFeedback(vk::CommandBuffer command, RendererBackendVulkan& backend,
                                const RenderResource& depth, uint64_t worldGeneration,
                                const CameraSnapshot& camera);
    void ConfirmReceiverFeedback(uint64_t submittedEpoch) noexcept;
    bool UsesTileFeedback() const noexcept;
    bool RecordTileFeedback(vk::CommandBuffer command, RendererBackendVulkan& backend,
                            PipelineFactory& factory, const RenderResource& depth, const RenderResource& material,
                            const RenderResource& normal, const RenderResource& velocity,
                            uint64_t worldGeneration, const CameraSnapshot& camera);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
}
